#include "DidDefinitions.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

using namespace volvodiag;

namespace {

std::vector<DidDefinition> load(const std::string& text, std::optional<uint8_t>* ecu = nullptr)
{
    std::optional<uint8_t> ecuId;
    std::vector<DidDefinition> out;
    loadDidDefinitions(text, "test.json", ecuId, out);
    if (ecu) {
        *ecu = ecuId;
    }
    return out;
}

std::string errorOf(const std::string& text)
{
    try {
        load(text);
    }
    catch (const std::runtime_error& ex) {
        return ex.what();
    }
    return {};
}

std::string doc(const std::string& params, const std::string& didExtra = "")
{
    return R"({"format":"volvodiag-dids/1","dids":[{"did":"0xFD00","name":"T")" + didExtra
        + R"(,"params":[)" + params + "]}]}";
}

} // namespace

TEST(DidConversion, EvaluatesVidaStyleFormulas)
{
    EXPECT_DOUBLE_EQ(Conversion::parse("x*0.01").apply(8000), 80.0);
    EXPECT_DOUBLE_EQ(Conversion::parse("(x-400)/10").apply(650), 25.0);
    EXPECT_DOUBLE_EQ(Conversion::parse("x*0.75-48").apply(100), 27.0);
    EXPECT_DOUBLE_EQ(Conversion::parse("-x + 0x10").apply(1), 15.0);
    EXPECT_DOUBLE_EQ(Conversion::parse("2*3+4*5").apply(0), 26.0);
    EXPECT_DOUBLE_EQ(Conversion::parse("x / 2 / 2").apply(8), 2.0);
    EXPECT_DOUBLE_EQ(Conversion::parse("1.5e2").apply(0), 150.0);
}

TEST(DidConversion, RejectsUnsupportedSyntax)
{
    for (const auto* bad : {"", "x*", "(x", "x)", "y+1", "x^2", "pow(x,2)", "1..2", "0x"}) {
        EXPECT_THROW(Conversion::parse(bad), std::runtime_error) << bad;
    }
}

