#include "TxEngine.hpp"

#include "OutputFormat.hpp"

#include <common/CliSupport.hpp>
#include <common/Util.hpp>
#include <j2534/J2534Channel.hpp>

#include <easylogging++.h>

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <stdexcept>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>

namespace volvodiag {

namespace {

// Below this much remaining time the engine stops sleeping and spins: a Windows sleep
// overshoots by up to a timer tick even at 1 ms resolution.
constexpr auto kSpinWindow = std::chrono::microseconds(1500);

// Without --monitor the pass-all filter still queues every bus frame; a full RX buffer
// makes some adapters stall TX, so it is emptied on this cadence.
constexpr auto kClearInterval = std::chrono::milliseconds(100);

std::string stripSpaces(const std::string& input)
{
    std::string result;
    for (const auto ch : input) {
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            result.push_back(ch);
        }
    }
    return result;
}

size_t parseDecimal(const std::string& text, const std::string& what, const std::string& input)
{
    if (text.empty() || !std::all_of(text.cbegin(), text.cend(),
                                     [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)); })) {
        throw std::runtime_error("Invalid " + what + " in \"" + input + "\"");
    }
    return static_cast<size_t>(std::stoull(text));
}

uint8_t parseByteValue(const std::string& text, const std::string& input)
{
    uint32_t value = 0;
    try {
        value = common::parseHexU32(text);
    }
    catch (const std::exception&) {
        throw std::runtime_error("Invalid value in \"" + input + "\"");
    }
    if (value > 0xFF) {
        throw std::runtime_error("Value does not fit in a byte in \"" + input + "\"");
    }
    return static_cast<uint8_t>(value);
}

void writeDataBytes(std::ostream& os, const uint8_t* data, size_t size)
{
    os << std::hex << std::setfill('0');
    for (size_t i = 0; i < size; ++i) {
        if (i > 0) {
            os << ' ';
        }
        os << std::setw(2) << static_cast<unsigned>(data[i]);
    }
    os << std::dec << std::setfill(' ');
}

} // namespace

ByteOverride parseByteOverride(const std::string& rawInput)
{
    const auto input = stripSpaces(rawInput);
    const auto equals = input.find('=');
    const auto marker = common::toLower(input).find(".b");
    if (equals == std::string::npos || marker == std::string::npos || marker > equals) {
        throw std::runtime_error("--set expects ID.bN=VALUE or ID.bN.BIT=0|1, got \"" + rawInput + "\"");
    }
    ByteOverride result;
    try {
        result.canId = common::parseHexU32(input.substr(0, marker));
    }
    catch (const std::exception&) {
        throw std::runtime_error("Invalid CAN id in \"" + rawInput + "\"");
    }
    if (result.canId > 0x1FFFFFFF) {
        throw std::runtime_error("CAN id must fit in 29 bits in \"" + rawInput + "\"");
    }

    const auto position = input.substr(marker + 2, equals - marker - 2);
    const auto value = input.substr(equals + 1);
    const auto bitDot = position.find('.');
    result.index = parseDecimal(position.substr(0, bitDot), "byte index", rawInput);
    if (result.index > 7) {
        throw std::runtime_error("Byte index must be 0..7 in \"" + rawInput + "\"");
    }
    if (bitDot == std::string::npos) {
        result.value = parseByteValue(value, rawInput);
        result.mask = 0xFF;
        return result;
    }
    const auto bit = parseDecimal(position.substr(bitDot + 1), "bit index", rawInput);
    if (bit > 7) {
        throw std::runtime_error("Bit index must be 0..7 in \"" + rawInput + "\"");
    }
    if (value != "0" && value != "1") {
        throw std::runtime_error("A bit override takes 0 or 1 in \"" + rawInput + "\"");
    }
    result.mask = static_cast<uint8_t>(1u << bit);
    result.value = value == "1" ? result.mask : 0;
    return result;
}

void applyByteOverrides(uint32_t canId, std::vector<uint8_t>& data, const std::vector<ByteOverride>& overrides)
{
    for (const auto& item : overrides) {
        if (item.canId != canId) {
            continue;
        }
        if (item.index >= data.size()) {
            throw std::runtime_error("--set " + formatCanId(canId) + ".b" + std::to_string(item.index)
                + " addresses a byte past dlc " + std::to_string(data.size()));
        }
        data[item.index] = static_cast<uint8_t>((data[item.index] & ~item.mask) | (item.value & item.mask));
    }
}

