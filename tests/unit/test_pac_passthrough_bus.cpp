/// test_pac_passthrough_bus.cpp — The bus-gate flows passthrough relies on: forwarding a controller request,
/// relaying (or swallowing, or dropping) the heat pump's reply, and the ESP's own remote temperature packet
/// sharing the bus with the controller.
/// Deps: bus_gate.h (production code)
///
/// The decision CN105Climate::relayHpFrameToPac() takes for each heat pump frame is mirrored by relay_decision()
/// below: it is one call to BusGate::complete() and a switch on the kind it returns.
/// The gate's own rules (timeouts, pipelining, exit) are covered in test_bus_gate.cpp; these tests check what
/// the relay does with each outcome.
#include <gtest/gtest.h>
#include "bus_gate.h"

using esphome::cn105::BusExpectedResponse;
using esphome::cn105::BusGate;
using esphome::cn105::BusRequestKind;
using esphome::cn105::BusResponse;

namespace {

enum class Relay { TO_CONTROLLER, SWALLOWED, DROPPED };

// Mirror of the decision in CN105Climate::relayHpFrameToPac()
Relay relay_decision(BusGate& bus, BusResponse response, uint32_t now_ms, uint16_t code = BusGate::kAnyCode) {
    const auto kind = bus.complete(response, now_ms, code);
    if (!kind.has_value()) return Relay::DROPPED;
    if (*kind == BusRequestKind::SET_REMOTE_TEMPERATURE) return Relay::SWALLOWED;
    return Relay::TO_CONTROLLER;
}

// Mirror of forwardPacFrameToHp() for an info request / a SET
bool forward_info(BusGate& bus, uint8_t code, uint32_t now_ms) {
    return bus.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::DATA, now_ms,
                     BusGate::kForwardedRequestTimeoutMs, code);
}
bool forward_set(BusGate& bus, uint32_t now_ms) {
    return bus.begin(BusRequestKind::PASSTHROUGH_FORWARD, BusExpectedResponse::ACK, now_ms,
                     BusGate::kForwardedRequestTimeoutMs);
}
// Mirror of sendRemoteTemperaturePacket() in passthrough
bool send_own_remote_temperature(BusGate& bus, uint32_t now_ms) {
    return bus.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, BusExpectedResponse::ACK, now_ms,
                     BusGate::own_request_timeout_ms(true));
}

constexpr uint32_t kControllerRetryMs = 650;   // about; see docs/pac-passthrough.md

}  // namespace

// ════════════════════════════════════════════════════════════════
// Forwarded requests and their replies
// ════════════════════════════════════════════════════════════════

TEST(PassthroughBus, InfoReplyWithTheRequestedCodeIsRelayed) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1220, 0x03), Relay::TO_CONTROLLER);
    EXPECT_TRUE(bus.is_idle(1220));
}

TEST(PassthroughBus, InfoReplyWithAnotherCodeIsDroppedAndTheRequestStaysOutstanding) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1220, 0x02), Relay::DROPPED);
    EXPECT_FALSE(bus.is_idle(1220));
    // the right reply can still arrive in time
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1300, 0x03), Relay::TO_CONTROLLER);
}

TEST(PassthroughBus, AckIsNotAnAnswerToAnInfoRequest) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    EXPECT_EQ(relay_decision(bus, BusResponse::ACK, 1100), Relay::DROPPED);
}

TEST(PassthroughBus, SetIsAnsweredByAnAckOnly) {
    BusGate bus;
    ASSERT_TRUE(forward_set(bus, 1000));
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1100, 0x02), Relay::DROPPED);
    EXPECT_EQ(relay_decision(bus, BusResponse::ACK, 1200), Relay::TO_CONTROLLER);
}

TEST(PassthroughBus, UnsolicitedFrameIsDropped) {
    BusGate bus;
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1000, 0x02), Relay::DROPPED);
    EXPECT_EQ(relay_decision(bus, BusResponse::ACK, 1000), Relay::DROPPED);
}

TEST(PassthroughBus, DuplicateReplyIsRelayedOnlyOnce) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1200, 0x03), Relay::TO_CONTROLLER);
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1210, 0x03), Relay::DROPPED);
}

// ════════════════════════════════════════════════════════════════
// Timeout
// ════════════════════════════════════════════════════════════════

