#include "OutputFormat.hpp"

#include <common/RuntimeDiagnostics.hpp>
#include <common/Util.hpp>
#include <common/protocols/UDSError.hpp>

#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace volvodiag {

void printHexBytes(const std::vector<uint8_t>& data)
{
    std::cout << common::formatHexBytesLower(data) << std::endl;
}

std::string hexNumber(uint32_t value, size_t width)
{
    std::stringstream ss;
    ss << "0x" << std::hex << std::setw(static_cast<int>(width)) << std::setfill('0') << value;
    return ss.str();
}

std::string formatCanId(uint32_t canId)
{
    return hexNumber(canId, canId > 0x7FF ? 8 : 3);
}

std::string formatBytes(const std::vector<uint8_t>& bytes)
{
    return common::formatHexBytesLower(bytes);
}

std::string csvEscape(const std::string& value)
{
    if (value.find_first_of(",\"\r\n") == std::string::npos) {
        return value;
    }

    std::string result{"\""};
    for (const auto ch : value) {
        if (ch == '"') {
            result += "\"\"";
        } else {
            result.push_back(ch);
        }
    }
    result.push_back('"');
    return result;
}

namespace {
bool gJsonOutput = false;
}

void setJsonOutput(bool enabled)
{
    gJsonOutput = enabled;
}

bool jsonOutput()
{
    return gJsonOutput;
}

std::string jsonQuote(const std::string& value)
{
    std::string result{"\""};
    for (const auto ch : value) {
        switch (ch) {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20) {
                std::ostringstream escaped;
                escaped << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                        << static_cast<unsigned>(static_cast<unsigned char>(ch));
                result += escaped.str();
            } else {
                result.push_back(ch);
            }
        }
    }
    result.push_back('"');
    return result;
}

void JsonLine::key(const std::string& name)
{
    if (!_body.empty()) {
        _body.push_back(',');
    }
    _body += jsonQuote(name);
    _body.push_back(':');
}

JsonLine& JsonLine::str(const std::string& name, const std::string& value)
{
    key(name);
    _body += jsonQuote(value);
    return *this;
}

JsonLine& JsonLine::num(const std::string& name, double value)
{
    key(name);
    // JSON has no NaN/Infinity (a conversion can divide by zero): emit null instead.
    if (!std::isfinite(value)) {
        _body += "null";
        return *this;
    }
    // Shortest faithful form: no fixed rounding, so a 0.0001-scaled value survives.
    std::ostringstream out;
    out << std::setprecision(15) << value;
    _body += out.str();
    return *this;
}

JsonLine& JsonLine::integer(const std::string& name, int64_t value)
{
    key(name);
    _body += std::to_string(value);
    return *this;
}

JsonLine& JsonLine::uinteger(const std::string& name, uint64_t value)
{
    key(name);
    _body += std::to_string(value);
    return *this;
}

JsonLine& JsonLine::boolean(const std::string& name, bool value)
{
    key(name);
    _body += value ? "true" : "false";
    return *this;
}

JsonLine& JsonLine::null(const std::string& name)
{
    key(name);
    _body += "null";
    return *this;
}

JsonLine& JsonLine::raw(const std::string& name, const std::string& json)
{
    key(name);
    _body += json;
    return *this;
}

void JsonLine::print() const
{
    std::cout << text() << std::endl;
}

void printResultLine(const ResultLine& line)
{
    if (gJsonOutput) {
        JsonLine json;
        json.str("type", "result").boolean("ok", line.ok).str("command", line.command);
        if (!line.ecu.empty()) json.str("ecu", line.ecu);
        json.str("tx", formatBytes(line.request));
        if (line.nrc) {
            json.str("nrc", hexNumber(*line.nrc, 2));
        } else {
            json.str("rx", formatBytes(line.response));
        }
        if (line.rxCanId) json.str("rx_can_id", formatCanId(*line.rxCanId));
        if (!line.detail.empty()) json.str("detail", line.detail);
        json.num("ms", line.durationMs);
        json.print();
        return;
    }
    std::ostringstream out;
    out << (line.ok ? "OK  " : "FAIL") << ' ' << line.command;
    if (!line.ecu.empty()) {
        out << "  ecu=" << line.ecu;
    }
    if (!line.request.empty()) {
        out << "  tx=[" << formatBytes(line.request) << ']';
    }
    if (line.nrc) {
        out << "  nrc=" << hexNumber(*line.nrc, 2);
        if (!line.detail.empty()) {
            out << ' ' << line.detail;
        }
    } else {
        if (!line.response.empty()) {
            out << "  rx=[" << formatBytes(line.response) << ']';
        }
        if (!line.detail.empty()) {
            out << "  " << line.detail;
        }
    }
    if (line.rxCanId) {
        out << "  rx_can_id=" << formatCanId(*line.rxCanId);
    }
    out << "  (" << std::fixed << std::setprecision(1) << line.durationMs << " ms)";
    std::cout << out.str() << std::endl;
}

