#include "ProcessGuard.hpp"

#include "ExitCodes.hpp"

#include <common/CliSupport.hpp>

#include <easylogging++.h>

#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>

namespace volvodiag {

namespace {

// How long a stop request gets to unwind the running command before the process is
// terminated. Long enough for a replay/monitor loop to notice the flag and close the
// channel, short enough that an orphan is gone before anyone retries.
constexpr std::chrono::milliseconds kStopGrace{3000};

std::atomic_bool gGuardActive{false};

uint64_t fileTimeToU64(const FILETIME& ft)
{
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

// Returns a SYNCHRONIZE handle to the real parent, or nullptr when there is none to
// watch. A parent that already exited may have had its PID recycled, so a candidate
// created after this process is not our parent and is rejected.
HANDLE openParentProcess()
{
    const DWORD self = GetCurrentProcessId();
    DWORD parentPid = 0;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == self) {
            parentPid = entry.th32ParentProcessID;
            break;
        }
    }
    CloseHandle(snapshot);
    if (parentPid == 0) {
        return nullptr;
    }

    HANDLE parent = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parentPid);
    if (!parent) {
        return nullptr;
    }
    FILETIME parentCreated{}, selfCreated{}, unused1{}, unused2{}, unused3{};
    if (!GetProcessTimes(parent, &parentCreated, &unused1, &unused2, &unused3)
        || !GetProcessTimes(GetCurrentProcess(), &selfCreated, &unused1, &unused2, &unused3)
        || fileTimeToU64(parentCreated) > fileTimeToU64(selfCreated)) {
        CloseHandle(parent);
        return nullptr;
    }
    return parent;
}

void stopThenTerminate(const std::string& reason)
{
    if (!gGuardActive.load()) {
        return;
    }
    LOG(WARNING) << "process guard: " << reason << ", requesting stop";
    std::cerr << "\n" << reason << "; stopping and releasing the adapter." << std::endl;
    common::requestStop();

    const auto deadline = std::chrono::steady_clock::now() + kStopGrace;
    while (gGuardActive.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (gGuardActive.load()) {
        // The command did not unwind (blocked in a driver call or ignoring the flag).
        // Terminating is what actually frees the adapter for the next invocation.
        LOG(ERROR) << "process guard: command did not stop within grace period, terminating";
        std::cerr << "Command did not stop within " << kStopGrace.count()
                  << " ms; terminating." << std::endl;
        el::Loggers::flushAll();
        TerminateProcess(GetCurrentProcess(), static_cast<UINT>(ExitCode::GenericFailure));
    }
}

void watchdog(HANDLE parent, std::optional<std::chrono::milliseconds> maxRuntime)
{
    const DWORD waitMs = maxRuntime ? static_cast<DWORD>(maxRuntime->count()) : INFINITE;
    if (parent) {
        const auto result = WaitForSingleObject(parent, waitMs);
        CloseHandle(parent);
        if (result == WAIT_OBJECT_0) {
            stopThenTerminate("Parent process exited");
            return;
        }
    } else if (maxRuntime) {
        Sleep(waitMs);
    } else {
        return;
    }
    stopThenTerminate("--max-runtime-ms " + std::to_string(maxRuntime->count()) + " elapsed");
}

std::string readLockOwner(const std::string& path)
{
    // The owner keeps FILE_SHARE_READ, so its PID stays readable while it runs.
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }
    char buffer[64]{};
    DWORD read = 0;
    ReadFile(file, buffer, sizeof(buffer) - 1, &read, nullptr);
    CloseHandle(file);
    std::string text(buffer, read);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.pop_back();
    }
    return text;
}

} // namespace

std::string adapterLockPath()
{
    // Override for tests and for benches with several adapters, one lock per adapter.
    char overridePath[MAX_PATH + 1]{};
    const auto overrideLength = GetEnvironmentVariableA("VOLVODIAG_LOCK_PATH", overridePath, sizeof(overridePath));
    if (overrideLength > 0 && overrideLength < sizeof(overridePath)) {
        return std::string(overridePath, overrideLength);
    }
    char tempDir[MAX_PATH + 1]{};
    const auto length = GetTempPathA(MAX_PATH, tempDir);
    return std::string(tempDir, length) + "VolvoDiag.adapter.lock";
}

ProcessGuard::ProcessGuard(std::optional<std::chrono::milliseconds> maxRuntime)
{
    const auto path = adapterLockPath();
    // No write/delete sharing: a second VolvoDiag cannot open it while we live.
    // DELETE_ON_CLOSE plus kernel handle cleanup mean even a killed owner leaves no
    // stale lock behind, so there is nothing to clean up by hand.
    HANDLE lock = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
        const auto owner = readLockOwner(path);
        throw DiagError(ExitCode::DeviceError,
            "J2534 adapter is held by another VolvoDiag"
            + (owner.empty() ? std::string{} : " (PID " + owner + ")")
            + "; stop it first (taskkill /PID <pid>). Lock: " + path);
    }
    const auto pid = std::to_string(GetCurrentProcessId()) + "\n";
    DWORD written = 0;
    WriteFile(lock, pid.data(), static_cast<DWORD>(pid.size()), &written, nullptr);
    FlushFileBuffers(lock);
    _lockHandle = lock;

    gGuardActive.store(true);
    char noParentWatch[8]{};
    const auto envLength = GetEnvironmentVariableA("VOLVODIAG_NO_PARENT_WATCH", noParentWatch, sizeof(noParentWatch));
    const bool watchParent = !(envLength == 1 && noParentWatch[0] == '1');
    HANDLE parent = watchParent ? openParentProcess() : nullptr;
    if (parent || maxRuntime) {
        std::thread(watchdog, parent, maxRuntime).detach();
    }
}

ProcessGuard::~ProcessGuard()
{
    gGuardActive.store(false);
    if (_lockHandle) {
        CloseHandle(static_cast<HANDLE>(_lockHandle));
    }
}

std::optional<std::chrono::milliseconds> extractMaxRuntime(std::vector<std::string>& args)
{
    static const std::string kFlag = "--max-runtime-ms";
    std::optional<std::chrono::milliseconds> result;
    for (size_t i = 0; i < args.size();) {
        std::string value;
        if (args[i] == kFlag) {
            if (i + 1 >= args.size()) {
                throw std::runtime_error(kFlag + " requires a value");
            }
            value = args[i + 1];
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i), args.begin() + static_cast<std::ptrdiff_t>(i) + 2);
        } else if (args[i].rfind(kFlag + "=", 0) == 0) {
            value = args[i].substr(kFlag.size() + 1);
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
            continue;
        }
        size_t consumed = 0;
        unsigned long long ms = 0;
        try {
            ms = std::stoull(value, &consumed);
        }
        catch (const std::exception&) {
            consumed = 0;
        }
        if (value.empty() || consumed != value.size() || ms == 0 || ms > 0x7FFFFFFFull) {
            throw std::runtime_error(kFlag + " must be a positive number of milliseconds: " + value);
        }
        result = std::chrono::milliseconds(ms);
    }
    return result;
}

} // namespace volvodiag
