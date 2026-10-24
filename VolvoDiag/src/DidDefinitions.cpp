#include "DidDefinitions.hpp"

#include <common/Util.hpp>

#include <boost/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>

namespace volvodiag {

namespace json = boost::json;

// ---- conversion formulas ---------------------------------------------------------

struct Conversion::Node {
    char op{'n'}; // n number, x variable, u unary minus, + - * /
    double value{0.0};
    std::shared_ptr<const Node> left;
    std::shared_ptr<const Node> right;
};

namespace {

using NodePtr = std::shared_ptr<const Conversion::Node>;

class FormulaParser {
public:
    explicit FormulaParser(const std::string& text) : _text{text} {}

    NodePtr parse()
    {
        auto node = expression();
        skipSpaces();
        if (_pos != _text.size()) {
            fail("unexpected '" + std::string(1, _text[_pos]) + "'");
        }
        return node;
    }

private:
    [[noreturn]] void fail(const std::string& what) const
    {
        throw std::runtime_error("conversion \"" + _text + "\": " + what + " at position " + std::to_string(_pos + 1));
    }

    void skipSpaces()
    {
        while (_pos < _text.size() && std::isspace(static_cast<unsigned char>(_text[_pos]))) {
            ++_pos;
        }
    }

    bool accept(char ch)
    {
        skipSpaces();
        if (_pos < _text.size() && _text[_pos] == ch) {
            ++_pos;
            return true;
        }
        return false;
    }

    static NodePtr binary(char op, NodePtr left, NodePtr right)
    {
        auto node = std::make_shared<Conversion::Node>();
        node->op = op;
        node->left = std::move(left);
        node->right = std::move(right);
        return node;
    }

    NodePtr expression()
    {
        auto node = term();
        for (;;) {
            if (accept('+')) {
                node = binary('+', node, term());
            } else if (accept('-')) {
                node = binary('-', node, term());
            } else {
                return node;
            }
        }
    }

    NodePtr term()
    {
        auto node = unary();
        for (;;) {
            if (accept('*')) {
                node = binary('*', node, unary());
            } else if (accept('/')) {
                node = binary('/', node, unary());
            } else {
                return node;
            }
        }
    }

    NodePtr unary()
    {
        if (accept('-')) {
            return binary('u', unary(), nullptr);
        }
        if (accept('+')) {
            return unary();
        }
        return primary();
    }

    NodePtr primary()
    {
        skipSpaces();
        if (_pos >= _text.size()) {
            fail("unexpected end");
        }
        if (accept('(')) {
            auto node = expression();
            if (!accept(')')) {
                fail("missing ')'");
            }
            return node;
        }
        const auto ch = _text[_pos];
        if (ch == 'x' || ch == 'X') {
            ++_pos;
            auto node = std::make_shared<Conversion::Node>();
            node->op = 'x';
            return node;
        }
        if (std::isdigit(static_cast<unsigned char>(ch)) || ch == '.') {
            auto node = std::make_shared<Conversion::Node>();
            const auto start = _pos;
            if (ch == '0' && _pos + 1 < _text.size() && (_text[_pos + 1] == 'x' || _text[_pos + 1] == 'X')) {
                _pos += 2;
                while (_pos < _text.size() && std::isxdigit(static_cast<unsigned char>(_text[_pos]))) {
                    ++_pos;
                }
                if (_pos == start + 2) {
                    fail("empty hex number");
                }
                node->value = static_cast<double>(std::stoull(_text.substr(start + 2, _pos - start - 2), nullptr, 16));
                return node;
            }
            while (_pos < _text.size()
                   && (std::isdigit(static_cast<unsigned char>(_text[_pos])) || _text[_pos] == '.'
                       || _text[_pos] == 'e' || _text[_pos] == 'E'
                       || ((_text[_pos] == '-' || _text[_pos] == '+') && _pos > start
                           && (_text[_pos - 1] == 'e' || _text[_pos - 1] == 'E')))) {
                ++_pos;
            }
            size_t used = 0;
            const auto token = _text.substr(start, _pos - start);
            try {
                node->value = std::stod(token, &used);
            }
            catch (const std::exception&) {
                used = 0;
            }
            if (used != token.size()) {
                _pos = start;
                fail("bad number '" + token + "'");
            }
            return node;
        }
        fail("unexpected '" + std::string(1, ch) + "' (only numbers, x, + - * / and parentheses are supported)");
    }

