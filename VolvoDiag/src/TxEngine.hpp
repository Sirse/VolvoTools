#pragma once

#include "VolvoDiagOptions.hpp"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace j2534 {
class J2534Channel;
}

namespace volvodiag {

// ---- pure helpers (unit-tested) -------------------------------------------------

// "0x440.b5=0x90" replaces byte 5; "0x440.b5.3=1" replaces bit 3 of byte 5.
ByteOverride parseByteOverride(const std::string& input);

// Patches every override for canId into data. Throws when an override addresses a byte
// the frame does not have: silently sending an unpatched frame would fake the experiment.
void applyByteOverrides(uint32_t canId, std::vector<uint8_t>& data,
                        const std::vector<ByteOverride>& overrides);

// "0x7E:100:00BB9F" or "7E:100:00 BB 9F" -> id 0x7E, every 100 ms, 3 data bytes.
PeriodicFrame parsePeriodicFrame(const std::string& input);

// One parsePeriodicFrame spec per line; blank lines and '#' comments are skipped.
std::vector<PeriodicFrame> readPeriodicFrames(const std::string& path);

// Offset of a recorded frame from the start of its pass, scaled by playback speed.
std::chrono::microseconds replayOffset(uint64_t frameTimeMs, uint64_t firstTimeMs, double rateScale);

// Gap inserted between two --loop passes: the recording's mean inter-frame interval, so
// the wrap from the last frame back to the first looks like any other step.
std::chrono::microseconds loopGap(const std::vector<ReplayFrame>& frames, double rateScale);

// ---- engine ---------------------------------------------------------------------

// Owns the raw CAN channel for a transmit command and, with --monitor, records every
// frame that crosses it. Single-threaded on purpose: J2534 DLLs are not reliably
// re-entrant per channel, so reception happens in the gaps of the transmit schedule
// instead of on a second thread.
class TxSession {
public:
    TxSession(const j2534::J2534Channel& channel, const std::string& monitorPath);
    ~TxSession();

    TxSession(const TxSession&) = delete;
    TxSession& operator=(const TxSession&) = delete;

    struct Frame {
        uint32_t canId;
        std::vector<uint8_t> data;
    };

    // Transmits the frames in one PassThruWriteMsgs call.
    void send(const std::vector<Frame>& frames, unsigned long timeoutMs);

    // Waits until the deadline, recording received frames meanwhile. The last stretch is
    // spun rather than slept, so the caller wakes within tens of microseconds of it.
    // Returns false as soon as a stop is requested; the caller must then not transmit.
    [[nodiscard]] bool waitUntil(std::chrono::steady_clock::time_point deadline);

    // Collects frames that arrived since the last call without waiting.
    void drain();

    std::chrono::steady_clock::time_point start() const { return _start; }
    size_t sentCount() const { return _sent; }
    size_t receivedCount() const { return _received; }

private:
    void readAvailable(unsigned long timeoutMs);
    void writeHostTxRow(const Frame& frame);

    const j2534::J2534Channel& _channel;
    std::chrono::steady_clock::time_point _start;
    std::unique_ptr<std::ofstream> _monitor;
    bool _loopback{false};
    bool _timerRaised{false};
    size_t _sent{0};
    size_t _received{0};
    std::chrono::steady_clock::time_point _lastClear;
};

} // namespace volvodiag
