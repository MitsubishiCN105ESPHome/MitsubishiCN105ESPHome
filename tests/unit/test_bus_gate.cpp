/// test_bus_gate.cpp — Tests for esphome::cn105::BusGate (production code, no mocks needed).
///
/// BusGate enforces "one request waiting for a reply at a time". Replies are matched to
/// requests by order only, so the tests check that a reply is never consumed by the wrong
/// request, and that a request past the reply timeout is treated as lost.
#include <gtest/gtest.h>
#include <cstdint>
#include "bus_gate.h"
#include "cn105_protocol.h"

using esphome::cn105::BusExpectedResponse;
using esphome::cn105::BusGate;
using esphome::cn105::BusRequestKind;
using esphome::cn105::BusResponse;

namespace {
constexpr uint32_t kTimeoutMs = BusGate::kReplyTimeoutMs;
constexpr uint32_t kForwardTimeoutMs = BusGate::kForwardedRequestTimeoutMs;
constexpr uint32_t kControllerRetryMs = 637;
constexpr uint32_t kStartMs = 10000;
}

// ════════════════════════════════════════════════════════════════
// Basic claim and release
// ════════════════════════════════════════════════════════════════

TEST(BusGate, StartsIdle) {
    BusGate gate;
    EXPECT_TRUE(gate.is_idle(kStartMs));
    EXPECT_EQ(gate.outstanding_kind(), BusRequestKind::NONE);
}

TEST(BusGate, BeginClaimsTheBus) {
    BusGate gate;
    EXPECT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.is_idle(kStartMs));
    EXPECT_EQ(gate.outstanding_kind(), BusRequestKind::SET_SETTINGS);
}

TEST(BusGate, SecondBeginIsRefusedWhileOutstanding) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs + 1));
    EXPECT_EQ(gate.outstanding_kind(), BusRequestKind::SET_SETTINGS);
}

TEST(BusGate, CompleteFreesTheBus) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    const auto completed = gate.complete(BusResponse::ACK, kStartMs + 100);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::SET_SETTINGS);
    EXPECT_TRUE(gate.is_idle(kStartMs + 100));
    EXPECT_TRUE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs + 100));
}

TEST(BusGate, ReleaseFreesTheBus) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs));
    gate.release();
    EXPECT_TRUE(gate.is_idle(kStartMs));
    EXPECT_EQ(gate.outstanding_kind(), BusRequestKind::NONE);
}

// ════════════════════════════════════════════════════════════════
// Reply matching
// ════════════════════════════════════════════════════════════════

TEST(BusGate, ReplyWithNothingOutstandingIsStray) {
    BusGate gate;
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs).has_value());
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs).has_value());
}

TEST(BusGate, AckDoesNotCompleteADataRequest) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs));
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + 10).has_value());
    EXPECT_FALSE(gate.is_idle(kStartMs + 10));
    EXPECT_TRUE(gate.complete(BusResponse::DATA, kStartMs + 20).has_value());
}

TEST(BusGate, DataDoesNotCompleteAnAckRequest) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 10).has_value());
    EXPECT_FALSE(gate.is_idle(kStartMs + 10));
    EXPECT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 20).has_value());
}

TEST(BusGate, EitherAcceptsAckOrData) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs));
    EXPECT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 10).has_value());
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs + 20));
    EXPECT_TRUE(gate.complete(BusResponse::DATA, kStartMs + 30).has_value());
}

TEST(BusGate, DuplicateReplyIsStray) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    ASSERT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 10).has_value());
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + 20).has_value());
}

TEST(BusGateCode, ReplyForAnotherCodeIsStrayAndKeepsTheClaim) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA,
                           kStartMs, kTimeoutMs, 0x06));           // B = status
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 10, 0x09).has_value()); // late A
    EXPECT_FALSE(gate.is_idle(kStartMs + 10));                      // still waiting for B
    EXPECT_TRUE(gate.complete(BusResponse::DATA, kStartMs + 20, 0x06).has_value());
}

TEST(BusGateCode, AckRequestsIgnoreTheCode) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 10).has_value());
}

// ════════════════════════════════════════════════════════════════
// Timeout: a request past the timeout is assumed lost
// ════════════════════════════════════════════════════════════════

TEST(BusGate, StillOutstandingJustBeforeTimeout) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.is_idle(kStartMs + kTimeoutMs - 1));
    EXPECT_FALSE(gate.expire(kStartMs + kTimeoutMs - 1).has_value());
}

TEST(BusGate, IdleExactlyAtTimeout) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_TRUE(gate.is_idle(kStartMs + kTimeoutMs));
}

