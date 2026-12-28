// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "telemetry.hpp"

#include <QDateTime>
#include <QFile>
#include <QLibrary>
#include <QQmlEngine>
#include <algorithm>
#include <array>

#ifdef _WIN32
#include <QStorageInfo>
#include <windows.h>

#include <psapi.h>
#else
#include <dlfcn.h>
#include <sys/statvfs.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#endif
#endif

namespace munkicast::ui {

QVariantList Telemetry::encodingGpus() const {
#ifdef _WIN32
    // Media Foundation chooses its encoder adapter; CUDA ordinals do not apply.
    return {};
#else
    // NVENC's GPU indices are CUDA ordinals, which can differ from NVML/Vulkan ordering.
    // ponytail: enumerate once per process; refresh this list if live GPU hotplug is needed.
    static const QVariantList devices = [] {
        QVariantList result;
        void* library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!library)
            return result;
        const auto init = reinterpret_cast<int (*)(unsigned)>(dlsym(library, "cuInit"));
        const auto count = reinterpret_cast<int (*)(int*)>(dlsym(library, "cuDeviceGetCount"));
        const auto get = reinterpret_cast<int (*)(int*, int)>(dlsym(library, "cuDeviceGet"));
        const auto name = reinterpret_cast<int (*)(char*, int, int)>(dlsym(library, "cuDeviceGetName"));
        int total = 0;
        if (init && count && get && name && init(0) == 0 && count(&total) == 0) {
            for (int i = 0; i < total; ++i) {
                std::array<char, 256> label{};
                int device = 0;
                if (get(&device, i) == 0 && name(label.data(), static_cast<int>(label.size()), device) == 0)
                    result.append(QVariantMap{{"index", i}, {"name", QString::fromUtf8(label.data())}});
            }
        }
        dlclose(library);
        return result;
    }();
    return devices;
#endif
}

namespace {

QString g_disk_path;

/// NVML's own return code for success. Everything non-zero is a failure of some kind, and the
/// codes are not worth enumerating here: the panel says the figure is unavailable either way.
constexpr int kNvmlSuccess = 0;

struct NvmlUtilization {
    unsigned int gpu = 0;
    unsigned int memory = 0;
};

struct NvmlMemory {
    unsigned long long total = 0;
    unsigned long long free = 0;
    unsigned long long used = 0;
};

} // namespace

/// NVML, opened at run time.
///
/// Runtime loading rather than linking: a machine with no NVIDIA driver must still build and run
/// this program, and on such a machine the library simply is not there. Binding the handful of
/// entry points we use by name also means a driver that is too old to have one of them costs
/// that one figure rather than the whole panel.
///
/// The `_v2` suffixes are NVML's ABI versioning. They are the current entry points; the
/// unsuffixed names still exist but are the older ABI with different struct layouts, and mixing
/// them is how this kind of code ends up reading garbage.
struct Telemetry::Nvml {
    QLibrary library;
    void* device = nullptr;
    bool ready = false;

    int (*init)() = nullptr;
    int (*shutdown)() = nullptr;
    int (*device_count)(unsigned int*) = nullptr;
    int (*device_by_index)(unsigned int, void**) = nullptr;
    int (*get_name)(void*, char*, unsigned int) = nullptr;
    int (*get_utilization)(void*, NvmlUtilization*) = nullptr;
    int (*get_memory)(void*, NvmlMemory*) = nullptr;
    int (*get_encoder_utilization)(void*, unsigned int*, unsigned int*) = nullptr;

    template <typename Fn> void bind(Fn& slot, const char* name) {
        slot = reinterpret_cast<Fn>(library.resolve(name));
    }

    ~Nvml() {
        if (ready && shutdown)
            shutdown();
    }
};

