#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace volvodiag {

// Keeps one VolvoDiag at a time on the adapter and makes sure an orphaned one lets go.
//
// A J2534 adapter accepts one owner. When a harness kills its shell, the child VolvoDiag
// usually gets no console event at all (the parent is terminated, not interrupted), keeps
// running and keeps the channel; the next invocation then fails with an unexplained
// "Failed to open J2534 channel". The guard closes both halves of that:
//   * an exclusive lock file names the owning PID, so a second invocation fails fast with
//     "adapter held by VolvoDiag PID N" before touching the adapter;
//   * a watchdog thread requests a graceful stop when the parent process exits or when
//     the optional runtime budget runs out, and terminates the process after a grace
//     period if the running command does not unwind on its own. Process exit is what
//     releases the adapter, so the hard stop is the guarantee, the graceful one the courtesy.
//     Set VOLVODIAG_NO_PARENT_WATCH=1 when launching through a wrapper that exits early.
class ProcessGuard {
public:
    // Throws DiagError(DeviceError) when another live VolvoDiag holds the lock.
    ProcessGuard(std::optional<std::chrono::milliseconds> maxRuntime);
    ~ProcessGuard();

    ProcessGuard(const ProcessGuard&) = delete;
    ProcessGuard& operator=(const ProcessGuard&) = delete;

private:
    void* _lockHandle{nullptr};
};

// Removes "--max-runtime-ms <N>" / "--max-runtime-ms=<N>" from argv so the per-command
// parsers never see it, and returns the value. It is a process-level option, valid with
// every command. Throws std::runtime_error on a malformed value.
std::optional<std::chrono::milliseconds> extractMaxRuntime(std::vector<std::string>& args);

// Path of the adapter lock file: VOLVODIAG_LOCK_PATH, else %TEMP%\VolvoDiag.adapter.lock.
std::string adapterLockPath();

} // namespace volvodiag
