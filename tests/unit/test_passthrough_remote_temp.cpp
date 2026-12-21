/// test_passthrough_remote_temp.cpp — Tests for cn105_protocol::passthrough_remote_temperature().
/// Deps: cn105_protocol.h (production code, no mocks needed)
///
/// During PAC passthrough the ESP sends Home Assistant's remote temperature while it is set.
/// When it times out, the controller's last remote temperature takes over while it is no older
/// than one keep-alive interval; otherwise the heat pump reverts to its internal sensor (0).
#include <gtest/gtest.h>
#include "cn105_protocol.h"

using cn105_protocol::passthrough_remote_temperature;

namespace {
constexpr uint32_t kKeepAliveMs = 20000;
}

TEST(PassthroughRemoteTemp, HomeAssistantValueTakesPriority) {
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(21.5f, 19.0f, 1000, 2000, kKeepAliveMs), 21.5f);
}

TEST(PassthroughRemoteTemp, HomeAssistantValueUsedEvenWithoutController) {
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(21.5f, 0.0f, 0, 999999, kKeepAliveMs), 21.5f);
}

TEST(PassthroughRemoteTemp, RecentControllerValueReplacesMissingHomeAssistant) {
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 19.0f, 1000, 6000, kKeepAliveMs), 19.0f);
}

TEST(PassthroughRemoteTemp, ControllerValueAtAgeLimitIsStillUsed) {
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 19.0f, 1000, 1000 + kKeepAliveMs, kKeepAliveMs), 19.0f);
}

TEST(PassthroughRemoteTemp, StaleControllerValueRevertsToInternalSensor) {
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 19.0f, 1000, 1001 + kKeepAliveMs, kKeepAliveMs), 0.0f);
}

TEST(PassthroughRemoteTemp, ControllerInternalSensorRequestRevertsToInternalSensor) {
    // The controller sent "use internal sensor" (decoded as 0): nothing to hand over.
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 0.0f, 1000, 2000, kKeepAliveMs), 0.0f);
}

TEST(PassthroughRemoteTemp, NoValuesRevertsToInternalSensor) {
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 0.0f, 0, 0, kKeepAliveMs), 0.0f);
}

TEST(PassthroughRemoteTemp, LongerKeepAliveAllowsOlderControllerValue) {
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 19.0f, 1000, 1000 + 60000, 60000), 19.0f);
}

TEST(PassthroughRemoteTemp, AgeSurvivesMillisRollover) {
    // Stored 5 s before the 32-bit wrap, read 5 s after it: 10 s old.
    const uint32_t stored_ms = UINT32_MAX - 4999;
    const uint32_t now_ms = 5000;
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 19.0f, stored_ms, now_ms, kKeepAliveMs), 19.0f);
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 19.0f, stored_ms, now_ms + 15000, kKeepAliveMs), 0.0f);
}

// ════════════════════════════════════════════════════════════════
// Old controller value is dropped before its 32-bit age can wrap
// ════════════════════════════════════════════════════════════════

TEST(IsOlderThan, BoundaryIsExclusive) {
    EXPECT_FALSE(cn105_protocol::is_older_than(1000, 1000 + kKeepAliveMs, kKeepAliveMs));
    EXPECT_TRUE(cn105_protocol::is_older_than(1000, 1001 + kKeepAliveMs, kKeepAliveMs));
}

TEST(IsOlderThan, SurvivesMillisRollover) {
    // Stored 5 s before the wrap (UINT32_MAX - 4999 is 5000 ms before 2^32).
    const uint32_t stored_ms = UINT32_MAX - 4999;
    EXPECT_FALSE(cn105_protocol::is_older_than(stored_ms, 15000, kKeepAliveMs));   // exactly 20 s old
    EXPECT_TRUE(cn105_protocol::is_older_than(stored_ms, 15001, kKeepAliveMs));    // 20 s + 1 ms old
}

TEST(PassthroughRemoteTemp, ClearedControllerValueStaysGoneAfterTheAgeWraps) {
    // Stored at t = 1000 and never refreshed. A sweep just past the 25 s limit clears it (value = 0).
    constexpr uint32_t kLimitMs = kKeepAliveMs + 5000;
    float controller_temperature = 19.0f;
    const uint32_t stored_ms = 1000;
    if (cn105_protocol::is_older_than(stored_ms, stored_ms + kLimitMs + 1, kLimitMs)) {
        controller_temperature = 0;
    }
    ASSERT_FLOAT_EQ(controller_temperature, 0.0f);
    // 2^32 ms later the unsigned age is 0 again. Without the clearing the value would look fresh.
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, 19.0f, stored_ms, stored_ms, kKeepAliveMs), 19.0f);
    EXPECT_FLOAT_EQ(passthrough_remote_temperature(0.0f, controller_temperature, stored_ms, stored_ms, kKeepAliveMs), 0.0f);
}
