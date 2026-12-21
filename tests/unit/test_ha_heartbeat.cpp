/// test_ha_heartbeat.cpp — Tests for cn105_protocol::is_ha_heartbeat_fresh().
/// Deps: cn105_protocol.h (production code, no mocks needed)
///
/// The predicate is a pure elapsed-time check using unsigned subtraction, so it
/// stays correct across millis() rollover. The firmware initialises
/// last_ha_heartbeat_ms_ to UINT32_MAX, which makes the heartbeat look fresh for
/// roughly the first `timeout` milliseconds after boot (boot grace window).
#include <gtest/gtest.h>
#include "cn105_protocol.h"

using cn105_protocol::is_ha_heartbeat_fresh;

// ════════════════════════════════════════════════════════════════
// Basic freshness
// ════════════════════════════════════════════════════════════════

TEST(HaHeartbeat, WithinTimeoutIsFresh) {
    EXPECT_TRUE(is_ha_heartbeat_fresh(10000, 100000, 120000));
}

TEST(HaHeartbeat, JustUnderTimeoutIsFresh) {
    // elapsed = 119999 ms
    EXPECT_TRUE(is_ha_heartbeat_fresh(10000, 129999, 120000));
}

TEST(HaHeartbeat, ExactlyAtTimeoutIsStale) {
    // elapsed = 120000 ms, comparison is strict
    EXPECT_FALSE(is_ha_heartbeat_fresh(10000, 130000, 120000));
}

TEST(HaHeartbeat, PastTimeoutIsStale) {
    EXPECT_FALSE(is_ha_heartbeat_fresh(10000, 140000, 120000));
}

TEST(HaHeartbeat, HeartbeatThisInstantIsFresh) {
    EXPECT_TRUE(is_ha_heartbeat_fresh(5000, 5000, 120000));
}

TEST(HaHeartbeat, ZeroTimeoutIsNeverFresh) {
    EXPECT_FALSE(is_ha_heartbeat_fresh(5000, 5000, 0));
    EXPECT_FALSE(is_ha_heartbeat_fresh(5000, 6000, 0));
}

// ════════════════════════════════════════════════════════════════
// millis() rollover
// ════════════════════════════════════════════════════════════════

TEST(HaHeartbeat, SurvivesMillisRollover) {
    const uint32_t last_heartbeat_ms = UINT32_MAX - 10;
    // 31 ms elapsed across the wrap
    const uint32_t now_ms = 20;
    EXPECT_TRUE(is_ha_heartbeat_fresh(last_heartbeat_ms, now_ms, 100));
    EXPECT_TRUE(is_ha_heartbeat_fresh(last_heartbeat_ms, now_ms, 32));
    EXPECT_FALSE(is_ha_heartbeat_fresh(last_heartbeat_ms, now_ms, 31));
}

TEST(HaHeartbeat, StaleAcrossRolloverWhenTimeoutExceeded) {
    const uint32_t last_heartbeat_ms = UINT32_MAX - 1000;
    // ~200 s elapsed across the wrap
    const uint32_t now_ms = 200000;
    EXPECT_FALSE(is_ha_heartbeat_fresh(last_heartbeat_ms, now_ms, 120000));
}

// ════════════════════════════════════════════════════════════════
// Boot grace window: last_ha_heartbeat_ms_ starts at UINT32_MAX
// ════════════════════════════════════════════════════════════════

TEST(HaHeartbeat, BootSentinelIsFreshAtBoot) {
    EXPECT_TRUE(is_ha_heartbeat_fresh(UINT32_MAX, 0, 120000));
}

TEST(HaHeartbeat, BootSentinelStaysFreshUntilTimeout) {
    // elapsed = now + 1 because of the wrap from UINT32_MAX
    // elapsed 119999
    EXPECT_TRUE(is_ha_heartbeat_fresh(UINT32_MAX, 119998, 120000));
    // elapsed 120000
    EXPECT_FALSE(is_ha_heartbeat_fresh(UINT32_MAX, 119999, 120000));
}

TEST(HaHeartbeat, BootSentinelIsStaleAfterGraceWindow) {
    EXPECT_FALSE(is_ha_heartbeat_fresh(UINT32_MAX, 200000, 120000));
}