Telemetry::Telemetry(QObject* parent) : QObject(parent) {
    disk_path_ = g_disk_path;

    nvml_ = std::make_unique<Nvml>();
#ifdef _WIN32
    // Load only the installed system driver, never a DLL beside a project or in PATH.
    std::array<wchar_t, MAX_PATH> system{};
    const auto length = ::GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    if (length > 0 && length < system.size())
        nvml_->library.setFileName(QString::fromWCharArray(system.data()) + "/nvml.dll");
#else
    nvml_->library.setFileName(QStringLiteral("libnvidia-ml.so.1"));
#endif
    if (nvml_->library.fileName().isEmpty() || !nvml_->library.load()) {
        gpu_note_ = QStringLiteral("No NVIDIA management library on this machine.");
    } else {
        nvml_->bind(nvml_->init, "nvmlInit_v2");
        nvml_->bind(nvml_->shutdown, "nvmlShutdown");
        nvml_->bind(nvml_->device_count, "nvmlDeviceGetCount_v2");
        nvml_->bind(nvml_->device_by_index, "nvmlDeviceGetHandleByIndex_v2");
        nvml_->bind(nvml_->get_name, "nvmlDeviceGetName");
        nvml_->bind(nvml_->get_utilization, "nvmlDeviceGetUtilizationRates");
        nvml_->bind(nvml_->get_memory, "nvmlDeviceGetMemoryInfo");
        nvml_->bind(nvml_->get_encoder_utilization, "nvmlDeviceGetEncoderUtilization");

        if (!nvml_->init || !nvml_->shutdown || nvml_->init() != kNvmlSuccess) {
            gpu_note_ = QStringLiteral("The NVIDIA management library would not initialise.");
        } else {
            nvml_->ready = true;
            // ponytail: machine statistics name the first NVIDIA adapter; match a renderer
            // UUID if per-renderer telemetry is added for mixed-adapter systems.
            unsigned int count = 0;
            if (nvml_->device_count && nvml_->device_count(&count) == kNvmlSuccess &&
                count > 0 && nvml_->device_by_index &&
                nvml_->device_by_index(0, &nvml_->device) == kNvmlSuccess) {
                std::array<char, 96> name{};
                if (nvml_->get_name &&
                    nvml_->get_name(nvml_->device, name.data(),
                                    static_cast<unsigned int>(name.size())) == kNvmlSuccess)
                    gpu_name_ = QString::fromLatin1(name.data());
                gpu_ok_ = true;
            } else {
                gpu_note_ = QStringLiteral("The management library reported no devices.");
            }
        }
    }

    // Sample once a second so gathering statistics stays outside the frame budget.
    timer_.setInterval(1000);
    connect(&timer_, &QTimer::timeout, this, &Telemetry::sample);
    timer_.start();
    sample();
}

Telemetry::~Telemetry() = default;

void Telemetry::configure(QString disk_path) {
    g_disk_path = std::move(disk_path);
}

Telemetry* Telemetry::create(QQmlEngine*, QJSEngine*) {
    return new Telemetry;
}

void Telemetry::setDiskPath(const QString& path) {
    if (disk_path_ == path)
        return;
    disk_path_ = path;
    sample();
}

void Telemetry::sample() {
    read_cpu();
    read_system_cpu();
    read_memory();
    read_disk();
    read_gpu();
    emit sampled();
}

#ifdef _WIN32
void Telemetry::read_cpu() {
    FILETIME created{}, exited{}, kernel{}, user{};
    cpu_ok_ = false;
    if (!::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user))
        return;
    const auto ticks = [](FILETIME value) {
        return (std::uint64_t{value.dwHighDateTime} << 32) | value.dwLowDateTime;
    };
    const auto total = ticks(kernel) + ticks(user);
    const auto wall = static_cast<std::int64_t>(::GetTickCount64());
    if (last_cpu_wall_ms_ && wall > last_cpu_wall_ms_ && total >= last_cpu_ticks_) {
        cpu_percent_ = static_cast<double>(total - last_cpu_ticks_) /
                       (static_cast<double>(wall - last_cpu_wall_ms_) * 100.0);
        cpu_ok_ = true;
    }
    last_cpu_ticks_ = total;
    last_cpu_wall_ms_ = wall;
}

void Telemetry::read_system_cpu() {
    FILETIME idle{}, kernel{}, user{};
    system_cpu_ok_ = false;
    if (!::GetSystemTimes(&idle, &kernel, &user))
        return;
    const auto ticks = [](FILETIME value) {
        return (std::uint64_t{value.dwHighDateTime} << 32) | value.dwLowDateTime;
    };
    const auto total = ticks(kernel) + ticks(user), busy = total - ticks(idle);
    if (last_system_total_ && total > last_system_total_ && busy >= last_system_busy_) {
        system_cpu_percent_ = 100.0 * static_cast<double>(busy - last_system_busy_) /
                              static_cast<double>(total - last_system_total_);
        system_cpu_ok_ = true;
    }
    last_system_total_ = total;
    last_system_busy_ = busy;
}

void Telemetry::read_memory() {
    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof counters;
    memory_ok_ = ::GetProcessMemoryInfo(::GetCurrentProcess(), &counters, sizeof counters) != 0;
    if (memory_ok_)
        memory_bytes_ = counters.WorkingSetSize;
}

void Telemetry::read_disk() {
    const QStorageInfo storage(disk_path_.isEmpty() ? QStringLiteral(".") : disk_path_);
    disk_ok_ = storage.isValid() && storage.isReady() && storage.bytesAvailable() >= 0;
    if (disk_ok_)
        disk_free_ = static_cast<std::uint64_t>(storage.bytesAvailable());
}
#else
void Telemetry::read_cpu() {
#ifdef __APPLE__
    rusage usage{};
    if (::getrusage(RUSAGE_SELF, &usage) != 0) return;
    const std::uint64_t ticks = static_cast<std::uint64_t>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000 +
        static_cast<std::uint64_t>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec);
    constexpr long hz = 1000000;
