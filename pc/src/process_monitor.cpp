#include "pib/process_monitor.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <cwchar>
#endif

#ifdef _WIN32
namespace {

template <typename Visit>
bool VisitProcessSnapshot(const Visit& visit) {
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (visit(pe.szExeFile)) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

template <typename Visit>
bool VisitOpenableProcesses(const Visit& visit) {
    // A successful Toolhelp snapshot can omit live processes that are still
    // queryable with normal user privileges. Walk those handles independently.
    using NextProcess = LONG (NTAPI*)(HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
    static const auto next_process = reinterpret_cast<NextProcess>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextProcess"));
    if (!next_process) return false;

    HANDLE current = nullptr;
    wchar_t path[32768];
    for (;;) {
        HANDLE next = nullptr;
        const LONG status = next_process(current, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, 0, 0, &next);
        if (current) CloseHandle(current);
        if (status != 0) return false;
        current = next;

        DWORD length = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
        if (WaitForSingleObject(current, 0) != WAIT_TIMEOUT) continue;
        if (!QueryFullProcessImageNameW(current, 0, path, &length)) continue;
        const auto* slash = std::wcsrchr(path, L'\\');
        if (visit(slash ? slash + 1 : path)) {
            CloseHandle(current);
            return true;
        }
    }
}

} // namespace
#endif

namespace pib {

bool IsProcessRunningWin32(const wchar_t* exe_name) {
#ifdef _WIN32
    if (!exe_name || !exe_name[0]) return false;
    const auto match = [&](const wchar_t* name) { return _wcsicmp(name, exe_name) == 0; };
    return VisitProcessSnapshot(match) || VisitOpenableProcesses(match);
#else
    (void)exe_name;
    return false;
#endif
}

bool detail::RecordSteamVrProcess(SteamVrProcessState& state, const wchar_t* exe_name) {
#ifdef _WIN32
    if (_wcsicmp(exe_name, L"vrserver.exe") == 0) {
        state.vrserver = true;
    } else if (_wcsicmp(exe_name, L"vrmonitor.exe") == 0) {
        state.launcher = state.vrmonitor = true;
    } else if (_wcsicmp(exe_name, L"vrstartup.exe") == 0) {
        state.launcher = true;
    }
#else
    (void)exe_name;
#endif
    return state.vrserver && state.vrmonitor;
}

SteamVrProcessState QuerySteamVrProcesses() {
#ifdef _WIN32
    return detail::QuerySteamVrProcessViews(
        [](const auto& visit) { VisitProcessSnapshot(visit); },
        [](const auto& visit) { VisitOpenableProcesses(visit); });
#else
    return {};
#endif
}

} // namespace pib