    const std::string& _text;
    size_t _pos{0};
};

double evaluate(const Conversion::Node& node, double x)
{
    switch (node.op) {
    case 'n': return node.value;
    case 'x': return x;
    case 'u': return -evaluate(*node.left, x);
    case '+': return evaluate(*node.left, x) + evaluate(*node.right, x);
    case '-': return evaluate(*node.left, x) - evaluate(*node.right, x);
    case '*': return evaluate(*node.left, x) * evaluate(*node.right, x);
    case '/': return evaluate(*node.left, x) / evaluate(*node.right, x);
    default: throw std::logic_error("bad conversion node");
    }
}

} // namespace

Conversion Conversion::parse(const std::string& text)
{
    Conversion conversion;
    conversion._text = text;
    conversion._root = FormulaParser{text}.parse();
    return conversion;
}

double Conversion::apply(double x) const
{
    return evaluate(*_root, x);
}

// ---- decoding --------------------------------------------------------------------

namespace {

std::string formatNumber(double value, const std::optional<int>& decimals)
{
    std::ostringstream out;
    if (decimals) {
        out << std::fixed << std::setprecision(*decimals) << value;
        return out.str();
    }
    if (std::isfinite(value) && std::fabs(value - std::round(value)) < 1e-9 && std::fabs(value) < 1e15) {
        out << static_cast<int64_t>(std::llround(value));
        return out.str();
    }
    out << std::setprecision(6) << value;
    return out.str();
}

} // namespace

std::vector<DecodedField> decodeDid(const DidDefinition& definition, const std::vector<uint8_t>& data)
{
    std::vector<DecodedField> fields;
    for (const auto& param : definition.params) {
        DecodedField field;
        field.name = param.name;
        field.unit = param.unit;
        const auto window = param.windowBytes();
        if (param.byte + window > data.size()) {
            field.ok = false;
            field.error = "needs bytes " + std::to_string(param.byte) + ".." + std::to_string(param.byte + window - 1)
                + ", response has " + std::to_string(data.size());
            fields.push_back(std::move(field));
            continue;
        }
        const auto first = data.cbegin() + static_cast<std::ptrdiff_t>(param.byte);

        if (param.type == DidParam::Type::Ascii) {
            std::string text;
            for (size_t i = 0; i < window; ++i) {
                const auto ch = static_cast<char>(first[static_cast<std::ptrdiff_t>(i)]);
                if (ch == '\0') {
                    break;
                }
                text.push_back(std::isprint(static_cast<unsigned char>(ch)) ? ch : '?');
            }
            field.rawText = common::formatHexBytesLower({first, first + static_cast<std::ptrdiff_t>(window)});
            field.value = text;
            fields.push_back(std::move(field));
            continue;
        }
        if (param.type == DidParam::Type::Hex) {
            field.rawText = common::formatHexBytesLower({first, first + static_cast<std::ptrdiff_t>(window)});
            field.value = field.rawText;
            fields.push_back(std::move(field));
            continue;
        }

        // Numeric: take the window as one integer, drop `bit` low bits, keep `bits`.
        uint64_t window64 = 0;
        for (size_t i = 0; i < window; ++i) {
            const auto index = param.littleEndian ? window - 1 - i : i;
            window64 = (window64 << 8) | first[static_cast<std::ptrdiff_t>(index)];
        }
        const uint64_t mask = param.bits >= 64 ? ~0ull : ((1ull << param.bits) - 1);
        const uint64_t coded = (window64 >> param.bit) & mask;

        // Unsigned and BCD values keep their full 64-bit range; only signed fields are
        // sign-extended. A cast of an unsigned 0xFFFF... to int64 would print as -1.
        bool isSigned = false;
        uint64_t unsignedRaw = coded;
        int64_t signedRaw = 0;
        if (param.type == DidParam::Type::Bcd) {
            uint64_t decimal = 0;
            for (int shift = static_cast<int>(param.bits) - 4; shift >= 0; shift -= 4) {
                const auto digit = (coded >> shift) & 0xF;
                if (digit > 9) {
                    field.ok = false;
                    field.error = "not BCD: nibble 0x" + std::string(1, "0123456789abcdef"[digit]);
                    break;
                }
                decimal = decimal * 10 + digit;
            }
            if (!field.ok) {
                fields.push_back(std::move(field));
                continue;
            }
            unsignedRaw = decimal;
        } else if (param.type == DidParam::Type::Signed) {
            isSigned = true;
            const bool negative = param.bits < 64 && ((coded >> (param.bits - 1)) & 1u);
            signedRaw = static_cast<int64_t>(negative ? (coded | ~mask) : coded);
        }
        constexpr uint64_t kInt64Max = static_cast<uint64_t>(INT64_MAX);
        if (isSigned) {
            field.raw = signedRaw;
            field.rawText = std::to_string(signedRaw);
        } else {
            field.rawUnsigned = unsignedRaw;
            if (unsignedRaw <= kInt64Max) {
                field.raw = static_cast<int64_t>(unsignedRaw);
            }
            field.rawText = std::to_string(unsignedRaw);
        }
        const double rawNumber = isSigned ? static_cast<double>(signedRaw) : static_cast<double>(unsignedRaw);

        if (!param.enumValues.empty()) {
            const auto it = field.raw ? param.enumValues.find(*field.raw) : param.enumValues.end();
            field.value = it != param.enumValues.end() ? it->second : field.rawText + " (?)";
            fields.push_back(std::move(field));
            continue;
        }
        const double physical = param.conversion ? param.conversion->apply(rawNumber) : rawNumber;
        field.number = physical;
        // Without a conversion the value is the integer itself: print it exactly rather
        // than through a double, which loses digits past 2^53.
        field.value = (!param.conversion && !param.decimals) ? field.rawText
                                                             : formatNumber(physical, param.decimals);
        fields.push_back(std::move(field));
    }
    return fields;
}

std::string formatFields(const std::vector<DecodedField>& fields)
{
    std::string text;
    for (const auto& field : fields) {
        if (!text.empty()) {
            text += ' ';
        }
        text += field.name + '=';
        if (!field.ok) {
            text += "<" + field.error + ">";
            continue;
        }
        text += field.value.find(' ') != std::string::npos ? "\"" + field.value + "\"" : field.value;
        if (!field.unit.empty()) {
            text += ' ' + field.unit;
        }
    }
    return text;
}

// ---- loading ---------------------------------------------------------------------

namespace {

constexpr const char* kFormat = "volvodiag-dids/1";

[[noreturn]] void schemaError(const std::string& origin, const std::string& path, const std::string& what)
{
    throw std::runtime_error(origin + ": " + path + ": " + what);
}

struct Context {
    const std::string& origin;
    std::string path;
    [[noreturn]] void fail(const std::string& what) const { schemaError(origin, path, what); }
    Context at(const std::string& key) const { return {origin, path + "." + key}; }
    Context at(size_t index) const { return {origin, path + "[" + std::to_string(index) + "]"}; }
};

const json::object& asObject(const json::value& value, const Context& ctx)
{
    if (!value.is_object()) {
        ctx.fail("expected an object");
    }
    return value.get_object();
}

void rejectUnknown(const json::object& object, const Context& ctx, std::initializer_list<const char*> known)
{
    for (const auto& item : object) {
        const std::string key{item.key()};
        if (std::none_of(known.begin(), known.end(), [&](const char* name) { return key == name; })) {
            ctx.fail("unknown key \"" + key + "\"");
        }
    }
}

std::string requiredString(const json::object& object, const char* key, const Context& ctx)
{
    const auto* value = object.if_contains(key);
    if (!value) {
        ctx.fail(std::string("missing \"") + key + "\"");
    }
    if (!value->is_string() || value->get_string().empty()) {
        ctx.at(key).fail("expected a non-empty string");
    }
    return std::string(value->get_string());
}

std::string optionalString(const json::object& object, const char* key, const Context& ctx)
{
    const auto* value = object.if_contains(key);
    if (!value) {
        return {};
    }
    if (!value->is_string()) {
        ctx.at(key).fail("expected a string");
    }
    return std::string(value->get_string());
}

std::optional<uint64_t> optionalUnsigned(const json::object& object, const char* key, const Context& ctx)
{
    const auto* value = object.if_contains(key);
    if (!value) {
        return std::nullopt;
    }
    if (value->is_uint64()) {
        return value->get_uint64();
    }
    if (value->is_int64() && value->get_int64() >= 0) {
        return static_cast<uint64_t>(value->get_int64());
    }
    ctx.at(key).fail("expected a non-negative integer");
}

// Identifiers are written as hex strings ("0xEEBD" or "EEBD"); a plain integer is taken
// as decimal, the way JSON reads it.
uint64_t parseId(const json::value& value, const Context& ctx, uint64_t max)
{
    uint64_t result = 0;
    if (value.is_string()) {
        try {
            result = common::parseHexU32(std::string(value.get_string()));
        }
        catch (const std::exception&) {
            ctx.fail("expected a hex identifier such as \"0xEEBD\"");
        }
    } else if (value.is_uint64() || (value.is_int64() && value.get_int64() >= 0)) {
        result = value.is_uint64() ? value.get_uint64() : static_cast<uint64_t>(value.get_int64());
    } else {
        ctx.fail("expected a hex string or an integer");
    }
    if (result > max) {
        ctx.fail("out of range");
    }
    return result;
}

int64_t parseEnumKey(const std::string& key, const Context& ctx)
{
    const auto text = common::trim(key);
    try {
        size_t used = 0;
        int64_t value = 0;
        if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
            value = static_cast<int64_t>(std::stoull(text.substr(2), &used, 16));
            used += 2;
        } else {
            value = std::stoll(text, &used, 10);
        }
        if (used == text.size() && !text.empty()) {
            return value;
        }
    }
    catch (const std::exception&) {
    }
    ctx.fail("enum key \"" + key + "\" is not a decimal or 0x value");
}

DidParam parseParam(const json::value& value, const Context& ctx, const std::optional<size_t>& didLength)
{
    const auto& object = asObject(value, ctx);
    rejectUnknown(object, ctx, {"name", "description", "byte", "bit", "bits", "endian", "type",
                                "conversion", "unit", "decimals", "enum"});
    DidParam param;
    param.name = requiredString(object, "name", ctx);
    param.description = optionalString(object, "description", ctx);
    const auto byte = optionalUnsigned(object, "byte", ctx);
    if (!byte) {
        ctx.fail("missing \"byte\"");
    }
    param.byte = static_cast<size_t>(*byte);
    param.bit = static_cast<size_t>(optionalUnsigned(object, "bit", ctx).value_or(0));
    param.bits = static_cast<size_t>(optionalUnsigned(object, "bits", ctx).value_or(8));

    const auto type = optionalString(object, "type", ctx);
    if (type.empty() || type == "unsigned") {
        param.type = DidParam::Type::Unsigned;
    } else if (type == "signed") {
        param.type = DidParam::Type::Signed;
    } else if (type == "bcd") {
        param.type = DidParam::Type::Bcd;
    } else if (type == "ascii") {
        param.type = DidParam::Type::Ascii;
    } else if (type == "hex") {
        param.type = DidParam::Type::Hex;
    } else {
        ctx.at("type").fail("must be unsigned, signed, bcd, ascii or hex");
    }

    const auto endian = optionalString(object, "endian", ctx);
    if (endian == "little") {
        param.littleEndian = true;
    } else if (!endian.empty() && endian != "big") {
        ctx.at("endian").fail("must be big or little");
    }

    const bool numeric = param.type == DidParam::Type::Unsigned || param.type == DidParam::Type::Signed
        || param.type == DidParam::Type::Bcd;
    if (param.bits == 0) {
        ctx.at("bits").fail("must be at least 1");
    }
    // Numeric fields are decoded through a 64-bit window; text fields are plain bytes.
    if (numeric && param.bits > 64) {
        ctx.at("bits").fail("numeric fields are at most 64 bits");
    }
    if (numeric && param.bit + param.bits > 64) {
        ctx.at("bit").fail("bit + bits must not exceed 64");
    }
    if (!numeric && (param.bit != 0 || param.bits % 8 != 0)) {
        ctx.fail("ascii/hex fields must be whole bytes: bit 0, bits a multiple of 8");
    }
    if (param.type == DidParam::Type::Bcd && param.bits % 4 != 0) {
        ctx.at("bits").fail("bcd needs a multiple of 4 bits");
    }
    if (param.littleEndian && param.windowBytes() < 2) {
        ctx.at("endian").fail("only meaningful for fields spanning more than one byte");
    }
    if (didLength && param.byte + param.windowBytes() > *didLength) {
        ctx.fail("does not fit in the DID length " + std::to_string(*didLength));
    }

    if (const auto* conversion = object.if_contains("conversion")) {
        if (!numeric) {
            ctx.at("conversion").fail("only numeric fields take a conversion");
        }
        if (!conversion->is_string()) {
            ctx.at("conversion").fail("expected a formula string such as \"x*0.01\"");
        }
        try {
            param.conversion = Conversion::parse(std::string(conversion->get_string()));
            (void)param.conversion->apply(1.0);
        }
        catch (const std::exception& ex) {
            ctx.at("conversion").fail(ex.what());
        }
    }
    param.unit = optionalString(object, "unit", ctx);
    if (const auto decimals = optionalUnsigned(object, "decimals", ctx)) {
        if (!numeric || *decimals > 9) {
            ctx.at("decimals").fail("must be 0..9 on a numeric field");
        }
        param.decimals = static_cast<int>(*decimals);
    }
    if (const auto* values = object.if_contains("enum")) {
        const auto enumCtx = ctx.at("enum");
        if (!numeric) {
            enumCtx.fail("only numeric fields take an enum");
        }
        if (param.conversion) {
            enumCtx.fail("a field has either an enum or a conversion, not both");
        }
        for (const auto& item : asObject(*values, enumCtx)) {
            if (!item.value().is_string()) {
                enumCtx.at(std::string(item.key())).fail("expected a text value");
            }
            const auto key = parseEnumKey(std::string(item.key()), enumCtx);
            if (!param.enumValues.emplace(key, std::string(item.value().get_string())).second) {
                enumCtx.fail("duplicate key " + std::to_string(key));
            }
        }
    }
    return param;
}

} // namespace

