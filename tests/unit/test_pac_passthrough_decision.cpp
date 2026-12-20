#include <gtest/gtest.h>
#include <set>
#include "cn105_protocol.h"

using cn105_protocol::pac_cache_index_for_code;
using cn105_protocol::should_pac_passthrough_be_active;

namespace {
constexpr uint32_t kEnterTimeoutMs = 60000;
constexpr uint32_t kLeaveStableMs = 5000;
}

TEST(PacDecision, ForcedAlwaysPassthrough) {
    EXPECT_TRUE(should_pac_passthrough_be_active(false, true, true, 999999, kEnterTimeoutMs, kLeaveStableMs));
    EXPECT_TRUE(should_pac_passthrough_be_active(true, true, true, 999999, kEnterTimeoutMs, kLeaveStableMs));
}

TEST(PacDecision, EntersOnlyAfterTimeout) {
    EXPECT_FALSE(should_pac_passthrough_be_active(false, false, false, 59999, kEnterTimeoutMs, kLeaveStableMs));
    EXPECT_TRUE(should_pac_passthrough_be_active(false, false, false, 60000, kEnterTimeoutMs, kLeaveStableMs));
}

TEST(PacDecision, NeverEntersWhenAutomaticEntryDisabled) {
    EXPECT_FALSE(should_pac_passthrough_be_active(false, false, false, 999999, UINT32_MAX, kLeaveStableMs));
}

TEST(PacDecision, StaysUntilHomeAssistantStable) {
    EXPECT_TRUE(should_pac_passthrough_be_active(true, false, true, 4999, kEnterTimeoutMs, kLeaveStableMs));
    EXPECT_FALSE(should_pac_passthrough_be_active(true, false, true, 5000, kEnterTimeoutMs, kLeaveStableMs));
}

// Regression for the bounce bug: HA flaps back down while in passthrough.
TEST(PacDecision, StaysWhenHomeAssistantDropsAgainDuringHoldoff) {
    EXPECT_TRUE(should_pac_passthrough_be_active(true, false, false, 0, kEnterTimeoutMs, kLeaveStableMs));
    EXPECT_TRUE(should_pac_passthrough_be_active(true, false, false, 30000, kEnterTimeoutMs, kLeaveStableMs));
}

TEST(PacDecision, ReleasingSwitchWhileHomeAssistantDownStaysInPassthrough) {
    EXPECT_TRUE(should_pac_passthrough_be_active(true, false, false, 10000, kEnterTimeoutMs, kLeaveStableMs));
}

// ════════════════════════════════════════════════════════════════
// Codes whose passthrough replies the scheduler tracks
// ════════════════════════════════════════════════════════════════

TEST(PacCacheIndex, SchedulerPolledCodesAreTheCacheableCodesWithoutFunctionReads) {
    // Explicit on purpose: this is the list snoopPassthroughReply() used to hard-code.
    const std::set<uint8_t> expected_codes = {0x02, 0x03, 0x04, 0x06, 0x09, 0x42};
    for (int byte_value = 0; byte_value <= 0xFF; byte_value++) {
        const uint8_t code = static_cast<uint8_t>(byte_value);
        EXPECT_EQ(cn105_protocol::is_scheduler_polled_code(code), expected_codes.count(code) == 1)
            << "byte 0x" << std::hex << byte_value;
    }
}

TEST(PacCacheIndex, FunctionSettingsReadsAreCacheableButNotSchedulerPolled) {
    for (uint8_t code : {0x20, 0x22}) {
        EXPECT_GE(pac_cache_index_for_code(code), 0);
        EXPECT_FALSE(cn105_protocol::is_scheduler_polled_code(code));
    }
}
