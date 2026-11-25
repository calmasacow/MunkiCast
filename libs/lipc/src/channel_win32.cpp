// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcore/ulid.hpp"
#include "lipc/channel.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <windows.h>

#include <sddl.h>

namespace lipc {
namespace {
constexpr std::size_t header_size = 16;
constexpr std::size_t max_packet = header_size + Channel::kMaxFds * 8 + Channel::kMaxPayload;
constexpr std::uint32_t acknowledgement = UINT32_MAX;

template <class T>
void append(std::vector<std::byte>& bytes, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        bytes.push_back(static_cast<std::byte>((value >> (i * 8)) & 255));
}

template <class T>
T take(const std::byte* bytes) {
    T result = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        result |= static_cast<T>(std::to_integer<unsigned>(bytes[i])) << (i * 8);
    return result;
}

std::vector<std::byte> header(std::uint64_t sequence, std::uint32_t count) {
    std::vector<std::byte> bytes;
    append(bytes, sequence);
    append(bytes, ::GetCurrentProcessId());
    append(bytes, count);
    return bytes;
}
} // namespace

struct Channel::Impl {
    struct Operation {
        Resource event{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        OVERLAPPED overlap{};
        std::vector<std::byte> bytes;
        bool active = false;

        Operation() { overlap.hEvent = event.get(); }
    };

    Resource pipe;
    Resource timer;
    DWORD peer = 0;
    bool dead = false;
    std::mutex mutex;
    Operation read, write;
    std::optional<DWORD> completed_read;
    std::deque<std::vector<std::byte>> outgoing;
    std::map<std::uint64_t, std::vector<Resource>> retained;
    std::uint64_t next_sequence = 1;

    explicit Impl(Resource value) : pipe(std::move(value)) {
        // An inherited client endpoint still identifies its creating server correctly.
        if (!::GetNamedPipeServerProcessId(pipe.get(), &peer))
            dead = true;
        read.bytes.resize(max_packet);
        timer =
            Resource{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                            TIMER_MODIFY_STATE | SYNCHRONIZE)};
        if (!timer.valid())
            timer = Resource{
                CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_MODIFY_STATE | SYNCHRONIZE)};
    }

    ~Impl() {
        for (auto* operation : {&read, &write}) {
            if (operation->active && pipe.valid()) {
                ::CancelIoEx(pipe.get(), &operation->overlap);
                DWORD count = 0;
                ::GetOverlappedResult(pipe.get(), &operation->overlap, &count, TRUE);
            }
        }
    }

    bool pump_write() {
        DWORD count = 0;
        if (write.active) {
            if (!::GetOverlappedResult(pipe.get(), &write.overlap, &count, FALSE)) {
                if (::GetLastError() == ERROR_IO_INCOMPLETE)
                    return true;
                dead = true;
                return false;
            }
            write.active = false;
            if (count != write.bytes.size()) {
                dead = true;
                return false;
            }
            write.bytes.clear();
        }
        while (!outgoing.empty()) {
            write.bytes = std::move(outgoing.front());
            outgoing.pop_front();
            ::ResetEvent(write.event.get());
            write.overlap = {};
            write.overlap.hEvent = write.event.get();
            if (!::WriteFile(pipe.get(), write.bytes.data(), static_cast<DWORD>(write.bytes.size()),
                             &count, &write.overlap)) {
                if (::GetLastError() == ERROR_IO_PENDING) {
                    write.active = true;
                    return true;
                }
                dead = true;
                return false;
            }
            if (count != write.bytes.size()) {
                dead = true;
                return false;
            }
            write.bytes.clear();
        }
        return true;
    }

    std::optional<DWORD> read_packet() {
        if (completed_read)
            return std::exchange(completed_read, {});
        DWORD count = 0;
        if (read.active) {
            if (!::GetOverlappedResult(pipe.get(), &read.overlap, &count, FALSE)) {
                if (::GetLastError() == ERROR_IO_INCOMPLETE)
                    return {};
                dead = true;
                return {};
            }
            read.active = false;
            return count;
        }
        ::ResetEvent(read.event.get());
        read.overlap = {};
        read.overlap.hEvent = read.event.get();
        if (!::ReadFile(pipe.get(), read.bytes.data(), static_cast<DWORD>(read.bytes.size()),
                        &count, &read.overlap)) {
            if (::GetLastError() == ERROR_IO_PENDING) {
                read.active = true;
                return {};
            }
            dead = true;
            return {};
        }
        return count;
    }
};