void runReported(const std::string& command, const std::string& ecuLabel,
                 const std::vector<uint8_t>& request,
                 const std::function<std::vector<uint8_t>()>& action,
                 const std::function<std::string(const std::vector<uint8_t>&)>& describe,
                 const std::optional<uint32_t>* rxCanId)
{
    const auto start = std::chrono::steady_clock::now();
    const auto elapsedMs = [&]() {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - start).count();
    };
    ResultLine line;
    line.command = command;
    line.ecu = ecuLabel;
    line.request = request;
    try {
        line.response = action();
        if (rxCanId) {
            line.rxCanId = *rxCanId;
        }
        if (describe) {
            line.detail = describe(line.response);
        }
        line.durationMs = elapsedMs();
        printResultLine(line);
    }
    catch (const common::UDSError& ex) {
        // Include the NRC code and description.
        line.ok = false;
        line.nrc = ex.getErrorCode();
        line.detail = ex.what();
        line.durationMs = elapsedMs();
        printResultLine(line);
        throw;
    }
    catch (const std::exception& ex) {
        line.ok = false;
        line.detail = ex.what();
        line.durationMs = elapsedMs();
        printResultLine(line);
        throw;
    }
}

void writeFrame(std::ostream& output, std::chrono::milliseconds elapsed, const PASSTHRU_MSG& msg)
{
    const auto canId = common::canIdFromFrame(msg);
    if (gJsonOutput) {
        std::vector<uint8_t> data(msg.Data + 4, msg.Data + msg.DataSize);
        output << JsonLine().str("type", "frame").integer("t_ms", elapsed.count())
                      .str("can_id", formatCanId(canId)).integer("dlc", static_cast<int64_t>(data.size()))
                      .str("data", formatBytes(data)).integer("hw_time_us", msg.Timestamp).text()
               << std::endl;
        return;
    }
    output << elapsed.count() << ",0x" << std::hex << canId << std::dec << "," << (msg.DataSize - 4) << ",";
    output << std::hex << std::setfill('0');
    for (size_t i = 4; i < msg.DataSize; ++i) {
        if (i > 4) {
            output << ' ';
        }
        output << std::setw(2) << static_cast<unsigned>(msg.Data[i]);
    }
    // The J2534 message timestamp is the adapter's own microsecond clock, taken when the
    // frame crossed the interface. It is the only mark in this row that is free of host
    // scheduling jitter, so timing arguments must be made from it, not from time_ms.
    output << std::dec << std::setfill(' ') << ',' << msg.Timestamp << std::endl;
}

std::vector<std::string> splitCsvLine(const std::string& line)
{
    std::vector<std::string> result;
    std::stringstream ss{line};
    std::string cell;
    while (std::getline(ss, cell, ',')) {
        result.push_back(common::trim(cell));
    }
    if (!line.empty() && line.back() == ',') {
        result.push_back(std::string{});
    }
    return result;
}

uint64_t parseDecimalU64(const std::string& input, const std::string& fieldName)
{
    const auto trimmed = common::trim(input);
    // std::stoull accepts a leading '-' and wraps around: a typo like time_ms=-1 must be
    // rejected, not become a 584-million-year sleep.
    if (trimmed.empty() || trimmed.front() == '-' || trimmed.front() == '+') {
        throw std::runtime_error("Invalid decimal " + fieldName + ": " + input);
    }
    size_t processedChars = 0;
    const auto value = std::stoull(trimmed, &processedChars, 10);
    if (processedChars != trimmed.size()) {
        throw std::runtime_error("Invalid decimal " + fieldName + ": " + input);
    }
    return value;
}

DiagOutput::DiagOutput(const std::string& path, const std::string& label)
{
    if (!path.empty()) {
        _file.open(path);
        if (!_file) {
            throw std::runtime_error("Failed to open " + label + ": " + path);
        }
    }
}

void DiagOutput::each(const std::function<void(std::ostream&)>& fn)
{
    fn(std::cout);
    if (_file.is_open()) {
        fn(_file);
    }
}

void DiagOutput::fileOnly(const std::function<void(std::ostream&)>& fn)
{
    if (_file.is_open()) {
        fn(_file);
    }
}

bool DiagOutput::hasFile() const
{
    return _file.is_open();
}

void DiagOutput::line(const std::string& text)
{
    each([&text](std::ostream& os) { os << text << std::endl; });
}

} // namespace volvodiag
