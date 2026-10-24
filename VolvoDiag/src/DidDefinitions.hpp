#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace volvodiag {

// DID decoding definitions (format "volvodiag-dids/1"; the reference is
// VolvoDiag/schema/dids.schema.json, the walkthrough in the README).
//
// The model follows ODX (ISO 22901) - a DID is a list of parameters, each with a
// position, a coded type and a conversion - but in a compact JSON that people fill by
// hand. Conversions are formulas over the raw value x in the style VIDA/CARCOM uses
// (e.g. "x*0.01", "(x-400)/10"), so values taken from VIDA need no translation.

// A parsed conversion formula: + - * / unary minus, parentheses, decimal or 0x numbers
// and the variable x.
class Conversion {
public:
    static Conversion parse(const std::string& text); // throws std::runtime_error
    double apply(double x) const;
    const std::string& text() const { return _text; }

    struct Node;

private:
    std::string _text;
    std::shared_ptr<const Node> _root;
};

struct DidParam {
    enum class Type { Unsigned, Signed, Ascii, Hex, Bcd };

    std::string name;
    std::string description;
    size_t byte{0};  // first byte of the field in the DID data (after 62 xx xx)
    size_t bit{0};   // low bits dropped from the big-endian window (0 = field ends at bit 0)
    size_t bits{8};  // field width
    bool littleEndian{false};
    Type type{Type::Unsigned};
    std::optional<Conversion> conversion;
    std::string unit;
    std::optional<int> decimals;
    std::map<int64_t, std::string> enumValues;

    // Bytes the field needs: byte .. byte + windowBytes() - 1.
    size_t windowBytes() const { return (bit + bits + 7) / 8; }
};

struct DidDefinition {
    uint16_t did{0};
    std::string name;
    std::string description;
    std::optional<size_t> length; // expected data length in bytes, when known
    std::vector<DidParam> params;
};

struct DecodedField {
    std::string name;
    bool ok{true};
    std::string error;          // why the field could not be decoded
    std::optional<int64_t> raw;          // coded value of signed fields (and unsigned ones that fit)
    std::optional<uint64_t> rawUnsigned; // coded value of unsigned/bcd fields, full 64-bit range
    std::string rawText;        // coded value as text (ascii/hex/bcd, or the integer)
    std::optional<double> number; // physical value when numeric and not an enum text
    std::string value;          // display value without unit
    std::string unit;
};

// Decodes every parameter; a field that does not fit the data is reported, not thrown.
std::vector<DecodedField> decodeDid(const DidDefinition& definition, const std::vector<uint8_t>& data);

// "Seatbelt=on CoolantTemp=85 °C"
std::string formatFields(const std::vector<DecodedField>& fields);

class DidCatalog {
public:
    // Loads one definitions file, or every *.json file of a directory. Throws with the
    // file and the JSON path of the first problem.
    void load(const std::string& path);

    // A definition for this ECU wins over a generic one (a file without "ecu").
    const DidDefinition* find(uint8_t ecuId, uint16_t did) const;

    size_t size() const { return _byEcu.size() + _generic.size(); }

private:
    void loadFile(const std::string& path);

    std::map<std::pair<uint8_t, uint16_t>, DidDefinition> _byEcu;
    std::map<uint16_t, DidDefinition> _generic;
};

// Parses a definitions document from text; exposed for tests.
void loadDidDefinitions(const std::string& text, const std::string& origin,
                        std::optional<uint8_t>& ecuId, std::vector<DidDefinition>& out);

} // namespace volvodiag
