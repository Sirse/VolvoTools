#include "BitBaseline.hpp"
#include "OutputFormat.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <stdexcept>

using namespace volvodiag;

namespace {
BitBaseline baselineOf(uint32_t canId, std::initializer_list<std::vector<uint8_t>> frames)
{
    BitBaseline baseline;
    for (const auto& frame : frames) {
        baseline.observe(canId, frame.data(), frame.size());
    }
    return baseline;
}
} // namespace

TEST(BitBaseline, TracksWhichValuesEachBitTook)
{
    const auto baseline = baselineOf(0x440, {{0x00, 0x0F}, {0x01, 0x0F}});
    EXPECT_FALSE(baseline.isNovel(0x440, 0, 0, false));
    EXPECT_FALSE(baseline.isNovel(0x440, 0, 0, true));  // toggled during baseline
    EXPECT_TRUE(baseline.isNovel(0x440, 0, 7, true));   // only ever 0
    EXPECT_TRUE(baseline.isNovel(0x440, 1, 0, false));  // only ever 1
    EXPECT_TRUE(baseline.isNovel(0x441, 0, 0, false));  // unknown id
}

TEST(BitBaseline, ReportsEdgesIntoNovelValues)
{
    const auto baseline = baselineOf(0x440, {{0x00, 0x00}});
    BitEventDetector detector{baseline};
    bool newId = false;

    const uint8_t quiet[]{0x00, 0x00};
    EXPECT_TRUE(detector.feed(0x440, quiet, 2, newId).empty());
    EXPECT_FALSE(newId);

    const uint8_t pressed[]{0x00, 0x90};
    const auto events = detector.feed(0x440, pressed, 2, newId);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].byte, 1u);
    EXPECT_EQ(events[0].bit, 4u);
    EXPECT_EQ(events[0].from, 0);
    EXPECT_EQ(events[0].to, 1);
    EXPECT_EQ(events[1].bit, 7u);

    // Holding the novel value is not a new event; releasing back to a known value is not
    // one either; pressing again is.
    EXPECT_TRUE(detector.feed(0x440, pressed, 2, newId).empty());
    EXPECT_TRUE(detector.feed(0x440, quiet, 2, newId).empty());
    EXPECT_EQ(detector.feed(0x440, pressed, 2, newId).size(), 2u);
}

TEST(BitBaseline, FirstFrameOfKnownIdReportsNovelBitsWithUnknownFrom)
{
    const auto baseline = baselineOf(0x440, {{0x00}});
    BitEventDetector detector{baseline};
    bool newId = false;
    const uint8_t data[]{0x02};
    const auto events = detector.feed(0x440, data, 1, newId);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].from, -1);
}

TEST(BitBaseline, UnknownIdIsAnnouncedOnce)
{
    const auto baseline = baselineOf(0x440, {{0x00}});
    BitEventDetector detector{baseline};
    bool newId = false;
    const uint8_t data[]{0xFF};
    EXPECT_TRUE(detector.feed(0x7E8, data, 1, newId).empty());
    EXPECT_TRUE(newId);
    detector.feed(0x7E8, data, 1, newId);
    EXPECT_FALSE(newId);
}

TEST(BitBaseline, RoundTripsThroughFile)
{
    const auto path = ::testing::TempDir() + "bit_baseline.txt";
    baselineOf(0x1FFFFFFF, {{0x80, 0x01}}).save(path);
    const auto loaded = BitBaseline::load(path);
    EXPECT_EQ(loaded.size(), 1u);
    EXPECT_FALSE(loaded.isNovel(0x1FFFFFFF, 0, 7, true));
    EXPECT_TRUE(loaded.isNovel(0x1FFFFFFF, 0, 7, false));
    EXPECT_FALSE(loaded.isNovel(0x1FFFFFFF, 1, 0, true));

    {
        std::ofstream out{path};
        out << "0x440:00 11 22\n"; // a full-key baseline is not a bit baseline
    }
    EXPECT_THROW(BitBaseline::load(path), std::runtime_error);
    std::remove(path.c_str());
}

TEST(JsonOutput, QuotesAndEscapes)
{
    // Expected text: "a\"b\\c\n\u0001" (JSON escapes, spelled out byte by byte).
    const std::string expected = std::string("\"a") + '\\' + '"' + 'b' + '\\' + '\\' + 'c'
        + '\\' + 'n' + '\\' + "u0001\"";
    EXPECT_EQ(jsonQuote("a\"b\\c\n\x01"), expected);
    const auto line = JsonLine().str("did", "0xF18C").integer("n", -3).boolean("ok", true)
                          .null("from").num("ms", 1.5).text();
    EXPECT_EQ(line, "{\"did\":\"0xF18C\",\"n\":-3,\"ok\":true,\"from\":null,\"ms\":1.5}");
}