TEST(DidDefinitions, DecodesEveryFieldKind)
{
    const auto defs = load(doc(R"(
        {"name":"Seatbelt","byte":0,"bit":3,"bits":1,"enum":{"0":"off","1":"on"}},
        {"name":"Gear","byte":0,"bit":4,"bits":4,"enum":{"3":"D","0xF":"invalid"}},
        {"name":"Coolant","byte":1,"conversion":"x-40","unit":"C"},
        {"name":"Speed","byte":2,"bits":16,"conversion":"x*0.01","decimals":2},
        {"name":"Torque","byte":4,"bits":12,"bit":4,"type":"signed","conversion":"x*0.5"},
        {"name":"Counter","byte":5,"bits":4,"type":"bcd"},
        {"name":"Le","byte":2,"bits":16,"endian":"little"},
        {"name":"Id","byte":0,"bits":16,"type":"hex"})"));
    ASSERT_EQ(defs.size(), 1u);
    const auto fields = decodeDid(defs[0], {0x3A, 0x7D, 0x1F, 0x40, 0xFF, 0x67});
    ASSERT_EQ(fields.size(), 8u);
    EXPECT_EQ(fields[0].value, "on");
    EXPECT_EQ(fields[1].value, "D");
    EXPECT_EQ(fields[2].value, "85");
    EXPECT_EQ(fields[2].unit, "C");
    EXPECT_EQ(fields[3].value, "80.00");
    ASSERT_TRUE(fields[3].number);
    EXPECT_DOUBLE_EQ(*fields[3].number, 80.0);
    EXPECT_EQ(fields[4].raw, -10);  // 0xFF6 as 12-bit two's complement
    EXPECT_EQ(fields[4].value, "-5");
    EXPECT_EQ(fields[5].value, "7");
    EXPECT_EQ(fields[6].raw, 0x401F);
    EXPECT_EQ(fields[7].value, "3a 7d");
    EXPECT_EQ(formatFields({fields[0], fields[2]}), "Seatbelt=on Coolant=85 C");
}

TEST(DidDefinitions, UnsignedSixtyFourBitFieldsStayUnsigned)
{
    const auto defs = load(doc(R"(
        {"name":"U","byte":0,"bits":64},
        {"name":"S","byte":0,"bits":64,"type":"signed"},
        {"name":"Scaled","byte":0,"bits":64,"conversion":"x/2"})"));
    const auto fields = decodeDid(defs[0], std::vector<uint8_t>(8, 0xFF));
    ASSERT_TRUE(fields[0].rawUnsigned);
    EXPECT_EQ(*fields[0].rawUnsigned, UINT64_MAX);
    EXPECT_FALSE(fields[0].raw);                      // does not fit int64
    EXPECT_EQ(fields[0].value, "18446744073709551615"); // exact, not via double
    EXPECT_EQ(fields[1].raw, -1);
    EXPECT_EQ(fields[1].value, "-1");
    ASSERT_TRUE(fields[2].number);
    EXPECT_GT(*fields[2].number, 9.2e18);             // positive, not -0.5
}

TEST(DidDefinitions, ReportsProblemsPerFieldInsteadOfThrowing)
{
    const auto defs = load(doc(R"(
        {"name":"Gear","byte":0,"bits":4,"enum":{"1":"R"}},
        {"name":"Far","byte":3,"bits":16},
        {"name":"Bcd","byte":1,"type":"bcd"},
        {"name":"Text","byte":0,"bits":16,"type":"ascii"})"));
    const auto fields = decodeDid(defs[0], {0x4B, 0x1A, 0x00});
    EXPECT_TRUE(fields[0].ok);
    EXPECT_EQ(fields[0].value, "11 (?)");   // unlisted enum value
    EXPECT_FALSE(fields[1].ok);             // past the response
    EXPECT_NE(fields[1].error.find("response has 3"), std::string::npos);
    EXPECT_FALSE(fields[2].ok);             // 0x1A has a non-decimal nibble
    EXPECT_EQ(fields[3].value, "K?");       // non-printable byte shown as '?'
}

TEST(DidDefinitions, ParsesEcuAndCommentsAndDefaults)
{
    std::optional<uint8_t> ecu;
    const auto defs = load(R"({
        // comments and trailing commas are fine in hand-written files
        "format": "volvodiag-dids/1",
        "ecu": {"id": "0x40", "name": "CEM"},
        "dids": [ {"did": "EEBD", "name": "Lamps", "params": [ {"name": "A", "byte": 0}, ] }, ],
    })", &ecu);
    ASSERT_TRUE(ecu);
    EXPECT_EQ(*ecu, 0x40);
    EXPECT_EQ(defs[0].did, 0xEEBD);
    EXPECT_EQ(defs[0].params[0].bits, 8u);
    EXPECT_EQ(defs[0].params[0].bit, 0u);
}

TEST(DidDefinitions, RejectsMistakesWithTheirPath)
{
    const auto expectError = [](const std::string& text, const std::string& fragment) {
        const auto error = errorOf(text);
        EXPECT_NE(error.find(fragment), std::string::npos) << "got: " << error;
    };
    expectError("{", "invalid JSON");
    expectError(R"({"format":"other","dids":[]})", "$.format");
    expectError(R"({"format":"volvodiag-dids/1","dids":[],"extra":1})", "unknown key \"extra\"");
    expectError(doc(R"({"name":"A","byte":0,"bitz":1})"), "$.dids[0].params[0]: unknown key \"bitz\"");
    expectError(doc(R"({"name":"A"})"), "missing \"byte\"");
    expectError(doc(R"({"name":"A","byte":0,"bits":65})"), "at most 64 bits");
    expectError(doc(R"({"name":"A","byte":0,"bit":60,"bits":8})"), "bit + bits");
    expectError(doc(R"({"name":"A","byte":0,"type":"float"})"), "$.dids[0].params[0].type");
    expectError(doc(R"({"name":"A","byte":0,"type":"ascii","bit":1})"), "whole bytes");
    expectError(doc(R"({"name":"A","byte":0,"type":"hex","conversion":"x"})"), "only numeric fields");
    expectError(doc(R"({"name":"A","byte":0,"conversion":"x*","unit":"C"})"), "$.dids[0].params[0].conversion");
    expectError(doc(R"({"name":"A","byte":0,"conversion":"x","enum":{"1":"a"}})"), "not both");
    expectError(doc(R"({"name":"A","byte":0,"enum":{"one":"a"}})"), "enum key");
    expectError(doc(R"({"name":"A","byte":0},{"name":"A","byte":1})"), "duplicate parameter name");
    expectError(doc(R"({"name":"A","byte":3,"bits":16})", R"(,"length":4)"), "does not fit");
    expectError(R"({"format":"volvodiag-dids/1","dids":[{"did":"0x1","name":"a"},{"did":"1","name":"b"}]})",
                "duplicate DID");
    expectError(R"({"format":"volvodiag-dids/1","dids":[{"did":"0x10000","name":"a"}]})", "out of range");
}

TEST(DidCatalog, EcuSpecificDefinitionWinsOverGeneric)
{
    const auto dir = std::filesystem::path(::testing::TempDir()) / "did_catalog_test";
    std::filesystem::create_directories(dir);
    {
        std::ofstream(dir / "generic.json")
            << R"({"format":"volvodiag-dids/1","dids":[{"did":"0xF190","name":"Generic"}]})";
        std::ofstream(dir / "cem.json")
            << R"({"format":"volvodiag-dids/1","ecu":{"id":"0x40"},"dids":[{"did":"0xF190","name":"Cem"}]})";
        std::ofstream(dir / "notes.txt") << "ignored";
    }
    DidCatalog catalog;
    catalog.load(dir.string());
    EXPECT_EQ(catalog.size(), 2u);
    ASSERT_NE(catalog.find(0x40, 0xF190), nullptr);
    EXPECT_EQ(catalog.find(0x40, 0xF190)->name, "Cem");
    EXPECT_EQ(catalog.find(0x10, 0xF190)->name, "Generic");
    EXPECT_EQ(catalog.find(0x10, 0xF191), nullptr);

    // The same DID twice for one scope is a conflict, not a silent override.
    std::ofstream(dir / "generic2.json")
        << R"({"format":"volvodiag-dids/1","dids":[{"did":"0xF190","name":"Again"}]})";
    DidCatalog conflicting;
    EXPECT_THROW(conflicting.load(dir.string()), std::runtime_error);
    std::filesystem::remove_all(dir);
}

TEST(DidCatalog, ShippedExampleLoads)
{
    DidCatalog catalog;
    catalog.load(VOLVODIAG_EXAMPLE_DIDS);
    EXPECT_NE(catalog.find(0x10, 0xFD00), nullptr);
    EXPECT_NE(catalog.find(0x10, 0xF190), nullptr);
}
