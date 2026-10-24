#include "TxEngine.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <stdexcept>

using namespace volvodiag;

TEST(TxEngine, ParsesByteAndBitOverrides)
{
    const auto byte = parseByteOverride("0x440.b5=0x90");
    EXPECT_EQ(byte.canId, 0x440u);
    EXPECT_EQ(byte.index, 5u);
    EXPECT_EQ(byte.value, 0x90);
    EXPECT_EQ(byte.mask, 0xFF);

    const auto bit = parseByteOverride("440.B2.7=1");
    EXPECT_EQ(bit.canId, 0x440u);
    EXPECT_EQ(bit.index, 2u);
    EXPECT_EQ(bit.mask, 0x80);
    EXPECT_EQ(bit.value, 0x80);

    const auto clear = parseByteOverride("440.b0.0=0");
    EXPECT_EQ(clear.mask, 0x01);
    EXPECT_EQ(clear.value, 0x00);
}

TEST(TxEngine, RejectsMalformedOverrides)
{
    for (const auto* bad : {"0x440=5", "0x440.b8=1", "0x440.b1.8=1", "0x440.b1.2=2",
                            "0x440.b1=0x100", "zz.b1=1", "0x440.b=1", "0x440.b1"}) {
        EXPECT_THROW(parseByteOverride(bad), std::runtime_error) << bad;
    }
}

TEST(TxEngine, AppliesOverridesOnlyToMatchingId)
{
    const std::vector<ByteOverride> overrides{parseByteOverride("0x440.b1=0xAA"),
                                              parseByteOverride("0x440.b2.0=1"),
                                              parseByteOverride("0x441.b0=0x55")};
    std::vector<uint8_t> data{0x00, 0x00, 0xF0};
    applyByteOverrides(0x440, data, overrides);
    EXPECT_EQ(data, (std::vector<uint8_t>{0x00, 0xAA, 0xF1}));

    std::vector<uint8_t> other{0x01};
    applyByteOverrides(0x442, other, overrides);
    EXPECT_EQ(other, (std::vector<uint8_t>{0x01}));

    // Addressing a byte the frame does not have must fail loudly, not send it unpatched.
    std::vector<uint8_t> shortFrame{0x00};
    EXPECT_THROW(applyByteOverrides(0x440, shortFrame, overrides), std::runtime_error);
}

TEST(TxEngine, ParsesPeriodicFrames)
{
    const auto compact = parsePeriodicFrame("0x7E:100:00BB9F");
    EXPECT_EQ(compact.canId, 0x7Eu);
    EXPECT_EQ(compact.periodMs, 100u);
    EXPECT_EQ(compact.data, (std::vector<uint8_t>{0x00, 0xBB, 0x9F}));

    const auto spaced = parsePeriodicFrame("440:20:01 02 03 04 05 06 07 08");
    EXPECT_EQ(spaced.data.size(), 8u);

    EXPECT_THROW(parsePeriodicFrame("0x7E:100"), std::runtime_error);
    EXPECT_THROW(parsePeriodicFrame("0x7E:0:00"), std::runtime_error);
    EXPECT_THROW(parsePeriodicFrame("0x7E:x:00"), std::runtime_error);
    EXPECT_THROW(parsePeriodicFrame("0x7E:10:010203040506070809"), std::runtime_error);
}

TEST(TxEngine, ReadsPeriodicFramesFile)
{
    const auto path = ::testing::TempDir() + "tx_engine_frames.txt";
    {
        std::ofstream out{path};
        out << "# live set\n0x7E:100:00BB9F\n\n0x440:20:0102  # trailing comment\n";
    }
    const auto frames = readPeriodicFrames(path);
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[1].canId, 0x440u);
    EXPECT_EQ(frames[1].data, (std::vector<uint8_t>{0x01, 0x02}));
    {
        std::ofstream out{path};
        out << "0x7E:100:00\nbogus\n";
    }
    try {
        readPeriodicFrames(path);
        FAIL() << "bad line accepted";
    }
    catch (const std::runtime_error& ex) {
        EXPECT_NE(std::string(ex.what()).find(":2:"), std::string::npos) << ex.what();
    }
    std::remove(path.c_str());
}

TEST(TxEngine, ReplayScheduleScalesAndLoops)
{
    using std::chrono::microseconds;
    EXPECT_EQ(replayOffset(1500, 1000, 1.0), microseconds(500000));
    EXPECT_EQ(replayOffset(1500, 1000, 2.0), microseconds(250000));
    EXPECT_EQ(replayOffset(1500, 1000, 0.5), microseconds(1000000));
    EXPECT_EQ(replayOffset(900, 1000, 1.0), microseconds(0));

    std::vector<ReplayFrame> frames{{0, 0x1, {}}, {10, 0x1, {}}, {30, 0x1, {}}};
    // Mean step of the recording: 30 ms over 2 gaps.
    EXPECT_EQ(loopGap(frames, 1.0), microseconds(15000));
    EXPECT_EQ(loopGap(frames, 3.0), microseconds(5000));
}
