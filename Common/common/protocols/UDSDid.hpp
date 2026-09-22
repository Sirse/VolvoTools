#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace j2534 {
class J2534Channel;
}

namespace common {

enum class DidFormat {
    Ascii,
    Hex,
};

struct KnownDid {
    uint16_t id;
    const char* name;
    DidFormat format;
};

// Looks up a standard ISO 14229-1 identification DID, or nullptr if unknown.
const KnownDid* findKnownDid(uint16_t did);

// Human-readable name of a DID ("VIN", "ECU serial number", ...) or "DID 0x...." if unknown.
std::string didName(uint16_t did);

// Returns the printable string if every (non trailing-padding) byte is printable ASCII.
std::optional<std::string> decodeAscii(const std::vector<uint8_t>& data);

// Human-readable value for a DID payload. Known ASCII DIDs (and unknown DIDs that
// happen to be printable) render as text; everything else falls back to hex.
std::string decodeDidValue(uint16_t did, const std::vector<uint8_t>& data);

struct DidResponse {
    uint16_t did;
    std::vector<uint8_t> data;
};

// Parses a ReadDataByIdentifier (0x22) positive response frame: payload is
// 62 <did_hi> <did_lo> <data...>. Throws std::runtime_error on malformed input.
DidResponse parseDidResponse(const std::vector<uint8_t>& response);

struct IdentificationResult {
    uint16_t did;
    std::string name;
    std::optional<std::string> value;
    std::string error;
};

// Reads useful identity DIDs one-by-one. An unsupported DID, NRC or timeout is returned as
// an item error and never aborts the batch; this probe is informational and must not prevent
// an otherwise valid flash/read operation.
std::vector<IdentificationResult> readEcuIdentification(
    const j2534::J2534Channel& channel, uint32_t canId, unsigned long timeoutMs = 1000);

// Formats one result as "  Serial (F18C): value" or an unavailable diagnostic.
std::string formatIdentificationResult(const IdentificationResult& result);

} // namespace common
