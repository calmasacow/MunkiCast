// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lcomp/preview.hpp"

#include <format>
#include <windows.h>

namespace lipc {
bool ChildProcess::wait(unsigned milliseconds) const {
    return !process.valid() || ::WaitForSingleObject(process.get(), milliseconds) == WAIT_OBJECT_0;
}

void ChildProcess::terminate() {
    if (job.valid())
        ::TerminateJobObject(job.get(), 1);
}
} // namespace lipc

namespace lcomp {
std::expected<lipc::ChildProcess, std::string> spawn_renderer(const std::filesystem::path& exe,
                                                              lipc::Resource child_end) {
    if (exe.empty() || !child_end.valid())
        return std::unexpected("invalid renderer or pipe");
    HANDLE inherited = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), child_end.get(), ::GetCurrentProcess(),
                           &inherited, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return std::unexpected("cannot prepare child pipe");
    lipc::Resource endpoint{inherited};
    SIZE_T bytes = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<std::byte> attributes(bytes);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!::InitializeProcThreadAttributeList(list, 1, 0, &bytes))
        return std::unexpected("cannot create process attribute list");

    struct Attributes {
        LPPROC_THREAD_ATTRIBUTE_LIST list;

        ~Attributes() { ::DeleteProcThreadAttributeList(list); }
    } cleanup{list};

    if (!::UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherited,
                                     sizeof inherited, nullptr, nullptr))
        return std::unexpected("cannot restrict inherited handles");
    lipc::ChildProcess child;
    child.job = lipc::Resource{::CreateJobObjectW(nullptr, nullptr)};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!child.job.valid() ||
        !::SetInformationJobObject(child.job.get(), JobObjectExtendedLimitInformation, &limits,
                                   sizeof limits))
        return std::unexpected("cannot supervise child process");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.lpAttributeList = list;
    auto command = L"\"" + exe.wstring() + L"\" --channel-handle=" +
                   std::to_wstring(reinterpret_cast<std::uintptr_t>(inherited));
    PROCESS_INFORMATION process{};
    if (!::CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                          CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                          nullptr, nullptr, &startup.StartupInfo, &process))
        return std::unexpected(std::format("start renderer: Win32 {}", ::GetLastError()));
    child.process = lipc::Resource{process.hProcess};
    lipc::Resource thread{process.hThread};
    child.id = process.dwProcessId;
    if (!::AssignProcessToJobObject(child.job.get(), child.process.get())) {
        ::TerminateProcess(child.process.get(), 1);
        return std::unexpected("cannot place child in supervisor job");
    }
    if (::ResumeThread(thread.get()) == DWORD(-1)) {
        child.terminate();
        return std::unexpected("cannot resume supervised child");
    }
    return child;
}
} // namespace lcomp
