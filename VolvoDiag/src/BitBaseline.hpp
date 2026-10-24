#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace volvodiag {

// monitor --baseline-key bits: which value every bit of every CAN id took while the
// baseline was recorded. A bit that only ever read 0 in the baseline and now reads 1 is
// an event caused by whatever was done since - the bench's bit_events.py, built in.
class BitBaseline {
public:
    struct State {
        std::array<uint8_t, 8> seen0{}; // bit set = this bit was observed as 0
        std::array<uint8_t, 8> seen1{}; // bit set = this bit was observed as 1
    };

    void observe(uint32_t canId, const uint8_t* data, size_t length);
    bool knows(uint32_t canId) const { return _states.count(canId) != 0; }
    // True when the baseline never saw this bit of this id take this value.
    bool isNovel(uint32_t canId, size_t byte, size_t bit, bool value) const;

    // One line per id: bits,<can id>,<seen0 as 16 hex digits>,<seen1 as 16 hex digits>
    void save(const std::string& path) const;
    static BitBaseline load(const std::string& path);

    size_t size() const { return _states.size(); }

private:
    std::map<uint32_t, State> _states;
};

struct BitEvent {
    size_t byte{0};
    size_t bit{0};
    int from{-1}; // previous value of the bit in this session, -1 on the id's first frame
    int to{0};
};

// Turns a frame stream into bit events against a baseline. A bit is reported when it
// takes a value the baseline never had and differs from its last value in this session,
// so a toggling signal reports every edge while a steady novel bit reports once.
class BitEventDetector {
public:
    explicit BitEventDetector(const BitBaseline& baseline) : _baseline{baseline} {}

    // newId is set on the first frame of an id the baseline does not know at all; such
    // frames produce no bit events (every bit would be novel).
    std::vector<BitEvent> feed(uint32_t canId, const uint8_t* data, size_t length, bool& newId);

private:
    const BitBaseline& _baseline;
    std::map<uint32_t, std::vector<uint8_t>> _last;
    std::set<uint32_t> _announced;
};

} // namespace volvodiag
