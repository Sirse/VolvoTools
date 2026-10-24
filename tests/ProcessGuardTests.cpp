#include "ExitCodes.hpp"
#include "ProcessGuard.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using namespace volvodiag;

TEST(ProcessGuard, ExtractsMaxRuntimeInBothSpellings)
{
    std::vector<std::string> args{"VolvoDiag", "send", "--max-runtime-ms", "1500", "--data", "3E 00"};
    const auto value = extractMaxRuntime(args);
    ASSERT_TRUE(value);
    EXPECT_EQ(value->count(), 1500);
    EXPECT_EQ(args, (std::vector<std::string>{"VolvoDiag", "send", "--data", "3E 00"}));

    std::vector<std::string> eq{"VolvoDiag", "--max-runtime-ms=20", "monitor"};
    EXPECT_EQ(extractMaxRuntime(eq)->count(), 20);
    EXPECT_EQ(eq, (std::vector<std::string>{"VolvoDiag", "monitor"}));

    std::vector<std::string> none{"VolvoDiag", "monitor"};
    EXPECT_FALSE(extractMaxRuntime(none));
}

TEST(ProcessGuard, RejectsMalformedMaxRuntime)
{
    for (const auto* bad : {"0", "-1", "12x", ""}) {
        std::vector<std::string> args{"VolvoDiag", "--max-runtime-ms", bad};
        EXPECT_THROW(extractMaxRuntime(args), std::runtime_error) << bad;
    }
    std::vector<std::string> missing{"VolvoDiag", "--max-runtime-ms"};
    EXPECT_THROW(extractMaxRuntime(missing), std::runtime_error);
}

TEST(ProcessGuard, SecondOwnerIsRefusedWithPid)
{
    // The test runner's parent is not something to watch, and the real adapter lock may
    // be held by a VolvoDiag running on the bench: use a private lock file.
    SetEnvironmentVariableA("VOLVODIAG_NO_PARENT_WATCH", "1");
    const auto lockPath = ::testing::TempDir() + "VolvoDiag.test.lock";
    SetEnvironmentVariableA("VOLVODIAG_LOCK_PATH", lockPath.c_str());
    {
        ProcessGuard first{std::nullopt};
        try {
            ProcessGuard second{std::nullopt};
            FAIL() << "second guard acquired the lock";
        }
        catch (const DiagError& ex) {
            EXPECT_EQ(ex.code(), ExitCode::DeviceError);
            EXPECT_NE(std::string(ex.what()).find("PID " + std::to_string(GetCurrentProcessId())),
                      std::string::npos) << ex.what();
        }
    }
    // Releasing the first guard frees the lock for the next invocation.
    EXPECT_NO_THROW(ProcessGuard{std::nullopt});
    SetEnvironmentVariableA("VOLVODIAG_NO_PARENT_WATCH", nullptr);
    SetEnvironmentVariableA("VOLVODIAG_LOCK_PATH", nullptr);
}