Channel::Channel(Resource socket) : impl_(std::make_shared<Impl>(std::move(socket))) {}

bool Channel::valid() const {
    return impl_ && impl_->pipe.valid();
}

NativeResource Channel::poll_fd() const {
    return impl_ ? impl_->pipe.get() : nullptr;
}

void Channel::close() {
    impl_.reset();
}

Resource Channel::take_socket() {
    if (!impl_)
        return {};
    // In-flight overlapped buffers belong to this endpoint until cancellation completes.
    if (impl_->read.active || impl_->write.active || impl_->completed_read ||
        !impl_->outgoing.empty() || !impl_->retained.empty())
        return {};
    Resource result = std::move(impl_->pipe);
    impl_.reset();
    return result;
}

void Channel::set_peer_process(std::uint32_t pid) {
    std::lock_guard lock(impl_->mutex);
    impl_->peer = pid;
}

std::expected<std::pair<Channel, Channel>, std::string> Channel::pair() {
    const auto name = L"\\\\.\\pipe\\munkicast-" +
                      std::filesystem::path(lc::Ulid::generate().to_string()).wstring();
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
        return std::unexpected("cannot secure local pipe");
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    Resource server{::CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
        static_cast<DWORD>(max_packet * 4), static_cast<DWORD>(max_packet * 4), 0, &security)};
    ::LocalFree(descriptor);
    if (!server.valid())
        return std::unexpected(std::format("create pipe: Win32 {}", ::GetLastError()));
    Resource client{::CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr)};
    if (!client.valid())
        return std::unexpected(std::format("connect pipe: Win32 {}", ::GetLastError()));
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!::SetNamedPipeHandleState(client.get(), &mode, nullptr, nullptr))
        return std::unexpected("cannot select pipe message mode");
    Channel first{std::move(server)}, second{std::move(client)};
    first.set_peer_process(::GetCurrentProcessId());
    second.set_peer_process(::GetCurrentProcessId());
    return std::pair{std::move(first), std::move(second)};
}

std::expected<void, std::string> Channel::send(std::span<const std::byte> payload,
                                               std::span<const NativeResource> resources) {
    if (payload.empty() || payload.size() > kMaxPayload || resources.size() > kMaxFds)
        return std::unexpected("invalid message size or resource count");
    if (!impl_)
        return std::unexpected("peer gone");
    std::lock_guard lock(impl_->mutex);
    if (impl_->dead || !impl_->pump_write())
        return std::unexpected("peer gone");
    if (impl_->outgoing.size() >= 64 || impl_->retained.size() >= 64)
        return std::unexpected("Resource temporarily unavailable");
    const auto sequence = resources.empty() ? 0 : impl_->next_sequence++;
    auto bytes = header(sequence, static_cast<std::uint32_t>(resources.size()));
    std::vector<Resource> retained;
    for (const auto handle : resources) {
        HANDLE copy = nullptr;
        if (!::DuplicateHandle(::GetCurrentProcess(), handle, ::GetCurrentProcess(), &copy, 0,
                               FALSE, DUPLICATE_SAME_ACCESS))
            return std::unexpected("cannot retain outgoing resource");
        retained.emplace_back(copy);
        append(bytes, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(copy)));
    }
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    if (sequence)
        impl_->retained.emplace(sequence, std::move(retained));
    impl_->outgoing.push_back(std::move(bytes));
    if (!impl_->pump_write())
        return std::unexpected("peer gone");
    return {};
}

