// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "telemetry.hpp"

#include <QDateTime>
#include <QStorageInfo>
#include <windows.h>

#include <psapi.h>

namespace munkicast::ui {
namespace {
QString disk_path;

std::uint64_t ticks(FILETIME value) {
    return (std::uint64_t{value.dwHighDateTime} << 32) | value.dwLowDateTime;
}
} // namespace

struct Telemetry::Nvml {};

Telemetry::Telemetry(QObject* parent) : QObject(parent), disk_path_(disk_path) {
    gpu_note_ = QStringLiteral("GPU telemetry unavailable in the Windows MVP");
    timer_.setInterval(1000);
    connect(&timer_, &QTimer::timeout, this, &Telemetry::sample);
    timer_.start();
    sample();
}

Telemetry::~Telemetry() = default;

Telemetry* Telemetry::create(QQmlEngine*, QJSEngine*) {
    return new Telemetry;
}

void Telemetry::configure(QString path) {
    disk_path = std::move(path);
}

QVariantList Telemetry::encodingGpus() const {
    return {};
}

void Telemetry::setDiskPath(const QString& path) {
    disk_path_ = path;
    sample();
}

void Telemetry::sample() {
    read_cpu();
    read_system_cpu();
    read_memory();
    read_disk();
    emit sampled();
}

void Telemetry::read_cpu() {
    FILETIME created{}, exited{}, kernel{}, user{};
    cpu_ok_ = false;
    if (!::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user))
        return;
    const auto total = ticks(kernel) + ticks(user);
    const auto wall = QDateTime::currentMSecsSinceEpoch();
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
    const QStorageInfo storage(disk_path_);
    disk_ok_ = storage.isValid() && storage.isReady() && storage.bytesAvailable() >= 0;
    if (disk_ok_)
        disk_free_ = static_cast<std::uint64_t>(storage.bytesAvailable());
}
} // namespace munkicast::ui