PeriodicFrame parsePeriodicFrame(const std::string& input)
{
    const auto first = input.find(':');
    const auto second = first == std::string::npos ? std::string::npos : input.find(':', first + 1);
    if (second == std::string::npos) {
        throw std::runtime_error("--frame expects ID:PERIOD_MS:DATA, got \"" + input + "\"");
    }
    PeriodicFrame frame;
    try {
        frame.canId = common::parseHexU32(input.substr(0, first));
    }
    catch (const std::exception&) {
        throw std::runtime_error("Invalid CAN id in \"" + input + "\"");
    }
    if (frame.canId > 0x1FFFFFFF) {
        throw std::runtime_error("CAN id must fit in 29 bits in \"" + input + "\"");
    }
    frame.periodMs = parseDecimal(common::trim(input.substr(first + 1, second - first - 1)), "period", input);
    if (frame.periodMs == 0) {
        throw std::runtime_error("Period must be greater than zero in \"" + input + "\"");
    }
    const auto data = stripSpaces(input.substr(second + 1));
    frame.data = data.empty() ? std::vector<uint8_t>{} : common::parseHexBytes(data);
    if (frame.data.size() > 8) {
        throw std::runtime_error("Raw CAN data must be at most 8 bytes in \"" + input + "\"");
    }
    return frame;
}

std::vector<PeriodicFrame> readPeriodicFrames(const std::string& path)
{
    std::ifstream input{path};
    if (!input) {
        throw std::runtime_error("Failed to open frames file: " + path);
    }
    std::vector<PeriodicFrame> frames;
    std::string line;
    size_t lineNumber = 0;
    while (std::getline(input, line)) {
        ++lineNumber;
        const auto comment = line.find('#');
        const auto text = common::trim(comment == std::string::npos ? line : line.substr(0, comment));
        if (text.empty()) {
            continue;
        }
        try {
            frames.push_back(parsePeriodicFrame(text));
        }
        catch (const std::exception& ex) {
            throw std::runtime_error(path + ":" + std::to_string(lineNumber) + ": " + ex.what());
        }
    }
    if (frames.empty()) {
        throw std::runtime_error("Frames file has no frames: " + path);
    }
    return frames;
}

std::chrono::microseconds replayOffset(uint64_t frameTimeMs, uint64_t firstTimeMs, double rateScale)
{
    const auto deltaMs = frameTimeMs > firstTimeMs ? frameTimeMs - firstTimeMs : 0;
    return std::chrono::microseconds(static_cast<int64_t>(static_cast<double>(deltaMs) * 1000.0 / rateScale));
}

std::chrono::microseconds loopGap(const std::vector<ReplayFrame>& frames, double rateScale)
{
    if (frames.size() < 2) {
        return std::chrono::microseconds(static_cast<int64_t>(1000.0 / rateScale));
    }
    const auto span = replayOffset(frames.back().timeMs, frames.front().timeMs, rateScale);
    return std::max(std::chrono::microseconds(1), span / static_cast<int64_t>(frames.size() - 1));
}

TxSession::TxSession(const j2534::J2534Channel& channel, const std::string& monitorPath)
    : _channel{channel}
{
    // Raise the system timer to 1 ms for the lifetime of the command. At the default
    // 15.6 ms tick every sleep overshoots by up to a tick; that, not the adapter, is what
    // capped replay at ~37 frames/s.
    _timerRaised = timeBeginPeriod(1) == TIMERR_NOERROR;

    if (!monitorPath.empty()) {
        _monitor = std::make_unique<std::ofstream>(monitorPath);
        if (!*_monitor) {
            throw std::runtime_error("Failed to open monitor output: " + monitorPath);
        }
        // Loopback makes the adapter hand our own frames back with its hardware
        // timestamp, so TX and RX rows share one clock. Adapters that refuse it get
        // host-side TX rows with an empty hw_time_us instead.
        std::vector<SCONFIG> config(1);
        config[0].Parameter = LOOPBACK;
        config[0].Value = 1;
        _loopback = _channel.setConfig(config) == STATUS_NOERROR;
        LOG(INFO) << "tx monitor " << monitorPath << " loopback=" << _loopback;
        // Same leading columns as monitor output, so the file replays as it is.
        *_monitor << "time_ms,can_id,dlc,data,hw_time_us,dir\n";
    }
    _channel.clearRx();
    _start = std::chrono::steady_clock::now();
    _lastClear = _start;
}

