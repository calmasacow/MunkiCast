// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ldoc/journal.hpp"

#include "lcore/atomic_file.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <sstream>
#include <utility>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace ldoc {
namespace {

std::string why(std::string_view what, const std::filesystem::path& p) {
    return std::format("{} {}: {}", what, p.string(),
                       std::error_code(errno, std::generic_category()).message());
}

int open_journal(const std::filesystem::path& path) {
#ifdef _WIN32
    const HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        errno = EACCES;
        return -1;
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<std::intptr_t>(handle),
                                     _O_WRONLY | _O_APPEND | _O_BINARY | _O_NOINHERIT);
    if (fd < 0)
        ::CloseHandle(handle);
    return fd;
#else
    return ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
#endif
}

int close_journal(int fd) {
#ifdef _WIN32
    return ::_close(fd);
#else
    return ::close(fd);
#endif
}

int flush_journal(int fd) {
#ifdef _WIN32
    return ::_commit(fd);
#else
    return ::fsync(fd);
#endif
}

int truncate_journal(int fd) {
#ifdef _WIN32
    const auto error = ::_chsize_s(fd, 0);
    if (error != 0)
        errno = error;
    return error == 0 ? 0 : -1;
#else
    return ::ftruncate(fd, 0);
#endif
}

std::ptrdiff_t append_journal(int fd, const char* bytes, std::size_t size) {
#ifdef _WIN32
    return ::_write(fd, bytes, static_cast<unsigned>(std::min<std::size_t>(size, INT_MAX)));
#else
    return ::write(fd, bytes, size);
#endif
}

/// One line of JSON with no newlines inside it, so the log stays line-oriented and a partial
/// write can only ever damage the line it was writing.
std::string one_line(std::string text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c == '\n' || c == '\r')
            continue;
        out += c;
    }
    return out;
}

} // namespace

Journal::~Journal() { close(); }

Journal::Journal(Journal&& other) noexcept : fd_(other.fd_), path_(std::move(other.path_)) {
    other.fd_ = -1;
}

Journal& Journal::operator=(Journal&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        path_ = std::move(other.path_);
        other.fd_ = -1;
    }
    return *this;
}

void Journal::close() {
    if (fd_ >= 0)
        close_journal(fd_);
    fd_ = -1;
}

std::expected<Journal, std::string> Journal::open(const std::filesystem::path& path) {
    std::error_code ec;
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path(), ec);

    const int fd = open_journal(path);
    if (fd < 0)
        return std::unexpected(why("open", path));
    return Journal{fd, path};
}

std::expected<void, std::string> Journal::record(const Command& command,
                                                 std::uint64_t base_generation) {
    if (fd_ < 0)
        return std::unexpected("the journal is not open");

    // The command's own JSON, with the generation folded in. Written compactly: a journal is read
    // by a program and by a human debugging a crash, in that order.
    std::string text = one_line(command_to_json(command));
    if (text.empty() || text.front() != '{')
        return std::unexpected("a command did not serialise to an object");
    text.insert(1, std::format(" \"gen\" : {},", base_generation));
    text += '\n';

    const char* p = text.data();
    std::size_t left = text.size();
    while (left > 0) {
        const auto n = append_journal(fd_, p, left);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return std::unexpected(why("write", path_));
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    // Fsynced per command. A journal that is only durable at some later point is not a journal;
    // the one command that matters is the last one before the crash.
    if (flush_journal(fd_) != 0)
        return std::unexpected(why("fsync", path_));
    return {};
}

std::expected<void, std::string> Journal::rotate(const std::filesystem::path& retired) {
    if (fd_ < 0)
        return std::unexpected("the journal is not open");
    std::error_code ec;
    // A previous background save that failed left its entries in `retired`. Keep them by
    // appending the current file after them, rather than overwriting.
    if (std::filesystem::exists(retired, ec)) {
        const auto current = lc::read_file(path_);
        if (current && !current->empty()) {
            const int out = open_journal(retired);
            if (out < 0)
                return std::unexpected(why("open", retired));
            const char* p = current->data();
            std::size_t left = current->size();
            while (left > 0) {
                const auto n = append_journal(out, p, left);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) {
                    close_journal(out);
                    return std::unexpected(why("write", retired));
                }
                p += n;
                left -= static_cast<std::size_t>(n);
            }
            const bool synced = flush_journal(out) == 0;
            close_journal(out);
            if (!synced)
                return std::unexpected(why("fsync", retired));
        }
        if (truncate_journal(fd_) != 0 || flush_journal(fd_) != 0)
            return std::unexpected(why("truncate", path_));
        return {};
    }
#ifdef _WIN32
    if (!::MoveFileExW(path_.c_str(), retired.c_str(), MOVEFILE_WRITE_THROUGH))
        return std::unexpected(std::format("rotate journal: Win32 {}", ::GetLastError()));
#else
    if (::rename(path_.c_str(), retired.c_str()) != 0)
        return std::unexpected(why("rename", path_));
#endif
    const int fd = open_journal(path_);
    if (fd < 0)
        return std::unexpected(why("open", path_));
    close_journal(fd_);
    fd_ = fd;
#ifndef _WIN32
    if (const int dir = ::open(path_.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        dir >= 0) {
        (void)flush_journal(dir);
        close_journal(dir);
    }
#endif
    return {};
}

std::expected<void, std::string> Journal::clear() {
    if (fd_ < 0)
        return std::unexpected("the journal is not open");
    if (truncate_journal(fd_) != 0)
        return std::unexpected(why("truncate", path_));
    if (flush_journal(fd_) != 0)
        return std::unexpected(why("fsync", path_));
    return {};
}

std::expected<Journal::Replay, std::string> Journal::read(const std::filesystem::path& path) {
    Replay out;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec))
        return out;

    const auto text = lc::read_file(path);
    if (!text)
        return std::unexpected(text.error());

    std::istringstream in{*text};
    std::string line;
    bool last_line_complete = text->empty() || text->back() == '\n';
    while (std::getline(in, line)) {
        if (line.empty())
            continue;
        auto command = command_from_json(line);
        if (!command) {
            // A line that will not parse at the *end* of the file is a torn write, which is
            // expected after a crash and costs one command. Anywhere else it is corruption, and
            // the entries before it are still good.
            if (in.eof() && !last_line_complete)
                out.truncated_tail = true;
            else
                ++out.unreadable;
            continue;
        }

        std::uint64_t gen = 0;
        if (const auto at = line.find("\"gen\""); at != std::string::npos) {
            const auto colon = line.find(':', at);
            if (colon != std::string::npos)
                gen = std::strtoull(line.c_str() + colon + 1, nullptr, 10);
        }
        out.entries.push_back(Entry{gen, std::move(*command)});
    }
    return out;
}

} // namespace ldoc