void loadDidDefinitions(const std::string& text, const std::string& origin,
                        std::optional<uint8_t>& ecuId, std::vector<DidDefinition>& out)
{
    boost::system::error_code ec;
    json::parse_options options;
    options.allow_comments = true;
    options.allow_trailing_commas = true;
    const auto document = json::parse(text, ec, {}, options);
    if (ec) {
        throw std::runtime_error(origin + ": invalid JSON: " + ec.message());
    }
    const Context root{origin, "$"};
    const auto& object = asObject(document, root);
    rejectUnknown(object, root, {"$schema", "format", "ecu", "dids"});
    if (requiredString(object, "format", root) != kFormat) {
        root.at("format").fail(std::string("must be \"") + kFormat + "\"");
    }
    ecuId.reset();
    if (const auto* ecu = object.if_contains("ecu")) {
        const auto ecuCtx = root.at("ecu");
        const auto& ecuObject = asObject(*ecu, ecuCtx);
        rejectUnknown(ecuObject, ecuCtx, {"id", "name"});
        const auto* id = ecuObject.if_contains("id");
        if (!id) {
            ecuCtx.fail("missing \"id\"");
        }
        ecuId = static_cast<uint8_t>(parseId(*id, ecuCtx.at("id"), 0xFF));
        (void)optionalString(ecuObject, "name", ecuCtx);
    }
    const auto* dids = object.if_contains("dids");
    if (!dids || !dids->is_array()) {
        root.fail("missing \"dids\" array");
    }
    std::set<uint16_t> seen;
    size_t index = 0;
    for (const auto& item : dids->get_array()) {
        const auto ctx = root.at("dids").at(index++);
        const auto& didObject = asObject(item, ctx);
        rejectUnknown(didObject, ctx, {"did", "name", "description", "length", "params"});
        DidDefinition definition;
        const auto* did = didObject.if_contains("did");
        if (!did) {
            ctx.fail("missing \"did\"");
        }
        definition.did = static_cast<uint16_t>(parseId(*did, ctx.at("did"), 0xFFFF));
        if (!seen.insert(definition.did).second) {
            ctx.at("did").fail("duplicate DID in this file");
        }
        definition.name = requiredString(didObject, "name", ctx);
        definition.description = optionalString(didObject, "description", ctx);
        if (const auto length = optionalUnsigned(didObject, "length", ctx)) {
            definition.length = static_cast<size_t>(*length);
        }
        const auto* params = didObject.if_contains("params");
        if (params) {
            if (!params->is_array()) {
                ctx.at("params").fail("expected an array");
            }
            std::set<std::string> names;
            size_t paramIndex = 0;
            for (const auto& paramValue : params->get_array()) {
                const auto paramCtx = ctx.at("params").at(paramIndex++);
                auto param = parseParam(paramValue, paramCtx, definition.length);
                if (!names.insert(param.name).second) {
                    paramCtx.at("name").fail("duplicate parameter name \"" + param.name + "\"");
                }
                definition.params.push_back(std::move(param));
            }
        }
        out.push_back(std::move(definition));
    }
}