TEST(BusGate, ExpireReportsTheKindOnceAndClears) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART2, BusExpectedResponse::ACK, kStartMs));
    const auto expired = gate.expire(kStartMs + kTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::SET_FUNCTIONS_PART2);
    EXPECT_FALSE(gate.expire(kStartMs + kTimeoutMs + 1).has_value());
    EXPECT_EQ(gate.outstanding_kind(), BusRequestKind::NONE);
}

TEST(BusGate, ExpireWithNothingOutstandingReportsNothing) {
    BusGate gate;
    EXPECT_FALSE(gate.expire(kStartMs).has_value());
}

TEST(BusGate, ReplyAfterTimeoutIsIgnored) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + kTimeoutMs).has_value());
}

TEST(BusGate, ReplyAfterTimeoutAndExpireIsIgnored) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    ASSERT_TRUE(gate.expire(kStartMs + kTimeoutMs).has_value());
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + kTimeoutMs + 5).has_value());
}

TEST(BusGate, BeginReplacesARequestThatTimedOut) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_TRUE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs + kTimeoutMs));
    EXPECT_EQ(gate.outstanding_kind(), BusRequestKind::INFO_REQUEST);
}

TEST(BusGate, TimeoutSurvivesMillisRollover) {
    const uint32_t startBeforeWrapMs = UINT32_MAX - 500;
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, startBeforeWrapMs));
    const uint32_t justBeforeTimeoutMs = startBeforeWrapMs + kTimeoutMs - 1;
    const uint32_t atTimeoutMs = startBeforeWrapMs + kTimeoutMs;
    EXPECT_FALSE(gate.is_idle(justBeforeTimeoutMs));
    EXPECT_TRUE(gate.is_idle(atTimeoutMs));
    EXPECT_TRUE(gate.complete(BusResponse::ACK, justBeforeTimeoutMs).has_value());
}

// ════════════════════════════════════════════════════════════════
// The holes the gate closes
// ════════════════════════════════════════════════════════════════

TEST(BusGateScenario, FunctionsWriteCannotStartWhileSettingsAckPending) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));

    EXPECT_FALSE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART1, BusExpectedResponse::ACK, kStartMs + 50));

    const auto completed = gate.complete(BusResponse::ACK, kStartMs + 150);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::SET_SETTINGS);

    EXPECT_TRUE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART1, BusExpectedResponse::ACK, kStartMs + 160));
}

TEST(BusGateScenario, RemoteTemperatureAckIsNotTakenForAFunctionsAck) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART1, BusExpectedResponse::ACK, kStartMs + 10));

    const auto remoteAck = gate.complete(BusResponse::ACK, kStartMs + 120);
    ASSERT_TRUE(remoteAck.has_value());
    EXPECT_EQ(*remoteAck, BusRequestKind::SET_REMOTE_TEMPERATURE);

    ASSERT_TRUE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART1, BusExpectedResponse::ACK, kStartMs + 130));
    const auto part1Ack = gate.complete(BusResponse::ACK, kStartMs + 230);
    ASSERT_TRUE(part1Ack.has_value());
    EXPECT_EQ(*part1Ack, BusRequestKind::SET_FUNCTIONS_PART1);
}

TEST(BusGateScenario, FunctionsPartsAreSentOneAtATime) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART1, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART2, BusExpectedResponse::ACK, kStartMs + 10));

    ASSERT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 100).has_value());
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART2, BusExpectedResponse::ACK, kStartMs + 110));

    const auto part2Ack = gate.complete(BusResponse::ACK, kStartMs + 200);
    ASSERT_TRUE(part2Ack.has_value());
    EXPECT_EQ(*part2Ack, BusRequestKind::SET_FUNCTIONS_PART2);
}

TEST(BusGateScenario, LostFunctionsAckTimesOutAndFreesTheBus) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_FUNCTIONS_PART1, BusExpectedResponse::ACK, kStartMs));

    const auto expired = gate.expire(kStartMs + kTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::SET_FUNCTIONS_PART1);
    EXPECT_TRUE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs + kTimeoutMs));
}

TEST(BusGateScenario, PollCannotStartWhileASetIsPending) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs + 500));
}

TEST(BusGateScenario, ControllerRequestsAreNotPipelinedInPassthrough) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs));
    EXPECT_FALSE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs + 20));
}

TEST(BusGateScenario, EspRemoteTemperatureWaitsForAForwardedRequest) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs));
    EXPECT_FALSE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs + 20));
}