// ════════════════════════════════════════════════════════════════
// "Not required" configuration: timeout is UINT32_MAX
// ════════════════════════════════════════════════════════════════

TEST(HaHeartbeat, NotRequiredTimeoutIsFreshForLongElapsedTimes) {
    EXPECT_TRUE(is_ha_heartbeat_fresh(0, 1000000, UINT32_MAX));
    EXPECT_TRUE(is_ha_heartbeat_fresh(0, UINT32_MAX - 1, UINT32_MAX));
}

TEST(HaHeartbeat, NotRequiredTimeoutIsFreshWithBootSentinel) {
    EXPECT_TRUE(is_ha_heartbeat_fresh(UINT32_MAX, 0, UINT32_MAX));
    EXPECT_TRUE(is_ha_heartbeat_fresh(UINT32_MAX, 3600000, UINT32_MAX));
}

// ════════════════════════════════════════════════════════════════
// Staleness is latched: it must not revert when the 32-bit age wraps
// ════════════════════════════════════════════════════════════════

namespace {
// One loop pass as sweepStalePacTimestamps() runs it.
bool sweep_heartbeat(bool stale, uint32_t last_ms, uint32_t now_ms, uint32_t timeout_ms) {
    return cn105_protocol::latch_stale(stale, is_ha_heartbeat_fresh(last_ms, now_ms, timeout_ms));
}
}

TEST(HaHeartbeatLatch, FreshHeartbeatIsNotLatched) {
    EXPECT_FALSE(sweep_heartbeat(false, 10000, 20000, 120000));
}

TEST(HaHeartbeatLatch, LatchesOnceTheTimeoutPasses) {
    EXPECT_TRUE(sweep_heartbeat(false, 10000, 130000, 120000));
}

TEST(HaHeartbeatLatch, StaysLatchedAfterTheAgeWrapsBackToSmall) {
    const uint32_t last_ms = 10000;
    const uint32_t timeout_ms = 120000;
    // seen stale just after the timeout...
    bool stale = sweep_heartbeat(false, last_ms, last_ms + timeout_ms, timeout_ms);
    ASSERT_TRUE(stale);
    // ...and still stale 2^32 ms later, when the unsigned age is 0 again and looks fresh
    const uint32_t wrapped_now_ms = last_ms;   // now - last == 0 modulo 2^32
    ASSERT_TRUE(is_ha_heartbeat_fresh(last_ms, wrapped_now_ms, timeout_ms));
    stale = sweep_heartbeat(stale, last_ms, wrapped_now_ms, timeout_ms);
    EXPECT_TRUE(stale);
}

TEST(HaHeartbeatLatch, WithoutTheLatchTheWrapWouldRevive) {
    // documents the bug the latch prevents
    const uint32_t last_ms = 10000;
    EXPECT_FALSE(is_ha_heartbeat_fresh(last_ms, last_ms + 120000, 120000));
    EXPECT_TRUE(is_ha_heartbeat_fresh(last_ms, last_ms, 120000));   // the same age, 2^32 ms later
}

TEST(HaHeartbeatLatch, BootSentinelIsLatchedBeforeTheWrap) {
    // last_ha_heartbeat_ms_ starts at UINT32_MAX; no heartbeat ever arrives
    bool stale = false;
    stale = sweep_heartbeat(stale, UINT32_MAX, 119999, 120000);   // boot grace over
    ASSERT_TRUE(stale);
    // now - UINT32_MAX wraps to 0 again when millis() reaches UINT32_MAX
    stale = sweep_heartbeat(stale, UINT32_MAX, UINT32_MAX, 120000);
    EXPECT_TRUE(stale);
}

TEST(HaHeartbeatLatch, NotRequiredTimeoutNeverLatches) {
    EXPECT_FALSE(sweep_heartbeat(false, UINT32_MAX, 5000000, UINT32_MAX));
}

TEST(HaHeartbeatLatch, ANewHeartbeatClearsTheLatch) {
    // ha_heartbeat() sets the flag back to false and stores the new time; the next pass is fresh
    bool stale = true;
    stale = false;   // what ha_heartbeat() does
    stale = sweep_heartbeat(stale, 500000, 510000, 120000);
    EXPECT_FALSE(stale);
}
