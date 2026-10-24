#include "BitBaseline.hpp"

#include <common/Util.hpp>

#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace volvodiag {

namespace {

std::string hex8(const std::array<uint8_t, 8>& bytes)
{
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (const auto value : bytes) {
        out << std::setw(2) << static_cast<unsigned>(value);
    }
    return out.str();
}

std::array<uint8_t, 8> parseHex8(const std::string& text, const std::string& context)
{
    const auto bytes = common::parseHexBytes(text);
    if (bytes.size() != 8) {
        throw std::runtime_error("Bit baseline expects 8 bytes per mask: " + context);
    }
    std::array<uint8_t, 8> result{};
    std::copy(bytes.cbegin(), bytes.cend(), result.begin());
    return result;
}

} // namespace

void BitBaseline::observe(uint32_t canId, const uint8_t* data, size_t length)
{
    auto& state = _states[canId];
    for (size_t i = 0; i < length && i < 8; ++i) {
        state.seen1[i] |= data[i];
        state.seen0[i] |= static_cast<uint8_t>(~data[i]);
    }
}

bool BitBaseline::isNovel(uint32_t canId, size_t byte, size_t bit, bool value) const
{
    const auto it = _states.find(canId);
    if (it == _states.end() || byte >= 8 || bit >= 8) {
        return true;
    }
    const auto mask = static_cast<uint8_t>(1u << bit);
    return ((value ? it->second.seen1[byte] : it->second.seen0[byte]) & mask) == 0;
}

void BitBaseline::save(const std::string& path) const
{
    std::ofstream out(path);
    if (!out) {
        throw std::runtime_error("Failed to write baseline file: " + path);
    }
    for (const auto& [canId, state] : _states) {
        out << "bits,0x" << std::hex << canId << std::dec << ',' << hex8(state.seen0) << ','
            << hex8(state.seen1) << '\n';
    }
}

BitBaseline BitBaseline::load(const std::string& path)
{
    std::ifstream in(path);
    if (!in) {
        throw std::runtime_error("Failed to open baseline file: " + path);
    }
    BitBaseline baseline;
    std::string line;
    size_t lineNumber = 0;
    while (std::getline(in, line)) {
        ++lineNumber;
        const auto text = common::trim(line);
        if (text.empty()) {
            continue;
        }
        const auto context = path + ":" + std::to_string(lineNumber);
        std::vector<std::string> cells;
        std::stringstream stream(text);
        for (std::string cell; std::getline(stream, cell, ',');) {
            cells.push_back(common::trim(cell));
        }
        if (cells.size() != 4 || cells[0] != "bits") {
            throw std::runtime_error("Not a bit baseline line (record it with --baseline-key bits): " + context);
        }
        auto& state = baseline._states[common::parseHexU32(cells[1])];
        state.seen0 = parseHex8(cells[2], context);
        state.seen1 = parseHex8(cells[3], context);
    }
    return baseline;
}

std::vector<BitEvent> BitEventDetector::feed(uint32_t canId, const uint8_t* data, size_t length, bool& newId)
{
    newId = false;
    std::vector<BitEvent> events;
    const auto previous = _last.find(canId);
    const bool first = previous == _last.end();
    if (!_baseline.knows(canId)) {
        newId = _announced.insert(canId).second;
    } else {
        for (size_t byte = 0; byte < length && byte < 8; ++byte) {
            for (size_t bit = 0; bit < 8; ++bit) {
                const bool value = (data[byte] >> bit) & 1u;
                if (!_baseline.isNovel(canId, byte, bit, value)) {
                    continue;
                }
                int from = -1;
                if (!first && byte < previous->second.size()) {
                    from = (previous->second[byte] >> bit) & 1u;
                    if (from == static_cast<int>(value)) {
                        continue; // already reported when it changed to this value
                    }
                }
                events.push_back({byte, bit, from, value ? 1 : 0});
            }
        }
    }
    _last[canId].assign(data, data + length);
    return events;
}

} // namespace volvodiag
