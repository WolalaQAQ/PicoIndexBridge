#pragma once
// Lightweight Windows process monitor for detecting SteamVR (vrserver.exe, vrstartup.exe, vrmonitor.exe).

namespace pib {

struct SteamVrProcessState {
    bool vrserver = false;  // vrserver.exe is running (active SteamVR session)
    bool launcher = false;  // vrstartup.exe or vrmonitor.exe is running (early launch / monitor)
    bool vrmonitor = false; // Exact vrmonitor.exe state for the status API

    bool any() const { return vrserver || launcher; }
};

// Returns true if a process with the given executable name (case-insensitive, e.g. L"vrserver.exe") is running.
bool IsProcessRunningWin32(const wchar_t* exe_name);

// Detect SteamVR server and launchers even if the Windows process snapshot is incomplete.
SteamVrProcessState QuerySteamVrProcesses();

namespace detail {

bool RecordSteamVrProcess(SteamVrProcessState& state, const wchar_t* exe_name);

// The enumerators stop when their visitor returns true. A snapshot that finds
// only one of the two flags may still have omitted the other process.
template <typename Snapshot, typename Openable>
SteamVrProcessState QuerySteamVrProcessViews(Snapshot snapshot, Openable openable) {
    SteamVrProcessState state{};
    const auto visit = [&](const wchar_t* name) { return RecordSteamVrProcess(state, name); };
    snapshot(visit);
    if (!state.vrserver || !state.vrmonitor) openable(visit);
    return state;
}

} // namespace detail

// Convenience helper for SteamVR server detection.
inline bool IsSteamVrRunning() {
    return QuerySteamVrProcesses().vrserver;
}

} // namespace pib