TEST(BusGateScenario, ForwardedRequestWaitsForTheEspRemoteTemperatureAck) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs + 20));

    const auto completed = gate.complete(BusResponse::ACK, kStartMs + 100);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::SET_REMOTE_TEMPERATURE);
    EXPECT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs + 110));
}

TEST(BusGateScenario, PassthroughExitWaitsUntilIdle) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.is_idle(kStartMs + 50));
    ASSERT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 100).has_value());
    EXPECT_TRUE(gate.is_idle(kStartMs + 100));
}

TEST(BusGateScenario, DisconnectDropsTheOutstandingRequest) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs));
    gate.release();
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 10).has_value());
    EXPECT_TRUE(gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA, kStartMs + 20));
}

// ════════════════════════════════════════════════════════════════
// Per-request timeout
// ════════════════════════════════════════════════════════════════

TEST(BusGateTimeout, DefaultTimeoutIsUnchanged) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(gate.is_idle(kStartMs + kForwardTimeoutMs));
    EXPECT_FALSE(gate.is_idle(kStartMs + kTimeoutMs - 1));
    EXPECT_TRUE(gate.is_idle(kStartMs + kTimeoutMs));
}

TEST(BusGateTimeout, ForwardTimeoutIsShorterThanTheDefaultAndTheControllerRetry) {
    EXPECT_TRUE(kForwardTimeoutMs < kTimeoutMs);
    EXPECT_TRUE(kForwardTimeoutMs < kControllerRetryMs);
}

TEST(BusGateTimeout, ShorterTimeoutExpiresEarly) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs, kForwardTimeoutMs));
    EXPECT_FALSE(gate.is_idle(kStartMs + kForwardTimeoutMs - 1));
    EXPECT_FALSE(gate.expire(kStartMs + kForwardTimeoutMs - 1).has_value());
    EXPECT_TRUE(gate.is_idle(kStartMs + kForwardTimeoutMs));
    const auto expired = gate.expire(kStartMs + kForwardTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::PASSTHROUGH_FORWARD);
}

TEST(BusGateTimeout, LostForwardedReplyDoesNotBlockTheControllerRetry) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs, kForwardTimeoutMs));

    const uint32_t retryMs = kStartMs + kControllerRetryMs;
    EXPECT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, retryMs, kForwardTimeoutMs));
}

TEST(BusGateTimeout, ForwardedReplyAtMeasuredLatencyIsAccepted) {
    constexpr uint32_t kMaxMeasuredReplyMs = 224;
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs, kForwardTimeoutMs));
    EXPECT_TRUE(gate.complete(BusResponse::DATA, kStartMs + kMaxMeasuredReplyMs).has_value());
}

TEST(BusGateTimeout, TimeoutOfOneRequestDoesNotLeakIntoTheNext) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, kStartMs, kForwardTimeoutMs));
    ASSERT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 100).has_value());

    ASSERT_TRUE(gate.begin(BusRequestKind::SET_SETTINGS, BusExpectedResponse::ACK, kStartMs + 200));
    EXPECT_FALSE(gate.is_idle(kStartMs + 200 + kForwardTimeoutMs));
    EXPECT_TRUE(gate.is_idle(kStartMs + 200 + kTimeoutMs));
}

TEST(BusGateTimeout, ShortTimeoutSurvivesMillisRollover) {
    const uint32_t startBeforeWrapMs = UINT32_MAX - 100;
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::EITHER, startBeforeWrapMs, kForwardTimeoutMs));
    EXPECT_FALSE(gate.is_idle(startBeforeWrapMs + kForwardTimeoutMs - 1));
    EXPECT_TRUE(gate.is_idle(startBeforeWrapMs + kForwardTimeoutMs));
}

// ════════════════════════════════════════════════════════════════
// Passthrough forwards declare what they expect (type and code)
// ════════════════════════════════════════════════════════════════

TEST(BusGateForward, InfoRequestIgnoresADataReplyForAnotherCode) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x03));
    // A stray 0x02 reply must not consume the request for 0x03
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 50, 0x02).has_value());
    EXPECT_FALSE(gate.is_idle(kStartMs + 50));
}

TEST(BusGateForward, InfoRequestIsCompletedByTheMatchingCodeAfterAStrayReply) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x03));
    ASSERT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 50, 0x02).has_value());
    const auto completed = gate.complete(BusResponse::DATA, kStartMs + 220, 0x03);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::PASSTHROUGH_FORWARD);
    EXPECT_TRUE(gate.is_idle(kStartMs + 220));
}