#else
    QFile stat{QStringLiteral("/proc/self/stat")};
    if (!stat.open(QIODevice::ReadOnly))
        return;
    const QByteArray line = stat.readAll();
    // The second field is the executable name in parentheses and may itself contain spaces and
    // brackets, so the fields after it are counted from the *last* ')' rather than by splitting
    // the whole line. Getting this wrong reads the wrong numbers on any binary with a space in
    // its name.
    const qsizetype close = line.lastIndexOf(')');
    if (close < 0)
        return;
    const QList<QByteArray> fields =
        line.mid(static_cast<int>(close) + 2).simplified().split(' ');
    // After the ')' the fields are state, ppid, pgrp, session, tty, tpgid, flags, minflt,
    // cminflt, majflt, cmajflt, utime, stime -- utime is index 11 counting from state at 0.
    if (fields.size() < 13)
        return;
    bool ok_u = false;
    bool ok_s = false;
    const std::uint64_t utime = fields[11].toULongLong(&ok_u);
    const std::uint64_t stime = fields[12].toULongLong(&ok_s);
    if (!ok_u || !ok_s)
        return;

    const std::uint64_t ticks = utime + stime;
    const long hz = ::sysconf(_SC_CLK_TCK);
#endif
    const std::int64_t now_ms = QDateTime::currentMSecsSinceEpoch();

    if (last_cpu_wall_ms_ != 0 && now_ms > last_cpu_wall_ms_ && hz > 0) {
        const double elapsed_s = static_cast<double>(now_ms - last_cpu_wall_ms_) / 1000.0;
        const double used_s = static_cast<double>(ticks - last_cpu_ticks_) / static_cast<double>(hz);
        cpu_percent_ = (used_s / elapsed_s) * 100.0;
        cpu_ok_ = true;
    }
    last_cpu_ticks_ = ticks;
    last_cpu_wall_ms_ = now_ms;
}

/// The machine, from the aggregate line of /proc/stat. Idle is `idle + iowait`: a disk-bound
/// recording is not CPU load, and counting iowait as busy would read 100% while the cores wait.
void Telemetry::read_system_cpu() {
#ifdef __APPLE__
    // One core at a time: the figure for all of them together is an old one if it was asked for
    // not long before, by anybody.
    processor_cpu_load_info_t load = nullptr;
    natural_t cores = 0;
    mach_msg_type_number_t count = 0;
    const auto host = mach_host_self();
    const auto status = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cores,
        reinterpret_cast<processor_info_array_t*>(&load), &count);
    mach_port_deallocate(mach_task_self(), host);
    if (status != KERN_SUCCESS) return;
    std::uint64_t total = 0;
    std::uint64_t idle = 0;
    for (natural_t i = 0; i < cores; ++i) {
        for (const auto ticks : load[i].cpu_ticks) total += ticks;
        idle += load[i].cpu_ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(load), count * sizeof(integer_t));
#else
    QFile stat{QStringLiteral("/proc/stat")};
    if (!stat.open(QIODevice::ReadOnly))
        return;
    const QList<QByteArray> fields = stat.readLine().simplified().split(' ');
    // "cpu" then user, nice, system, idle, iowait, irq, softirq, steal, guest, guest_nice.
    if (fields.size() < 9 || fields[0] != "cpu")
        return;
    std::uint64_t total = 0;
    std::uint64_t idle = 0;
    for (int i = 1; i < fields.size(); ++i) {
        bool ok = false;
        const std::uint64_t value = fields[i].toULongLong(&ok);
        if (!ok)
            return;
        // Guest time is already counted inside user and nice, so adding it would double it.
        if (i >= 9)
            break;
        total += value;
        if (i == 4 || i == 5)
            idle += value;
    }
#endif
    const std::uint64_t busy = total - idle;
    if (last_system_total_ != 0 && total > last_system_total_) {
        const double span = static_cast<double>(total - last_system_total_);
        system_cpu_percent_ =
            std::clamp(static_cast<double>(busy - last_system_busy_) / span * 100.0, 0.0, 100.0);
        system_cpu_ok_ = true;
    }
    last_system_busy_ = busy;
    last_system_total_ = total;
}

void Telemetry::read_memory() {
#ifdef __APPLE__
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        memory_bytes_ = info.resident_size;
        memory_ok_ = true;
    }
