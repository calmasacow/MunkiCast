// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lencode/hardware.hpp"

#include "lencode/encoder.hpp"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <string_view>
#ifdef _WIN32
#include <cstring>
#include <dxgi.h>
#include <set>
#include <windows.h>
#include <wrl/client.h>
#endif

namespace munkicast::encode {

#ifdef __linux__
namespace {
std::string first_line(const std::filesystem::path& path) {
    std::string line;
    std::ifstream in(path);
    std::getline(in, line);
    return line;
}

/// What the PCI list calls it: "CoffeeLake-S GT2 [UHD Graphics 630]" gives "UHD Graphics 630".
std::string pci_name(unsigned vendor, unsigned device) {
    std::ifstream ids("/usr/share/hwdata/pci.ids");
    if (!ids)
        ids.open("/usr/share/misc/pci.ids");
    const auto maker = std::format("{:04x}  ", vendor), model = std::format("\t{:04x}  ", device);
    bool ours = false;
    for (std::string line; std::getline(ids, line);) {
        if (!line.starts_with('\t') && !line.starts_with('#') && !line.empty()) {
            if (ours)
                break;
            ours = line.starts_with(maker);
        } else if (ours && line.starts_with(model)) {
            auto name = line.substr(model.size());
            if (const auto open = name.find('['), close = name.rfind(']');
                open != std::string::npos && close != std::string::npos && close > open)
                name = name.substr(open + 1, close - open - 1);
            // "Core Ultra 200V Series Processors Arc Graphics 130V/140V GPU" names the processor first.
            // Cards that share a chip stay listed together: nothing here says which one this is.
            constexpr std::string_view processor = "Processors ";
            if (const auto at = name.find(processor); at != std::string::npos)
                name.erase(0, at + processor.size());
            if (const auto cut = name.find(" Rev."); cut != std::string::npos && cut > 0)
                name.resize(cut);
            return name;
        }
    }
    return {};
}
} // namespace

std::vector<Gpu> gpus() {
    namespace fs = std::filesystem;
    std::vector<Gpu> all;
    std::error_code ignored;
    for (const auto& entry : fs::directory_iterator("/sys/class/drm", ignored)) {
        const auto node = entry.path().filename().string();
        if (!node.starts_with("renderD"))
            continue;
        const auto device = fs::canonical(entry.path() / "device", ignored);
        if (ignored)
            continue;
        const auto number = [&](const char* file) {
            const auto text = first_line(device / file);
            return static_cast<unsigned>(std::strtoul(text.c_str(), nullptr, 16));
        };
        Gpu gpu;
        gpu.address = device.filename().string();
        gpu.node = "/dev/dri/" + node;
        gpu.vendor = number("vendor");
        // NVIDIA's VAAPI driver only decodes.
        gpu.driver = gpu.vendor == 0x8086 ? "iHD" : gpu.vendor == 0x1002 ? "radeonsi" : "";
        const std::string maker = gpu.vendor == 0x8086   ? "Intel"
                                  : gpu.vendor == 0x10de ? "NVIDIA"
                                  : gpu.vendor == 0x1002 ? "AMD"
                                                         : "Graphics card";
        const auto model = pci_name(gpu.vendor, number("device"));
        gpu.name = model.starts_with(maker) ? model : maker + (model.empty() ? "" : " " + model);
        all.push_back(std::move(gpu));
    }
    std::ranges::sort(all, {}, &Gpu::address);
    return all;
}
#elif defined(_WIN32)
std::vector<Gpu> gpus() {
    using Microsoft::WRL::ComPtr;
    std::vector<Gpu> all;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return all;
    ComPtr<IDXGIAdapter1> adapter;
    std::set<std::int64_t> seen;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
            desc.VendorId == 0x1414) // Microsoft's own, which draw but have no video hardware.
            continue;
        const auto luid = (std::int64_t{desc.AdapterLuid.HighPart} << 32) | desc.AdapterLuid.LowPart;
        if (!seen.insert(luid).second)
            continue;
        Gpu gpu;
        gpu.address = std::format("{:04x}:{:04x}", desc.VendorId, desc.DeviceId);
        if (const auto same = std::ranges::count_if(
                all, [&](const auto& g) { return g.address.starts_with(gpu.address); }))
            gpu.address += std::format("#{}", same);
        gpu.vendor = desc.VendorId;
        gpu.luid = luid;
        char name[256] = {};
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr,
                            nullptr);
        gpu.name = name;
        for (const char* mark : {"(R)", "(TM)"})
            if (const auto at = gpu.name.find(mark); at != std::string::npos)
                gpu.name.erase(at, std::strlen(mark));
        all.push_back(std::move(gpu));
    }
    return all;
}
#else
std::vector<Gpu> gpus() {
    return {};
}
#endif

std::vector<AvailableEncoder> available_encoders() {
    std::vector<AvailableEncoder> all;
    const auto offer = [&](const char* codec, const char* implementation, const std::string& gpu,
                           const std::string& device = {}) {
        if (encoder_opens(codec, implementation, device))
            all.push_back({codec, implementation, device, gpu});
    };
#ifdef _WIN32
    // Every card's driver brings its encoders to Media Foundation, whoever made it.
    // ponytail: no AV1; what a driver puts at the head of an AV1 stream has not been tried in a
    // file. Add "av1" here and in MfD3d11Encoder with a card that has it to test on.
    for (const auto& card : gpus())
        for (const char* codec : {"h264", "hevc"})
            offer(codec, "mediafoundation", card.name, card.address);
    all.push_back({"h264", "mediafoundation", {}, {}});
#elif defined(__APPLE__)
    for (const char* codec : {"h264", "hevc"})
        offer(codec, "videotoolbox", "Apple");
#else
    const auto cards = gpus();
    std::string nvidia = "NVIDIA";
    if (std::ranges::count(cards, 0x10deu, &Gpu::vendor) == 1)
        nvidia = std::ranges::find(cards, 0x10deu, &Gpu::vendor)->name;
    for (const char* codec : {"h264", "hevc", "av1"})
        offer(codec, "nvenc", nvidia);
    // VAAPI is how both Intel's and AMD's are reached.
    for (const auto& card : cards)
        if (!card.driver.empty())
            for (const char* codec : {"h264", "hevc", "av1"})
                offer(codec, "vaapi", card.name, card.address);
#endif
#ifndef _WIN32
    offer("h264", "x264", {});
    offer("av1", "svt-av1", {});
#endif
    return all;
}

} // namespace munkicast::encode
