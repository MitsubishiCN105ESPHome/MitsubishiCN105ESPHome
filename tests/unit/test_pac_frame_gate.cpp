/// test_pac_frame_gate.cpp — Tests for which upstream (PAC) frames the ESP serves: the controller is held off
/// until the ESP's own heat pump session is fully established, CONNECT included.
/// Deps: cn105_protocol.h, connect_handshake.h (production code). The handshake is driven through a fake of its hooks.
#include <gtest/gtest.h>
#include <functional>
#include <string>
#include <vector>
#include "cn105_protocol.h"
#include "connect_handshake.h"

using namespace cn105_protocol;

// ════════════════════════════════════════════════════════════════
// pac_frame_gate
// ════════════════════════════════════════════════════════════════

TEST(PacFrameGate, ServesWhenTheHeatPumpSessionIsUp) {
    EXPECT_EQ(pac_frame_gate(false, true), PacFrameGate::SERVE);
}

TEST(PacFrameGate, HoldsTheControllerOffUntilTheHeatPumpSessionIsUp) {
    EXPECT_EQ(pac_frame_gate(false, false), PacFrameGate::DROP_HP_NOT_CONNECTED);
}

TEST(PacFrameGate, ForcedDisconnectWinsOverEverything) {
    EXPECT_EQ(pac_frame_gate(true, true), PacFrameGate::DROP_DISCONNECT_FORCED);
    EXPECT_EQ(pac_frame_gate(true, false), PacFrameGate::DROP_DISCONNECT_FORCED);
}

// ════════════════════════════════════════════════════════════════
// The gate with the real handshake: the controller's CONNECT is only answered once
// the ESP knows whether the unit accepts installer mode.
// ════════════════════════════════════════════════════════════════

namespace {

using esphome::cn105::ConnectHandshake;
using esphome::cn105::HandshakeHooks;
using esphome::cn105::HandshakePhase;

// Fake of the hooks CN105Climate supplies: named timers on a fake clock, and the connected flag
// that isHeatpumpConnected() reads.
class HandshakeFake {
public:
    explicit HandshakeFake(bool installer_mode) { hs.set_installer_mode(installer_mode); }
    HandshakeFake(const HandshakeFake&) = delete;
    HandshakeFake& operator=(const HandshakeFake&) = delete;

    bool connected = false;
    ConnectHandshake hs{HandshakeHooks{
        []() {},  // sendInstallerConnectPacket
        [this](const char* name, uint32_t delay, std::function<void()> cb) {
            cancel(name);
            timers_.push_back({name, now_ + delay, std::move(cb)});
        },
        [this](const char* name) { cancel(name); },
        [this]() { connected = true; },
        []() {},  // reconnect
        [](esphome::cn105::HandshakeEvent) {},
    }};

    // CN105Climate::isHeatpumpConnected()
    bool hp_session_established() const { return connected; }
    // What processPacFrame() does with a controller CONNECT right now
    PacFrameGate gate() const { return pac_frame_gate(false, hp_session_established()); }

    void connect_sent() { connected = false; hs.on_connect_sent(); }
    void advance(uint32_t ms) {
        const uint32_t target = now_ + ms;
        for (;;) {
            int best = -1;
            for (size_t i = 0; i < timers_.size(); ++i) {
                if (timers_[i].deadline <= target && (best < 0 || timers_[i].deadline < timers_[best].deadline)) {
                    best = static_cast<int>(i);
                }
            }
            if (best < 0) break;
            Timer t = timers_[best];
            timers_.erase(timers_.begin() + best);
            now_ = t.deadline;
            t.cb();
        }
        now_ = target;
    }

private:
    struct Timer { std::string name; uint32_t deadline; std::function<void()> cb; };
    void cancel(const std::string& name) {
        for (size_t i = 0; i < timers_.size(); ++i) {
            if (timers_[i].name == name) { timers_.erase(timers_.begin() + i); return; }
        }
    }
    uint32_t now_ = 0;
    std::vector<Timer> timers_;
};

}  // namespace

TEST(PacFrameGateHandshake, ControllerIsHeldOffWhileTheStandardHandshakeIsPending) {
    HandshakeFake fake(true);
    fake.connect_sent();
    EXPECT_EQ(fake.gate(), PacFrameGate::DROP_HP_NOT_CONNECTED);
}