TEST(PassthroughBus, ReplyAtTheTimeoutIsTooLate) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1000 + BusGate::kForwardedRequestTimeoutMs - 1, 0x03),
              Relay::TO_CONTROLLER);
    ASSERT_TRUE(forward_info(bus, 0x03, 5000));
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 5000 + BusGate::kForwardedRequestTimeoutMs, 0x03),
              Relay::DROPPED);
}

TEST(PassthroughBus, LateReplyNeverAnswersTheNextRequest) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    // the controller retries after the timeout, with another code
    ASSERT_TRUE(forward_info(bus, 0x06, 1000 + kControllerRetryMs));
    // the late reply to the first request arrives now: wrong code, so it cannot complete the second
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1000 + kControllerRetryMs + 10, 0x03), Relay::DROPPED);
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1000 + kControllerRetryMs + 220, 0x06), Relay::TO_CONTROLLER);
}

TEST(PassthroughBus, ExpiredForwardIsCollectedOnceForTheHealthCheck) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    EXPECT_FALSE(bus.expire(1000 + BusGate::kForwardedRequestTimeoutMs - 1).has_value());
    const auto expired = bus.expire(1000 + BusGate::kForwardedRequestTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::PASSTHROUGH_FORWARD);
    EXPECT_FALSE(bus.expire(1000 + 2 * BusGate::kForwardedRequestTimeoutMs).has_value());
}

TEST(PassthroughBus, RepliedForwardIsNeverCountedAsExpired) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    ASSERT_EQ(relay_decision(bus, BusResponse::DATA, 1200, 0x03), Relay::TO_CONTROLLER);
    EXPECT_FALSE(bus.expire(5000).has_value());
}

// ════════════════════════════════════════════════════════════════
// One request at a time
// ════════════════════════════════════════════════════════════════

TEST(PassthroughBus, RefusedForwardLeavesTheOutstandingRequestAlone) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    ASSERT_FALSE(forward_set(bus, 1100));
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1200, 0x03), Relay::TO_CONTROLLER);
}

// ════════════════════════════════════════════════════════════════
// The ESP's own remote temperature packet in passthrough
// ════════════════════════════════════════════════════════════════

TEST(PassthroughBusOwnRequest, AckToTheEspsOwnPacketIsSwallowed) {
    BusGate bus;
    ASSERT_TRUE(send_own_remote_temperature(bus, 1000));
    EXPECT_EQ(relay_decision(bus, BusResponse::ACK, 1200), Relay::SWALLOWED);
    EXPECT_TRUE(bus.is_idle(1200));
}

TEST(PassthroughBusOwnRequest, ControllerRequestIsRefusedWhileTheEspsPacketIsOutstanding) {
    BusGate bus;
    ASSERT_TRUE(send_own_remote_temperature(bus, 1000));
    EXPECT_FALSE(forward_info(bus, 0x03, 1100));
    EXPECT_FALSE(forward_set(bus, 1100));
}

TEST(PassthroughBusOwnRequest, EspPacketIsRefusedWhileAControllerRequestIsOutstanding) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    EXPECT_FALSE(send_own_remote_temperature(bus, 1100));
}

// ════════════════════════════════════════════════════════════════
// Switching masters: nothing may be outstanding when the ESP leaves passthrough
// ════════════════════════════════════════════════════════════════

TEST(PassthroughBusExit, BusIsNotIdleBetweenTheForwardAndItsReply) {
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    EXPECT_FALSE(bus.is_idle(1100));   // exitPacPassthrough() waits: the reply still has to reach the controller
    ASSERT_EQ(relay_decision(bus, BusResponse::DATA, 1200, 0x03), Relay::TO_CONTROLLER);
    EXPECT_TRUE(bus.is_idle(1200));
}

TEST(PassthroughBusExit, ReleaseDropsAnOutstandingForward) {
    // reconnectUART() / session loss: the reply of the old session must not be relayed
    BusGate bus;
    ASSERT_TRUE(forward_info(bus, 0x03, 1000));
    bus.release();
    EXPECT_EQ(relay_decision(bus, BusResponse::DATA, 1100, 0x03), Relay::DROPPED);
    EXPECT_FALSE(bus.expire(5000).has_value());
}