std::expected<Message, Empty> Channel::receive() {
    if (!impl_)
        return std::unexpected(Empty::PeerGone);
    std::lock_guard lock(impl_->mutex);
    for (unsigned attempt = 0; attempt < 128; ++attempt) {
        if (impl_->dead || !impl_->pump_write())
            return std::unexpected(Empty::PeerGone);
        const auto received = impl_->read_packet();
        if (!received)
            return std::unexpected(impl_->dead ? Empty::PeerGone : Empty::WouldBlock);
        const auto size = *received;
        const auto* bytes = impl_->read.bytes.data();
        if (size < header_size) {
            impl_->dead = true;
            return std::unexpected(Empty::PeerGone);
        }
        const auto sequence = take<std::uint64_t>(bytes);
        const auto sender = take<std::uint32_t>(bytes + 8);
        const auto count = take<std::uint32_t>(bytes + 12);
        if (sender != impl_->peer) {
            impl_->dead = true;
            return std::unexpected(Empty::PeerGone);
        }
        if (count == acknowledgement && size == header_size) {
            impl_->retained.erase(sequence);
            continue;
        }
        if (count > kMaxFds || size <= header_size + count * 8 ||
            size - header_size - count * 8 > kMaxPayload || (count && !sequence)) {
            impl_->dead = true;
            return std::unexpected(Empty::PeerGone);
        }
        Message result;
        Resource sender_process;
        if (count) {
            sender_process = Resource{::OpenProcess(PROCESS_DUP_HANDLE, FALSE, sender)};
            if (!sender_process.valid()) {
                impl_->dead = true;
                return std::unexpected(Empty::PeerGone);
            }
        }
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto raw = take<std::uint64_t>(bytes + header_size + index * 8);
            HANDLE local = nullptr;
            if (!::DuplicateHandle(sender_process.get(), reinterpret_cast<HANDLE>(raw),
                                   ::GetCurrentProcess(), &local, 0, FALSE,
                                   DUPLICATE_SAME_ACCESS)) {
                impl_->dead = true;
                return std::unexpected(Empty::PeerGone);
            }
            result.fds.emplace_back(local);
        }
        if (sequence) {
            if (impl_->outgoing.size() >= 128) {
                impl_->dead = true;
                return std::unexpected(Empty::PeerGone);
            }
            impl_->outgoing.push_back(header(sequence, acknowledgement));
            impl_->pump_write();
        }
        result.payload.assign(bytes + header_size + count * 8, bytes + size);
        return result;
    }
    return std::unexpected(Empty::WouldBlock);
}

std::expected<bool, std::string> Channel::wait(int timeout_ms) const {
    return wait_until(timeout_ms < 0 ? std::chrono::steady_clock::time_point::max()
                                     : std::chrono::steady_clock::now() +
                                           std::chrono::milliseconds(timeout_ms));
}

std::expected<bool, std::string>
Channel::wait_until(std::chrono::steady_clock::time_point deadline) const {
    if (!impl_)
        return true;
    const bool finite = deadline != std::chrono::steady_clock::time_point::max();
    bool timer = finite && deadline > std::chrono::steady_clock::now() && impl_->timer.valid();
    if (timer) {
        const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<std::int64_t>(1, left / 100);
        timer = SetWaitableTimerEx(impl_->timer.get(), &due, 0, nullptr, nullptr, nullptr, 0);
    }
    for (;;) {
        HANDLE events[3]{};
        DWORD count = 0;
        {
            std::lock_guard lock(impl_->mutex);
            if (impl_->dead || !impl_->pump_write())
                return true;
            // receive() owns decoding. Peek only starts its overlapped read, preserving bytes.
            if (!impl_->read.active) {
                const auto ready = impl_->read_packet();
                if (ready) {
                    impl_->completed_read = ready;
                    return true;
                }
                if (impl_->dead)
                    return true;
            }
            events[count++] = impl_->read.event.get();
            if (impl_->write.active)
                events[count++] = impl_->write.event.get();
        }
        const auto timer_index = count;
        if (timer)
            events[count++] = impl_->timer.get();
        DWORD timeout = INFINITE;
        if (finite && !timer) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now())
                                  .count();
            timeout = static_cast<DWORD>(std::clamp<std::int64_t>(left, 0, INT_MAX));
        } else if (finite && deadline <= std::chrono::steady_clock::now())
            timeout = 0;
        const auto waited = WaitForMultipleObjects(count, events, FALSE, timeout);
        // Pending reads win over an elapsed deadline, including wait(0).
        if (waited == WAIT_OBJECT_0)
            return true;
        if (waited == WAIT_FAILED)
            return std::unexpected("pipe wait failed");
        if ((timer && waited == WAIT_OBJECT_0 + timer_index) || waited == WAIT_TIMEOUT)
            return false;
    }
}
} // namespace lipc