TEST(PacFrameGateHandshake, ControllerIsHeldOffWhileTheInstallerHandshakeIsPending) {
    // The race this prevents: 0x7A is in, the unit may or may not accept installer mode, and the answer is
    // not known yet. A controller CONNECT answered now could only get a user session.
    HandshakeFake fake(true);
    fake.connect_sent();
    fake.hs.on_standard_reply();
    EXPECT_FALSE(fake.hs.installer_session_active());
    EXPECT_NE(fake.hs.phase(), HandshakePhase::DONE);
    EXPECT_EQ(fake.gate(), PacFrameGate::DROP_HP_NOT_CONNECTED);
    fake.advance(esphome::cn105::HandshakeProtocol::kInstallerSendGapMs);   // 0x5B written, waiting for 0x7B
    EXPECT_EQ(fake.hs.phase(), HandshakePhase::AWAIT_INSTALLER);
    EXPECT_EQ(fake.gate(), PacFrameGate::DROP_HP_NOT_CONNECTED);
}

TEST(PacFrameGateHandshake, ControllerIsServedOnceTheInstallerSessionIsActive) {
    HandshakeFake fake(true);
    fake.connect_sent();
    fake.hs.on_standard_reply();
    fake.advance(esphome::cn105::HandshakeProtocol::kInstallerSendGapMs);
    fake.hs.on_installer_reply();
    EXPECT_EQ(fake.gate(), PacFrameGate::SERVE);
    EXPECT_TRUE(fake.hs.installer_session_active());   // so a controller 0x5B is answered
}

TEST(PacFrameGateHandshake, ControllerIsServedAfterTheInstallerTimeoutWithoutAnInstallerSession) {
    HandshakeFake fake(true);
    fake.connect_sent();
    fake.hs.on_standard_reply();
    fake.advance(esphome::cn105::HandshakeProtocol::kInstallerSendGapMs);
    EXPECT_EQ(fake.gate(), PacFrameGate::DROP_HP_NOT_CONNECTED);
    fake.advance(esphome::cn105::HandshakeProtocol::kInstallerConnectTimeoutMs);
    EXPECT_EQ(fake.gate(), PacFrameGate::SERVE);
    EXPECT_FALSE(fake.hs.installer_session_active());   // the answer is final: a controller 0x5B is not answered
    EXPECT_TRUE(fake.hs.installer_declined());
}

TEST(PacFrameGateHandshake, WithoutInstallerModeTheControllerIsServedAtOnce) {
    HandshakeFake fake(false);
    fake.connect_sent();
    EXPECT_EQ(fake.gate(), PacFrameGate::DROP_HP_NOT_CONNECTED);
    fake.hs.on_standard_reply();
    EXPECT_EQ(fake.gate(), PacFrameGate::SERVE);
}

TEST(PacFrameGateHandshake, AReconnectHoldsTheControllerOffAgain) {
    HandshakeFake fake(true);
    fake.connect_sent();
    fake.hs.on_standard_reply();
    fake.advance(esphome::cn105::HandshakeProtocol::kInstallerSendGapMs);
    fake.hs.on_installer_reply();
    ASSERT_EQ(fake.gate(), PacFrameGate::SERVE);
    // reconnectUART(): the link goes down and a new CONNECT is sent
    fake.connected = false;
    fake.hs.on_disconnect();
    fake.connect_sent();
    EXPECT_EQ(fake.gate(), PacFrameGate::DROP_HP_NOT_CONNECTED);
    EXPECT_FALSE(fake.hs.installer_session_active());   // the old answer is not served to the controller
}

TEST(PacFrameGateHandshake, TheGateOpensOnlyWhenTheHandshakeIsDone) {
    // For every step of the sequence: served implies DONE. That is what makes the installer answer final.
    for (const bool installer_mode : {false, true}) {
        HandshakeFake fake(installer_mode);
        fake.connect_sent();
        auto check = [&]() {
            if (fake.gate() == PacFrameGate::SERVE) EXPECT_EQ(fake.hs.phase(), HandshakePhase::DONE);
        };
        check();
        fake.hs.on_standard_reply();
        check();
        for (int ms = 0; ms < 6000; ms += 500) { fake.advance(500); check(); }
    }
}