void DidCatalog::load(const std::string& path)
{
    namespace fs = std::filesystem;
    const fs::path root{path};
    if (fs::is_directory(root)) {
        std::vector<fs::path> files;
        for (const auto& entry : fs::directory_iterator(root)) {
            if (entry.is_regular_file() && common::toLower(entry.path().extension().string()) == ".json") {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end());
        if (files.empty()) {
            throw std::runtime_error("No *.json DID definitions in " + path);
        }
        for (const auto& file : files) {
            loadFile(file.string());
        }
        return;
    }
    loadFile(path);
}

void DidCatalog::loadFile(const std::string& path)
{
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        throw std::runtime_error("Failed to open DID definitions: " + path);
    }
    std::stringstream buffer;
    buffer << input.rdbuf();
    std::optional<uint8_t> ecuId;
    std::vector<DidDefinition> definitions;
    loadDidDefinitions(buffer.str(), path, ecuId, definitions);
    for (auto& definition : definitions) {
        const auto did = definition.did;
        const bool inserted = ecuId
            ? _byEcu.emplace(std::make_pair(*ecuId, did), std::move(definition)).second
            : _generic.emplace(did, std::move(definition)).second;
        if (!inserted) {
            std::ostringstream id;
            id << "0x" << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << did;
            throw std::runtime_error(path + ": DID " + id.str() + " is already defined by another file"
                + (ecuId ? " for this ECU" : ""));
        }
    }
}

const DidDefinition* DidCatalog::find(uint8_t ecuId, uint16_t did) const
{
    if (const auto it = _byEcu.find({ecuId, did}); it != _byEcu.end()) {
        return &it->second;
    }
    if (const auto it = _generic.find(did); it != _generic.end()) {
        return &it->second;
    }
    return nullptr;
}

} // namespace volvodiag