#else
    QFile status{QStringLiteral("/proc/self/status")};
    if (!status.open(QIODevice::ReadOnly))
        return;
    // readAll() and split, rather than readLine() in a loop over atEnd().
    //
    // A file in /proc reports a size of zero, and QFile::atEnd() believes it -- so the obvious
    // loop exits before reading a single line and the figure silently never appears. read_cpu()
    // above happened to be written with readAll() and worked; this one was not, and did not.
    for (const QByteArray& line : status.readAll().split('\n')) {
        if (!line.startsWith("VmRSS:"))
            continue;
        const QList<QByteArray> parts = line.simplified().split(' ');
        if (parts.size() < 2)
            return;
        bool ok = false;
        const std::uint64_t kib = parts[1].toULongLong(&ok);
        if (ok) {
            memory_bytes_ = kib * 1024;
            memory_ok_ = true;
        }
        return;
    }
#endif
}

void Telemetry::read_disk() {
    const QString where = disk_path_.isEmpty() ? QStringLiteral(".") : disk_path_;
    struct statvfs vfs {};
    if (::statvfs(where.toUtf8().constData(), &vfs) != 0) {
        disk_ok_ = false;
        return;
    }
    // f_bavail, not f_bfree: the blocks this user may actually use, which is the number that
    // decides whether a recording survives.
    disk_free_ = static_cast<std::uint64_t>(vfs.f_bavail) * vfs.f_frsize;
    disk_ok_ = true;
}

#endif

#ifdef __APPLE__
void Telemetry::read_gpu() {
    // What the graphics driver tells Activity Monitor. There is no figure for the encoder.
    gpu_ok_ = false;
    io_iterator_t cards = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &cards) !=
        KERN_SUCCESS)
        return;
    while (const io_registry_entry_t card = IOIteratorNext(cards)) {
        const auto held = [card](CFStringRef key) {
            return IORegistryEntryCreateCFProperty(card, key, kCFAllocatorDefault, 0);
        };
        if (const CFTypeRef model = held(CFSTR("model"))) {
            if (CFGetTypeID(model) == CFStringGetTypeID())
                gpu_name_ = QString::fromCFString(static_cast<CFStringRef>(model));
            CFRelease(model);
        }
        if (const CFTypeRef figures = held(CFSTR("PerformanceStatistics"))) {
            const auto number = [figures](CFStringRef key) -> std::int64_t {
                std::int64_t value = -1;
                if (CFGetTypeID(figures) == CFDictionaryGetTypeID())
                    if (const auto n = static_cast<CFNumberRef>(
                            CFDictionaryGetValue(static_cast<CFDictionaryRef>(figures), key)))
                        CFNumberGetValue(n, kCFNumberSInt64Type, &value);
                return value;
            };
            const auto load = number(CFSTR("Device Utilization %"));
            if (load >= 0) {
                // The busiest, on a Mac with two.
                gpu_percent_ = std::max(gpu_ok_ ? gpu_percent_ : 0.0, std::min(100.0, double(load)));
                gpu_ok_ = true;
            }
            // Shared with the processor, so what there is of it is all the memory there is.
            std::uint64_t all = 0;
            std::size_t size = sizeof(all);
            const auto used = number(CFSTR("In use system memory"));
            if (used >= 0 && sysctlbyname("hw.memsize", &all, &size, nullptr, 0) == 0) {
                vram_used_ = static_cast<std::uint64_t>(used);
                vram_total_ = all;
            }
            CFRelease(figures);
        }
        IOObjectRelease(card);
    }
    IOObjectRelease(cards);
    gpu_note_ = gpu_ok_ ? QString{} : QStringLiteral("macOS did not say how busy the GPU is.");
}
#else
void Telemetry::read_gpu() {
    gpu_ok_ = encoder_ok_ = false;
    gpu_percent_ = encoder_percent_ = 0;
    vram_used_ = vram_total_ = 0;
    if (!nvml_ || !nvml_->device)
        return;

    NvmlUtilization util{};
    NvmlMemory mem{};
    if (nvml_->get_utilization && nvml_->get_memory &&
        nvml_->get_utilization(nvml_->device, &util) == kNvmlSuccess && util.gpu <= 100 &&
        nvml_->get_memory(nvml_->device, &mem) == kNvmlSuccess && mem.total > 0 &&
        mem.used <= mem.total) {
        gpu_percent_ = util.gpu;
        vram_used_ = mem.used;
        vram_total_ = mem.total;
        gpu_ok_ = true;
        gpu_note_.clear();
    } else {
        gpu_note_ = QStringLiteral("The NVIDIA driver cannot report GPU load or VRAM usage.");
    }

    unsigned int encoder = 0, sampling_us = 0;
    if (nvml_->get_encoder_utilization &&
        nvml_->get_encoder_utilization(nvml_->device, &encoder, &sampling_us) == kNvmlSuccess &&
        encoder <= 100) {
        encoder_percent_ = encoder;
        encoder_ok_ = true;
    }
}
#endif

} // namespace munkicast::ui