TxSession::~TxSession()
{
    if (_timerRaised) {
        timeEndPeriod(1);
    }
    if (_monitor) {
        try {
            drain();
        }
        catch (const std::exception& ex) {
            LOG(WARNING) << "tx monitor final drain failed: " << ex.what();
        }
        _monitor->flush();
    }
}

void TxSession::send(const std::vector<Frame>& frames, unsigned long timeoutMs)
{
    if (frames.empty()) {
        return;
    }
    std::vector<PASSTHRU_MSG> msgs;
    msgs.reserve(frames.size());
    for (const auto& frame : frames) {
        msgs.push_back(common::makePassThruMsg(_channel.getProtocolId(), _channel.getTxFlags(),
                                               common::makeCanFrame(frame.canId, frame.data)));
    }
    unsigned long written = static_cast<unsigned long>(msgs.size());
    const auto status = _channel.writeMsgs(msgs, written, timeoutMs);
    if (status != STATUS_NOERROR || written != msgs.size()) {
        throw std::runtime_error("Failed to transmit raw CAN frames (" + std::to_string(written) + "/"
            + std::to_string(msgs.size()) + "): " + common::j2534StatusToString(status));
    }
    _sent += frames.size();
    if (_monitor && !_loopback) {
        for (const auto& frame : frames) {
            writeHostTxRow(frame);
        }
    }
}

void TxSession::writeHostTxRow(const Frame& frame)
{
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - _start).count();
    auto& os = *_monitor;
    os << elapsed << ',' << formatCanId(frame.canId) << ',' << frame.data.size() << ',';
    writeDataBytes(os, frame.data.data(), frame.data.size());
    os << ",,tx\n";
}

void TxSession::readAvailable(unsigned long timeoutMs)
{
    std::vector<PASSTHRU_MSG> msgs(64);
    const auto status = _channel.readMsgs(msgs, timeoutMs);
    if (msgs.empty() && status != STATUS_NOERROR && status != ERR_TIMEOUT && status != ERR_BUFFER_EMPTY) {
        throw std::runtime_error("Failed to read raw CAN frames: " + common::j2534StatusToString(status));
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - _start).count();
    auto& os = *_monitor;
    for (const auto& msg : msgs) {
        if (msg.DataSize < 4) {
            continue; // status indications carry no frame
        }
        const bool isTx = (msg.RxStatus & TX_MSG_TYPE) != 0;
        if (!isTx) {
            ++_received;
        }
        os << elapsed << ',' << formatCanId(common::canIdFromFrame(msg)) << ',' << (msg.DataSize - 4) << ',';
        writeDataBytes(os, msg.Data + 4, msg.DataSize - 4);
        os << ',' << msg.Timestamp << ',' << (isTx ? "tx" : "rx") << '\n';
    }
}

void TxSession::drain()
{
    if (_monitor) {
        readAvailable(0);
    } else if (std::chrono::steady_clock::now() - _lastClear >= kClearInterval) {
        _channel.clearRx();
        _lastClear = std::chrono::steady_clock::now();
    }
}

bool TxSession::waitUntil(std::chrono::steady_clock::time_point deadline)
{
    // Every slice below is at most 50 ms, so Ctrl-C (or the process guard) ends a long
    // gap in a recording within one slice instead of when the next frame falls due.
    for (;;) {
        if (common::stopRequested.load()) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return true;
        }
        const auto remaining = deadline - now;
        if (remaining <= kSpinWindow) {
            if (_monitor) {
                readAvailable(0);
            }
            std::this_thread::yield();
            continue;
        }
        const auto sleepMs = static_cast<unsigned long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            remaining - kSpinWindow).count());
        if (_monitor) {
            // The read itself is the wait: it returns as soon as frames arrive.
            readAvailable(std::max(1ul, std::min(sleepMs, 50ul)));
        } else {
            drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max(1ul, std::min(sleepMs, 50ul))));
        }
    }
}

} // namespace volvodiag