TEST(BusGateForward, InfoRequestIgnoresAnAck) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x06));
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + 50).has_value());
    EXPECT_FALSE(gate.is_idle(kStartMs + 50));
}

TEST(BusGateForward, SetIgnoresADataReply) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::ACK, kStartMs,
                           kForwardTimeoutMs));
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 50, 0x02).has_value());
    EXPECT_FALSE(gate.is_idle(kStartMs + 50));
}

TEST(BusGateForward, SetIsCompletedByAnAck) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::ACK, kStartMs,
                           kForwardTimeoutMs));
    const auto completed = gate.complete(BusResponse::ACK, kStartMs + 220);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::PASSTHROUGH_FORWARD);
}

TEST(BusGateForward, UnmatchedReplyLeavesTheRequestToTimeOut) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x03));
    ASSERT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 50, 0x02).has_value());
    // still counted as lost when no matching reply comes
    const auto expired = gate.expire(kStartMs + kForwardTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::PASSTHROUGH_FORWARD);
}

// ════════════════════════════════════════════════════════════════
// Leaving passthrough while a forwarded request is pending
//
// updatePacPassthroughState() leaves passthrough only when the decision says so AND the bus
// gate is idle, so the heat pump's reply to a forwarded request still reaches the controller
// and is not mistaken for one of the ESP's own. The helper mirrors that condition.
// ════════════════════════════════════════════════════════════════

namespace {
constexpr uint32_t kEnterTimeoutMs = 60000;
constexpr uint32_t kLeaveStableMs = 5000;
constexpr uint32_t kHaStableForMs = kLeaveStableMs + 1000;   // Home Assistant back and stable

// Passthrough is active, Home Assistant is back and has been stable: the decision says leave.
bool decision_wants_passthrough() {
    return cn105_protocol::should_pac_passthrough_be_active(
        true, false, true, kHaStableForMs, kEnterTimeoutMs, kLeaveStableMs);
}

bool may_leave_passthrough(const BusGate& gate, uint32_t now_ms) {
    return !decision_wants_passthrough() && gate.is_idle(now_ms);
}
}

TEST(PassthroughExit, DecisionWantsOutButBusIdleLetsItLeaveAtOnce) {
    BusGate gate;
    ASSERT_FALSE(decision_wants_passthrough());
    EXPECT_TRUE(may_leave_passthrough(gate, kStartMs));
}

TEST(PassthroughExit, WaitsWhileAForwardedInfoRequestIsPending) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x03));
    EXPECT_FALSE(may_leave_passthrough(gate, kStartMs + 10));
    EXPECT_FALSE(may_leave_passthrough(gate, kStartMs + 200));
}

TEST(PassthroughExit, LeavesOnceTheForwardedReplyIsRelayed) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x03));
    ASSERT_FALSE(may_leave_passthrough(gate, kStartMs + 100));

    // The reply is matched to the controller's request, not to anything of the ESP's own.
    const auto completed = gate.complete(BusResponse::DATA, kStartMs + 220, 0x03);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::PASSTHROUGH_FORWARD);
    EXPECT_TRUE(may_leave_passthrough(gate, kStartMs + 220));
}

TEST(PassthroughExit, WaitsWhileAForwardedSetIsPendingThenLeavesOnItsAck) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::ACK, kStartMs,
                           kForwardTimeoutMs));
    EXPECT_FALSE(may_leave_passthrough(gate, kStartMs + 100));
    const auto completed = gate.complete(BusResponse::ACK, kStartMs + 220);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::PASSTHROUGH_FORWARD);
    EXPECT_TRUE(may_leave_passthrough(gate, kStartMs + 220));
}

TEST(PassthroughExit, UnansweredForwardBlocksExitOnlyUntilItsTimeout) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x06));
    EXPECT_FALSE(may_leave_passthrough(gate, kStartMs + kForwardTimeoutMs - 1));
    EXPECT_TRUE(may_leave_passthrough(gate, kStartMs + kForwardTimeoutMs));

    // checkBusTimeout() still collects it, so it counts as an unanswered forward
    const auto expired = gate.expire(kStartMs + kForwardTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::PASSTHROUGH_FORWARD);
}

TEST(PassthroughExit, StrayReplyDoesNotUnblockTheExit) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x03));
    // a reply for another code is stray: the forward is still outstanding, so no exit yet
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 50, 0x02).has_value());
    EXPECT_FALSE(may_leave_passthrough(gate, kStartMs + 50));
    // an ack is stray for an info request as well
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + 60).has_value());
    EXPECT_FALSE(may_leave_passthrough(gate, kStartMs + 60));
}

TEST(PassthroughExit, ReplyArrivingAfterTheExitIsStrayAndNeverRelayed) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs,
                           kForwardTimeoutMs, 0x03));
    // no reply: the forward times out and passthrough is left
    ASSERT_TRUE(may_leave_passthrough(gate, kStartMs + kForwardTimeoutMs));
    ASSERT_TRUE(gate.expire(kStartMs + kForwardTimeoutMs).has_value());
    // the late reply must not be handled: complete() finds nothing outstanding
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + kForwardTimeoutMs + 20, 0x03).has_value());
}

TEST(PassthroughExit, WaitsForTheEspsOwnRemoteTemperatureAckAsWell) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs));
    EXPECT_FALSE(may_leave_passthrough(gate, kStartMs + 100));
    const auto completed = gate.complete(BusResponse::ACK, kStartMs + 220);
    ASSERT_TRUE(completed.has_value());
    // matched to the ESP's own packet, so the relay swallows it instead of passing it on
    EXPECT_EQ(*completed, BusRequestKind::SET_REMOTE_TEMPERATURE);
    EXPECT_TRUE(may_leave_passthrough(gate, kStartMs + 220));
}

TEST(PassthroughExit, ForcedPassthroughNeverLeavesEvenWhenIdle) {
    BusGate gate;
    const bool want = cn105_protocol::should_pac_passthrough_be_active(
        true, true, true, kHaStableForMs, kEnterTimeoutMs, kLeaveStableMs);
    EXPECT_TRUE(want);
    EXPECT_FALSE(!want && gate.is_idle(kStartMs));
}

TEST(PassthroughExit, HomeAssistantFlappingDownKeepsPassthroughDespiteAnIdleBus) {
    BusGate gate;
    // HA came back 2 s ago (inside the 5 s hold-off): the decision still wants passthrough
    const bool want = cn105_protocol::should_pac_passthrough_be_active(
        true, false, true, 2000, kEnterTimeoutMs, kLeaveStableMs);
    EXPECT_TRUE(want);
    EXPECT_FALSE(!want && gate.is_idle(kStartMs));
}

TEST(PassthroughExit, ExitStillWorksAcrossMillisRollover) {
    const uint32_t startBeforeWrapMs = UINT32_MAX - 100;
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, startBeforeWrapMs,
                           kForwardTimeoutMs, 0x03));
    EXPECT_FALSE(may_leave_passthrough(gate, startBeforeWrapMs + kForwardTimeoutMs - 1));
    EXPECT_TRUE(may_leave_passthrough(gate, startBeforeWrapMs + kForwardTimeoutMs));
}

// ════════════════════════════════════════════════════════════════
// The ESP's own requests give up as quickly as a forward while in passthrough
// ════════════════════════════════════════════════════════════════

TEST(BusGateOwnRequestTimeout, NormalModeKeepsTheLongTimeout) {
    EXPECT_EQ(BusGate::own_request_timeout_ms(false), BusGate::kReplyTimeoutMs);
}

TEST(BusGateOwnRequestTimeout, PassthroughUsesTheForwardTimeout) {
    EXPECT_EQ(BusGate::own_request_timeout_ms(true), BusGate::kForwardedRequestTimeoutMs);
}

TEST(BusGateOwnRequestTimeout, PassthroughRemoteTemperatureFreesTheBusBeforeAControllerRetry) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs,
                           BusGate::own_request_timeout_ms(true)));
    // a controller request arriving while it is outstanding is refused (not pipelined)...
    EXPECT_FALSE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs + 300,
                            kForwardTimeoutMs, 0x02));
    // ...but its retry about 650 ms after the first attempt finds the bus free
    EXPECT_TRUE(gate.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, kStartMs + 650,
                           kForwardTimeoutMs, 0x02));
}

TEST(BusGateOwnRequestTimeout, NormalModeRemoteTemperatureStillBlocksUntilTheLongTimeout) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs,
                           BusGate::own_request_timeout_ms(false)));
    EXPECT_FALSE(gate.is_idle(kStartMs + 650));
    EXPECT_TRUE(gate.is_idle(kStartMs + BusGate::kReplyTimeoutMs));
}

TEST(BusGateOwnRequestTimeout, LateAckAfterTheShortTimeoutIsStrayNotSwallowedOrRelayed) {
    BusGate gate;
    ASSERT_TRUE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, kStartMs,
                           BusGate::own_request_timeout_ms(true)));
    ASSERT_TRUE(gate.expire(kStartMs + kForwardTimeoutMs).has_value());
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + kForwardTimeoutMs + 100).has_value());
}
