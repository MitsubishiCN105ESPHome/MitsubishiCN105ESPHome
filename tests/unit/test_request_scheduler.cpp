/// test_request_scheduler.cpp — Tests for esphome::RequestScheduler (production code).
/// Deps: request_scheduler.cpp compiled with CN105_UNIT_TEST, scheduler_test_support.h
///
/// The scheduler keeps at most one request outstanding. A reply only advances the cycle
/// while its request is awaiting; duplicates and replies to a request that was given up
/// on (soft timeout) are ignored, so the cycle can never fork into two outstanding requests.
///
/// After a reply the scheduler waits for the line to go idle before the next write: it arms
/// a named timer and sends from that timer. The harnesses below therefore keep timers with a
/// due time and only run them when a test advances the fake clock. Running them on arming
/// would hide the gap: the suite would still pass with the delay set to 0 ms.
#include <gtest/gtest.h>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>
#include "request_scheduler.h"
#include "bus_gate.h"
#include "functions_restore.h"
#include "functions_sequence.h"
#include <algorithm>

namespace esphome {
class CN105Climate {};
}

namespace {
uint32_t fakeClockMs = 1000;
}

uint32_t scheduler_test_clock_ms() {
    return fakeClockMs;
}

namespace {

using esphome::CN105Climate;
using esphome::InfoRequest;
using esphome::RequestScheduler;

constexpr uint8_t kSettingsCode = 0x02;
constexpr uint8_t kStandbyCode = 0x09;
constexpr uint8_t kStatusCode = 0x06;
constexpr uint32_t kStandbySoftTimeoutMs = 500;

// The requirement, stated here on purpose instead of reading RequestScheduler::RESPONSE_GAP_MS:
// a change to the production constant or timer name must fail these tests, not follow along.
constexpr uint32_t kResponseGapMs = 10;
constexpr const char* kNextAfterResponseTimer = "info_next_after_response";

std::string softTimeoutName(uint8_t code) {
    char name[32];
    std::snprintf(name, sizeof(name), "info_timeout_0x%02X", code);
    return name;
}

// ESPHome-style named timeouts on the fake clock. Nothing runs when a timer is armed;
// advance() moves the clock and fires what is due, in due order.
struct FakeTimers {
    struct Timer {
        std::string name;
        uint32_t delayMs;
        uint32_t dueMs;
        std::function<void()> callback;
    };
    std::vector<Timer> timers;

    // Like set_timeout: a timer with the same name is replaced.
    void set(const std::string& name, uint32_t delayMs, std::function<void()> callback) {
        cancel(name);
        timers.push_back({name, delayMs, fakeClockMs + delayMs, std::move(callback)});
    }

    void cancel(const std::string& name) {
        for (size_t i = 0; i < timers.size(); ++i) {
            if (timers[i].name == name) {
                timers.erase(timers.begin() + static_cast<std::ptrdiff_t>(i));
                return;
            }
        }
    }

    const Timer* find(const std::string& name) const {
        for (const auto& timer : timers) {
            if (timer.name == name) return &timer;
        }
        return nullptr;
    }

    // Run one named timer now, without moving the clock (a soft timeout that "expired").
    bool fire(const std::string& name) {
        for (size_t i = 0; i < timers.size(); ++i) {
            if (timers[i].name == name) {
                std::function<void()> callback = std::move(timers[i].callback);
                timers.erase(timers.begin() + static_cast<std::ptrdiff_t>(i));
                callback();
                return true;
            }
        }
        return false;
    }

    // Moves the fake clock and fires every timer that falls due, earliest first.
    // Loops because a fired callback can arm another timer that is also due.
    void advance(uint32_t ms) {
        const uint32_t target = fakeClockMs + ms;
        for (;;) {
            int best = -1;
            for (size_t i = 0; i < timers.size(); ++i) {
                if (timers[i].dueMs <= target &&
                    (best < 0 || timers[i].dueMs < timers[static_cast<size_t>(best)].dueMs)) {
                    best = static_cast<int>(i);
                }
            }
            if (best < 0) break;
            Timer due = std::move(timers[static_cast<size_t>(best)]);
            timers.erase(timers.begin() + best);
            if (due.dueMs > fakeClockMs) fakeClockMs = due.dueMs;
            due.callback();
        }
        fakeClockMs = target;
    }
};

class SchedulerHarness {
public:
    SchedulerHarness()
        : scheduler(
            [this](uint8_t code) { this->sentCodes.push_back(code); return true; },
            [this](const std::string& name, uint32_t delayMs, std::function<void()> callback) {
                this->timers.set(name, delayMs, std::move(callback));
            },
            [this]() { ++this->terminateCount; },
            [this]() -> CN105Climate* { return &this->climate; },
            [this]() { ++this->abandonCount; }
        ) {
        fakeClockMs = 1000;

        InfoRequest settings("settings", "Settings", kSettingsCode, 3, 0);
        settings.onResponse = [this](CN105Climate&) { this->respondedCodes.push_back(kSettingsCode); };
        this->scheduler.register_request(settings);

        InfoRequest standby("standby", "Standby", kStandbyCode, 3, kStandbySoftTimeoutMs);
        standby.onResponse = [this](CN105Climate&) { this->respondedCodes.push_back(kStandbyCode); };
        this->scheduler.register_request(standby);

        InfoRequest status("status", "Status", kStatusCode, 3, 0);
        status.onResponse = [this](CN105Climate&) { this->respondedCodes.push_back(kStatusCode); };
        this->scheduler.register_request(status);
    }

    void startCycle() {
        this->scheduler.send_next_after(0x00);
    }

    void advance(uint32_t ms) { this->timers.advance(ms); }

    // A reply, followed by the idle gap the scheduler waits before the next write.
    bool respond(uint8_t code) {
        const bool handled = this->scheduler.process_response(code);
        this->advance(kResponseGapMs);
        return handled;
    }

    bool fireTimeoutFor(uint8_t code) {
        return this->timers.fire(softTimeoutName(code));
    }

    CN105Climate climate;
    std::vector<uint8_t> sentCodes;
    std::vector<uint8_t> respondedCodes;
    FakeTimers timers;
    int terminateCount = 0;
    int abandonCount = 0;
    RequestScheduler scheduler;
};

}  // namespace

// ════════════════════════════════════════════════════════════════
// Normal cycle
// ════════════════════════════════════════════════════════════════

TEST(RequestScheduler, CycleSendsOneRequestPerReply) {
    SchedulerHarness harness;
    harness.startCycle();
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode}));

    EXPECT_TRUE(harness.respond(kSettingsCode));
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode}));

    EXPECT_TRUE(harness.respond(kStandbyCode));
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode, kStatusCode}));
    EXPECT_EQ(harness.terminateCount, 0);

    EXPECT_TRUE(harness.respond(kStatusCode));
    EXPECT_EQ(harness.terminateCount, 1);
    EXPECT_EQ(harness.respondedCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode, kStatusCode}));
}

TEST(RequestScheduler, UnmanagedCodeIsNotHandled) {
    SchedulerHarness harness;
    harness.startCycle();
    EXPECT_FALSE(harness.respond(0x77));
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode}));
}

// ════════════════════════════════════════════════════════════════
// Idle gap between a reply and the next write (#780)
// ════════════════════════════════════════════════════════════════

TEST(RequestScheduler, NextRequestWaitsForTheResponseGap) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.scheduler.process_response(kSettingsCode));

    const auto* timer = harness.timers.find(kNextAfterResponseTimer);
    ASSERT_NE(timer, nullptr) << "the next request must be deferred through a timer";
    EXPECT_EQ(timer->delayMs, kResponseGapMs);
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode}));

    harness.advance(kResponseGapMs - 1);
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode})) << "sent before the gap elapsed";

    harness.advance(1);
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode}));
    EXPECT_EQ(harness.timers.find(kNextAfterResponseTimer), nullptr);
}

TEST(RequestScheduler, EndOfCycleWaitsForTheResponseGap) {
    // send_next_after() also ends the cycle, and ending it can write the remote temperature
    // packet, so that write needs the same idle time.
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.respond(kSettingsCode));
    ASSERT_TRUE(harness.respond(kStandbyCode));
    ASSERT_EQ(harness.sentCodes.back(), kStatusCode);

    ASSERT_TRUE(harness.scheduler.process_response(kStatusCode));
    EXPECT_EQ(harness.terminateCount, 0);

    harness.advance(kResponseGapMs - 1);
    EXPECT_EQ(harness.terminateCount, 0) << "cycle ended before the gap elapsed";

    harness.advance(1);
    EXPECT_EQ(harness.terminateCount, 1);
}

TEST(RequestScheduler, WithoutATimeoutCallbackTheNextRequestIsSentAtOnce) {
    std::vector<uint8_t> sentCodes;
    RequestScheduler scheduler([&sentCodes](uint8_t code) { sentCodes.push_back(code); return true; });
    InfoRequest settings("settings", "Settings", kSettingsCode, 3, 0);
    scheduler.register_request(settings);
    InfoRequest status("status", "Status", kStatusCode, 3, 0);
    scheduler.register_request(status);

    scheduler.send_next_after(0x00);
    ASSERT_TRUE(scheduler.process_response(kSettingsCode));

    EXPECT_EQ(sentCodes, (std::vector<uint8_t>{kSettingsCode, kStatusCode}));
}

// ════════════════════════════════════════════════════════════════
// Duplicate and unsolicited replies
// ════════════════════════════════════════════════════════════════

TEST(RequestScheduler, DuplicateReplyDoesNotSendAnotherRequest) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.respond(kSettingsCode));
    ASSERT_EQ(harness.sentCodes.size(), 2u);

    EXPECT_TRUE(harness.respond(kSettingsCode));

    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode}));
    EXPECT_EQ(harness.respondedCodes, (std::vector<uint8_t>{kSettingsCode}));
}

TEST(RequestScheduler, DuplicateReplyDuringTheGapDoesNotArmASecondSend) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.scheduler.process_response(kSettingsCode));   // gap timer armed
    ASSERT_NE(harness.timers.find(kNextAfterResponseTimer), nullptr);

    EXPECT_TRUE(harness.scheduler.process_response(kSettingsCode));   // duplicate, still inside the gap
    EXPECT_EQ(harness.timers.timers.size(), 1u);

    harness.advance(kResponseGapMs);

    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode}));
    EXPECT_EQ(harness.respondedCodes, (std::vector<uint8_t>{kSettingsCode}));
}

TEST(RequestScheduler, ReplyBeforeAnyRequestIsIgnored) {
    SchedulerHarness harness;
    EXPECT_TRUE(harness.respond(kSettingsCode));
    EXPECT_TRUE(harness.sentCodes.empty());
    EXPECT_TRUE(harness.respondedCodes.empty());
    EXPECT_EQ(harness.terminateCount, 0);
}

TEST(RequestScheduler, ReplyForARequestThatIsNotTheCurrentOneIsIgnored) {
    SchedulerHarness harness;
    harness.startCycle();

    EXPECT_TRUE(harness.respond(kStatusCode));

    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode}));
    EXPECT_TRUE(harness.respondedCodes.empty());
}

// ════════════════════════════════════════════════════════════════
// Soft timeout
// ════════════════════════════════════════════════════════════════

TEST(RequestScheduler, SoftTimeoutAbandonsThenAdvancesOnce) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.respond(kSettingsCode));
    ASSERT_EQ(harness.sentCodes.back(), kStandbyCode);
    const auto* timer = harness.timers.find(softTimeoutName(kStandbyCode));
    ASSERT_NE(timer, nullptr);
    EXPECT_EQ(timer->delayMs, kStandbySoftTimeoutMs);

    ASSERT_TRUE(harness.fireTimeoutFor(kStandbyCode));

    EXPECT_EQ(harness.abandonCount, 1);
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode, kStatusCode}));
}

TEST(RequestScheduler, ReplyAfterSoftTimeoutIsIgnored) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.respond(kSettingsCode));
    ASSERT_TRUE(harness.fireTimeoutFor(kStandbyCode));
    const std::vector<uint8_t> sentBeforeReply = harness.sentCodes;

    EXPECT_TRUE(harness.respond(kStandbyCode));

    EXPECT_EQ(harness.sentCodes, sentBeforeReply);
    EXPECT_EQ(harness.terminateCount, 0);
    EXPECT_EQ(harness.respondedCodes, (std::vector<uint8_t>{kSettingsCode}));
}

TEST(RequestScheduler, TimerLeftOverFromAnAnsweredRequestDoesNothing) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.respond(kSettingsCode));
    ASSERT_TRUE(harness.respond(kStandbyCode));
    const std::vector<uint8_t> sentBeforeTimer = harness.sentCodes;

    ASSERT_TRUE(harness.fireTimeoutFor(kStandbyCode));

    EXPECT_EQ(harness.abandonCount, 0);
    EXPECT_EQ(harness.sentCodes, sentBeforeTimer);
}

TEST(RequestScheduler, RepeatedSoftTimeoutsDisableTheRequest) {
    SchedulerHarness harness;
    for (int attempt = 0; attempt < 3; ++attempt) {
        harness.startCycle();
        ASSERT_TRUE(harness.respond(kSettingsCode));
        ASSERT_TRUE(harness.fireTimeoutFor(kStandbyCode));
        ASSERT_TRUE(harness.respond(kStatusCode));
    }
    EXPECT_EQ(harness.abandonCount, 3);

    harness.sentCodes.clear();
    harness.startCycle();
    ASSERT_TRUE(harness.respond(kSettingsCode));
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStatusCode}));
}

TEST(RequestScheduler, SoftTimeoutWithoutAbandonCallbackStillAdvances) {
    std::vector<uint8_t> sentCodes;
    std::vector<std::function<void()>> timeoutCallbacks;
    RequestScheduler scheduler(
        [&sentCodes](uint8_t code) { sentCodes.push_back(code); return true; },
        [&timeoutCallbacks](const std::string&, uint32_t, std::function<void()> callback) {
            timeoutCallbacks.push_back(std::move(callback));
        });
    InfoRequest standby("standby", "Standby", kStandbyCode, 3, kStandbySoftTimeoutMs);
    scheduler.register_request(standby);
    InfoRequest status("status", "Status", kStatusCode, 3, 0);
    scheduler.register_request(status);

    scheduler.send_next_after(0x00);
    ASSERT_EQ(timeoutCallbacks.size(), 1u);
    timeoutCallbacks[0]();

    EXPECT_EQ(sentCodes, (std::vector<uint8_t>{kStandbyCode, kStatusCode}));
}

TEST(RequestScheduler, ResetPendingMakesStaleSoftTimeoutHarmless) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.respond(kSettingsCode));                      // standby now awaiting, timer armed
    ASSERT_NE(harness.timers.find(softTimeoutName(kStandbyCode)), nullptr);
    const std::vector<uint8_t> sentBefore = harness.sentCodes;

    harness.scheduler.reset_pending();                                // link dropped
    ASSERT_TRUE(harness.fireTimeoutFor(kStandbyCode));                // stale timer from the dead session

    EXPECT_EQ(harness.abandonCount, 0);                               // did not release anyone's claim
    EXPECT_EQ(harness.sentCodes, sentBefore);                         // did not continue the dead cycle
}

TEST(RequestScheduler, ResetPendingDuringTheGapDoesNotContinueTheDeadCycle) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.scheduler.process_response(kSettingsCode));   // gap timer armed, not yet fired
    ASSERT_NE(harness.timers.find(kNextAfterResponseTimer), nullptr);

    harness.scheduler.reset_pending();                                // link dropped inside the gap
    harness.advance(kResponseGapMs);                                  // the dead session's timer comes due

    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode}));
    EXPECT_EQ(harness.terminateCount, 0);
}

TEST(RequestScheduler, StaleGapTimerDoesNotForkTheNewSession) {
    SchedulerHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.scheduler.process_response(kSettingsCode));   // gap timer armed for the old session

    harness.scheduler.reset_pending();                                // link dropped inside the gap
    harness.startCycle();                                             // new session: settings awaiting again
    ASSERT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kSettingsCode}));

    harness.advance(kResponseGapMs);                                  // the old session's timer comes due

    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kSettingsCode}))
        << "stale gap timer sent a second request while the new session awaits a reply";

    EXPECT_TRUE(harness.respond(kSettingsCode));                      // the new session still advances normally
    EXPECT_EQ(harness.sentCodes.back(), kStandbyCode);
}

TEST(RequestScheduler, ResetPendingIgnoresRepliesFromTheDeadSession) {
    SchedulerHarness harness;
    harness.startCycle();
    harness.scheduler.reset_pending();

    EXPECT_TRUE(harness.respond(kSettingsCode));                      // managed, but not awaiting
    EXPECT_TRUE(harness.respondedCodes.empty());
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode}));
}

TEST(RequestScheduler, ResetPendingKeepsFailureCountsAndDisabledState) {
    SchedulerHarness harness;
    for (int attempt = 0; attempt < 3; ++attempt) {
        harness.startCycle();
        ASSERT_TRUE(harness.respond(kSettingsCode));
        ASSERT_TRUE(harness.fireTimeoutFor(kStandbyCode));
        ASSERT_TRUE(harness.respond(kStatusCode));
    }                                                                 // standby is now disabled

    harness.scheduler.reset_pending();
    harness.sentCodes.clear();
    harness.startCycle();
    ASSERT_TRUE(harness.respond(kSettingsCode));
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStatusCode}));  // still skipped
}

TEST(RequestScheduler, CycleWorksNormallyAfterReset) {
    SchedulerHarness harness;
    harness.startCycle();
    harness.scheduler.reset_pending();
    harness.sentCodes.clear();

    harness.startCycle();
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode}));
    EXPECT_TRUE(harness.respond(kSettingsCode));
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode}));
}

TEST(RequestScheduler, FailedSendDoesNotMarkAwaitingOrArmTimeout) {
    bool sendOk = false, responded = false;
    std::vector<std::string> timeouts;
    RequestScheduler scheduler(
        [&sendOk](uint8_t) { return sendOk; },
        [&timeouts](const std::string& n, uint32_t, std::function<void()>) { timeouts.push_back(n); });
    InfoRequest standby("standby", "Standby", kStandbyCode, 3, kStandbySoftTimeoutMs);
    standby.onResponse = [&responded](CN105Climate&) { responded = true; };
    scheduler.register_request(standby);

    scheduler.send_next_after(0x00);                       // send fails

    EXPECT_TRUE(timeouts.empty());                         // no timer for a request that never went out
    EXPECT_TRUE(scheduler.process_response(kStandbyCode)); // managed...
    EXPECT_FALSE(responded);                               // ...but not awaiting, so ignored
    EXPECT_TRUE(timeouts.empty());                         // and no gap timer armed either
}

TEST(RequestScheduler, FailedSendDoesNotConsumeTheIntervalSlot) {
    bool sendOk = false;
    std::vector<uint8_t> sent;
    RequestScheduler scheduler([&](uint8_t c) { if (sendOk) sent.push_back(c); return sendOk; });
    InfoRequest funcs("functions1", "Functions", 0x20, 3, 0, /*interval_ms=*/60000);
    scheduler.register_request(funcs);

    scheduler.send_next_after(0x00);                       // fails
    sendOk = true;
    scheduler.send_next_after(0x00);                       // must retry, not skip for the interval

    EXPECT_EQ(sent, (std::vector<uint8_t>{0x20}));
}

// ════════════════════════════════════════════════════════════════
// Scheduler + BusGate wired the way CN105Climate wires them
// ════════════════════════════════════════════════════════════════
//
// The send callback claims the gate with the request's code (buildAndSendInfoPacket()),
// the abandon callback releases an INFO_REQUEST claim (cn105.cpp constructor), and
// deliver() runs a reply through the gate first, then the scheduler
// (getDataFromResponsePacket()). These tests cover how the two interact, which neither
// the BusGate tests nor the scheduler-only tests can.

namespace {

using esphome::cn105::BusExpectedResponse;
using esphome::cn105::BusGate;
using esphome::cn105::BusRequestKind;
using esphome::cn105::BusResponse;

class GatedHarness {
public:
    GatedHarness()
        : scheduler(
            [this](uint8_t code) {  // mirrors buildAndSendInfoPacket()
                if (!this->gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA,
                                      fakeClockMs, BusGate::kReplyTimeoutMs, code)) {
                    return false;
                }
                this->sentCodes.push_back(code);
                return true;
            },
            [this](const std::string& name, uint32_t delayMs, std::function<void()> callback) {
                this->timers.set(name, delayMs, std::move(callback));
            },
            [this]() { ++this->terminateCount; },
            [this]() -> CN105Climate* { return &this->climate; },
            [this]() {  // mirrors the abandon callback in cn105.cpp
                ++this->abandonCount;
                if (this->gate.outstanding_kind() == BusRequestKind::INFO_REQUEST) {
                    this->gate.release();
                }
            }) {
        fakeClockMs = 1000;

        InfoRequest settings("settings", "Settings", kSettingsCode, 3, 0);
        settings.onResponse = [this](CN105Climate&) { this->respondedCodes.push_back(kSettingsCode); };
        this->scheduler.register_request(settings);

        InfoRequest standby("standby", "Standby", kStandbyCode, 3, kStandbySoftTimeoutMs);
        standby.onResponse = [this](CN105Climate&) { this->respondedCodes.push_back(kStandbyCode); };
        this->scheduler.register_request(standby);

        InfoRequest status("status", "Status", kStatusCode, 3, 0);
        status.onResponse = [this](CN105Climate&) { this->respondedCodes.push_back(kStatusCode); };
        this->scheduler.register_request(status);
    }

    void startCycle() { this->scheduler.send_next_after(0x00); }

    // Mirrors getDataFromResponsePacket(): the gate decides first, the scheduler second.
    // Returns false when the gate rejects the reply as stray. An accepted reply is followed
    // by the idle gap, so the next request (if any) is out when this returns.
    bool deliver(uint8_t code) {
        if (!this->gate.complete(BusResponse::DATA, fakeClockMs, code).has_value()) {
            return false;
        }
        const bool handled = this->scheduler.process_response(code);
        this->timers.advance(kResponseGapMs);
        return handled;
    }

    // Mirrors disconnectUART(): drop the claim and forget every in-flight request.
    void disconnect() {
        this->gate.release();
        this->scheduler.reset_pending();
    }

    bool fireTimeoutFor(uint8_t code) {
        return this->timers.fire(softTimeoutName(code));
    }

    CN105Climate climate;
    BusGate gate;
    std::vector<uint8_t> sentCodes;
    std::vector<uint8_t> respondedCodes;
    FakeTimers timers;
    int terminateCount = 0;
    int abandonCount = 0;
    RequestScheduler scheduler;
};

}  // namespace

// The bug this guards against: request A (standby) soft-times out, request B (status) claims
// the gate, then A's late reply arrives. Matching by type alone would let A's reply complete
// B's claim; B's real reply would then be dropped as "nobody is waiting" and the cycle would
// stall until the cycle timeout.
TEST(RequestSchedulerWithGate, LateReplyAfterSoftTimeoutDoesNotStealTheNextClaim) {
    GatedHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.deliver(kSettingsCode));                  // standby (0x09) now outstanding
    ASSERT_TRUE(harness.fireTimeoutFor(kStandbyCode));            // abandoned; status (0x06) claims the gate
    ASSERT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode, kStatusCode}));
    EXPECT_EQ(harness.abandonCount, 1);

    EXPECT_FALSE(harness.deliver(kStandbyCode));                  // A's late reply: rejected by the gate

    EXPECT_FALSE(harness.gate.is_idle(fakeClockMs));              // B's claim is intact
    EXPECT_EQ(harness.gate.outstanding_kind(), BusRequestKind::INFO_REQUEST);
    EXPECT_EQ(harness.respondedCodes, (std::vector<uint8_t>{kSettingsCode}));
    EXPECT_EQ(harness.terminateCount, 0);

    EXPECT_TRUE(harness.deliver(kStatusCode));                    // B's real reply still completes the cycle
    EXPECT_EQ(harness.respondedCodes, (std::vector<uint8_t>{kSettingsCode, kStatusCode}));
    EXPECT_EQ(harness.terminateCount, 1);
    EXPECT_TRUE(harness.gate.is_idle(fakeClockMs));
}

// A duplicate of an already-consumed reply must not complete the claim of the request
// that was sent after it.
TEST(RequestSchedulerWithGate, DuplicateReplyDoesNotCompleteTheNextClaim) {
    GatedHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.deliver(kSettingsCode));                  // standby (0x09) now outstanding

    EXPECT_FALSE(harness.deliver(kSettingsCode));                 // duplicate 0x02

    EXPECT_FALSE(harness.gate.is_idle(fakeClockMs));
    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode}));
    EXPECT_EQ(harness.respondedCodes, (std::vector<uint8_t>{kSettingsCode}));
    EXPECT_TRUE(harness.deliver(kStandbyCode));                   // the real reply still works
    EXPECT_EQ(harness.sentCodes.back(), kStatusCode);
}

// Past the reply timeout the claim counts as lost: a late reply is ignored and the cycle
// does not advance (the firmware's cycle timeout takes over from there).
TEST(RequestSchedulerWithGate, ReplyAfterTheGateTimeoutIsIgnored) {
    GatedHarness harness;
    harness.startCycle();                                         // claim for 0x02
    fakeClockMs += BusGate::kReplyTimeoutMs;

    EXPECT_FALSE(harness.deliver(kSettingsCode));

    EXPECT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode}));
    EXPECT_TRUE(harness.respondedCodes.empty());
    EXPECT_EQ(harness.terminateCount, 0);
}

// Link drops mid-cycle, a new session starts, and leftovers of the dead session arrive:
// a stale soft-timeout timer and a late reply. Neither may disturb the new session's claim.
TEST(RequestSchedulerWithGate, DeadSessionLeftoversDoNotDisturbTheNewSession) {
    GatedHarness harness;
    harness.startCycle();
    ASSERT_TRUE(harness.deliver(kSettingsCode));                  // standby (0x09) outstanding, timer armed
    ASSERT_EQ(harness.timers.timers.size(), 1u);                  // only standby's soft timeout is left

    harness.disconnect();                                         // link dropped
    harness.startCycle();                                         // new session: 0x02 claims the gate
    ASSERT_EQ(harness.sentCodes, (std::vector<uint8_t>{kSettingsCode, kStandbyCode, kSettingsCode}));

    ASSERT_TRUE(harness.fireTimeoutFor(kStandbyCode));            // stale timer from the dead session
    EXPECT_EQ(harness.abandonCount, 0);                           // did not release the new claim
    EXPECT_EQ(harness.sentCodes.size(), 3u);                      // did not continue the dead cycle
    EXPECT_FALSE(harness.gate.is_idle(fakeClockMs));

    EXPECT_FALSE(harness.deliver(kStandbyCode));                  // late reply from the dead session
    EXPECT_FALSE(harness.gate.is_idle(fakeClockMs));              // new claim (0x02) intact

    EXPECT_TRUE(harness.deliver(kSettingsCode));                  // the new session proceeds normally
    EXPECT_EQ(harness.sentCodes.back(), kStandbyCode);
}

// ════════════════════════════════════════════════════════════════
// A request that holds the cycle (InfoRequest::holdNext / resume_after)
// ════════════════════════════════════════════════════════════════

namespace {

constexpr const char* kHoldTimer = "info_hold_timeout";
using TimerFn = std::function<void(const std::string&, uint32_t, std::function<void()>)>;

struct HoldRig {
    CN105Climate climate;
    FakeTimers timers;
    std::vector<uint8_t> sent;
    bool hold = true;              // verdict of holdNext (after a reply)
    bool holdOnTimeout = true;     // verdict of onTimeout (after a soft timeout)
    int timeoutCalls = 0;
    bool lastDisabledArg = false;
    int terminated = 0;
    RequestScheduler scheduler;

    explicit HoldRig(uint32_t softTimeoutMs = 0, bool withTimers = true, uint32_t holdTimeoutMs = 2500)
        : scheduler(
            [this](uint8_t code) { this->sent.push_back(code); return true; },
            withTimers ? TimerFn([this](const std::string& name, uint32_t delayMs, std::function<void()> cb) {
                this->timers.set(name, delayMs, std::move(cb));
            }) : TimerFn(nullptr),
            [this]() { ++this->terminated; },
            [this]() -> CN105Climate* { return &this->climate; }) {
        fakeClockMs = 1000;
        InfoRequest holder("holder", "Holder", 0x22, 3, softTimeoutMs);
        holder.holdNext = [this](CN105Climate&) { return this->hold; };
        holder.onTimeout = [this](CN105Climate&, bool disabled) {
            ++this->timeoutCalls;
            this->lastDisabledArg = disabled;
            return this->holdOnTimeout;
        };
        holder.hold_timeout_ms = holdTimeoutMs;
        this->scheduler.register_request(holder);
        InfoRequest next("next", "Next", kRoomCode, 3, 0);
        this->scheduler.register_request(next);
    }

    static constexpr uint8_t kRoomCode = 0x03;
};

}  // namespace

TEST(RequestSchedulerHold, HoldingRequestStopsTheCycleUntilResumed) {
    HoldRig rig;
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));

    EXPECT_TRUE(rig.scheduler.is_held());
    EXPECT_EQ(rig.timers.find(kNextAfterResponseTimer), nullptr) << "a held cycle must not arm the next send";
    rig.timers.advance(1000);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22}));
    EXPECT_EQ(rig.terminated, 0);

    rig.scheduler.resume_after(0x22);
    EXPECT_FALSE(rig.scheduler.is_held());
    rig.timers.advance(kResponseGapMs - 1);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22}));    // the idle gap still applies
    rig.timers.advance(1);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

TEST(RequestSchedulerHold, NotHoldingContinuesAsBefore) {
    HoldRig rig;
    rig.hold = false;
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));
    EXPECT_FALSE(rig.scheduler.is_held());
    rig.timers.advance(kResponseGapMs);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

// --- a hold can never stall the cycle ---

TEST(RequestSchedulerHold, EveryHoldArmsATimeout) {
    HoldRig rig(/*softTimeoutMs=*/0, /*withTimers=*/true, /*holdTimeoutMs=*/2500);
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));
    const auto* timer = rig.timers.find(kHoldTimer);
    ASSERT_NE(timer, nullptr) << "a hold without a timeout could stall the cycle";
    EXPECT_EQ(timer->delayMs, 2500u);
}

TEST(RequestSchedulerHold, HoldThatIsNeverResumedTimesOutAndTheCycleCarriesOn) {
    HoldRig rig(0, true, 2500);
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));

    rig.timers.advance(2499);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22}));
    EXPECT_TRUE(rig.scheduler.is_held());
    rig.timers.advance(1);
    EXPECT_FALSE(rig.scheduler.is_held());
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

TEST(RequestSchedulerHold, ResumingBeforeTheTimeoutCancelsIt) {
    HoldRig rig(0, true, 2500);
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));
    rig.scheduler.resume_after(0x22);
    rig.timers.advance(kResponseGapMs);
    ASSERT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));

    rig.timers.advance(10000);                              // the old hold timer must not fire a second send
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

TEST(RequestSchedulerHold, ResumeAfterTheHoldTimedOutDoesNothing) {
    HoldRig rig(0, true, 2500);
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));
    rig.timers.advance(2500);                               // timed out, cycle carried on with 0x03
    ASSERT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));

    rig.scheduler.resume_after(0x22);                       // the late owner: must not fork the cycle
    rig.timers.advance(10000);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

TEST(RequestSchedulerHold, ResumeWithoutAHoldDoesNothing) {
    HoldRig rig;
    rig.hold = false;
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));
    rig.timers.advance(kResponseGapMs);
    rig.scheduler.resume_after(0x22);
    rig.timers.advance(10000);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

TEST(RequestSchedulerHold, ALinkResetEndsTheHold) {
    HoldRig rig(0, true, 2500);
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));
    rig.scheduler.reset_pending();                          // link dropped while held

    EXPECT_FALSE(rig.scheduler.is_held());
    rig.scheduler.resume_after(0x22);                       // ignored
    rig.timers.advance(10000);                              // the dead session's hold timer is stale
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22}));
    EXPECT_EQ(rig.terminated, 0);
}

TEST(RequestSchedulerHold, ResumeAfterALinkResetIsStale) {
    HoldRig rig;
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));
    rig.scheduler.resume_after(0x22);
    rig.scheduler.reset_pending();                         // link dropped inside the gap
    rig.timers.advance(kResponseGapMs);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22}));
    EXPECT_EQ(rig.terminated, 0);
}

TEST(RequestSchedulerHold, NeverHoldsWithoutATimerToBoundIt) {
    // No timeout callback: a hold could not be bounded, so the cycle is simply not held.
    HoldRig rig(0, /*withTimers=*/false);
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.scheduler.process_response(0x22));
    EXPECT_FALSE(rig.scheduler.is_held());
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

// --- soft timeout of a holding request ---

TEST(RequestSchedulerHold, SoftTimeoutCanHoldTheCycleToo) {
    HoldRig rig(/*softTimeoutMs=*/500);
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.timers.fire(softTimeoutName(0x22)));

    EXPECT_EQ(rig.timeoutCalls, 1);
    EXPECT_FALSE(rig.lastDisabledArg);
    EXPECT_TRUE(rig.scheduler.is_held());
    rig.timers.advance(1000);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22})) << "a lost reply must not skip what the reply would have started";

    rig.scheduler.resume_after(0x22);
    rig.timers.advance(kResponseGapMs);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

TEST(RequestSchedulerHold, HoldAfterASoftTimeoutAlsoTimesOut) {
    HoldRig rig(500, true, 2500);
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.timers.fire(softTimeoutName(0x22)));
    ASSERT_NE(rig.timers.find(kHoldTimer), nullptr);
    rig.timers.advance(2500);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

TEST(RequestSchedulerHold, SoftTimeoutWithoutHoldContinues) {
    HoldRig rig(/*softTimeoutMs=*/500);
    rig.holdOnTimeout = false;
    rig.scheduler.send_next_after(0x00);
    ASSERT_TRUE(rig.timers.fire(softTimeoutName(0x22)));
    EXPECT_EQ(rig.timeoutCalls, 1);
    EXPECT_EQ(rig.sent, (std::vector<uint8_t>{0x22, 0x03}));
}

// ════════════════════════════════════════════════════════════════
// The functions reads in the poll cycle, wired the way CN105Climate wires them
// ════════════════════════════════════════════════════════════════
//
// Uses the production register_functions_reads(), FunctionsSnapshot, BusGate and scheduler.
// The harness only supplies what CN105Climate supplies: the send callback (buildAndSendInfoPacket),
// the reply routing (getDataFromResponsePacket / handleHeatpumpAck) and the power restore
// (beginFunctionsRestore / finishFunctionsRestore), the user change
// (finalizeControlIfUpdated) and the read retry in loop().

namespace {

using esphome::cn105::FunctionsReadHooks;
using esphome::cn105::FunctionsSnapshot;
namespace functions_claim = esphome::cn105::functions_claim;

constexpr uint8_t kPart1Code = 0x20;
constexpr uint8_t kPart2Code = 0x22;
constexpr uint8_t kRoomCode = 0x03;
constexpr const char* kRestoreTimer = "functions_restore";

static_assert(FUNCTIONS_HOLD_TIMEOUT_MS > BusGate::kReplyTimeoutMs,
              "the hold must outlast the bus reply timeout: a lost ack is the bus's business first");

heatpumpSettings settingsWithPower(const char* power) {
    heatpumpSettings s{};
    s.power = power;
    s.mode = "HEAT";
    s.temperature = 21.0f;
    return s;
}

class FunctionsHarness {
public:
    explicit FunctionsHarness(bool functionsEnabled = true, bool restoreOption = true, uint32_t intervalMs = 0)
        : scheduler(
            [this](uint8_t code) {  // mirrors buildAndSendInfoPacket()
                if (!this->gate.begin(BusRequestKind::INFO_REQUEST, BusExpectedResponse::DATA,
                                      fakeClockMs, BusGate::kReplyTimeoutMs, code)) {
                    return false;
                }
                esphome::cn105::before_info_request(this->snapshot, code);
                this->sentCodes.push_back(code);
                this->sentAtMs.push_back(fakeClockMs);
                return true;
            },
            [this](const std::string& name, uint32_t delayMs, std::function<void()> cb) {
                this->timers.set(name, delayMs, std::move(cb));
            },
            [this]() { ++this->terminateCount; },
            [this]() -> CN105Climate* { return &this->climate; },
            [this]() {
                ++this->abandonCount;
                if (this->gate.outstanding_kind() == BusRequestKind::INFO_REQUEST) this->gate.release();
            }) {
        fakeClockMs = 1000;
        this->snapshot.set_enabled(restoreOption);

        InfoRequest settings("settings", "Settings", 0x02, 3, 0);
        settings.onResponse = [this](CN105Climate&) { this->applySettingsReply(); };
        this->scheduler.register_request(settings);

        FunctionsReadHooks hooks;
        // mirrors registerHardwareSettingsRequests()
        hooks.can_read = [this](const CN105Climate&) {
            return !this->writePending && esphome::cn105::can_send_functions_packet(this->snapshot);
        };
        hooks.can_continue = [this](const CN105Climate&) { return this->snapshot.can_continue_read(this->writePending); };
        hooks.on_part1 = [this](CN105Climate&) { this->respondedCodes.push_back(kPart1Code); };
        hooks.on_part2 = [this](CN105Climate&) { this->respondedCodes.push_back(kPart2Code); };
        hooks.hold_after_last = [this](CN105Climate&) { return this->beginRestore(); };
        hooks.on_timeout = [this](CN105Climate&, bool disabled) {
            if (!disabled) ++this->retryCount;     // isGetFunctions_ = true
            return this->beginRestore();
        };
        esphome::cn105::register_functions_reads(this->scheduler, functionsEnabled, intervalMs, hooks, this->reads);

        InfoRequest room("room_temp", "Room temperature", kRoomCode, 3, 0);
        room.onResponse = [this](CN105Climate&) { this->respondedCodes.push_back(kRoomCode); };
        this->scheduler.register_request(room);
    }

    void startCycle() { this->scheduler.send_next_after(0x00); }

    // Mirrors heatpumpUpdate() + getSettingsFromResponsePacket(): the reply becomes current, and the power it
    // reported is saved (nothing is saved when it did not report one, or with the option off).
    void applySettingsReply() {
        this->current = this->reported;
        this->snapshot.capture(this->current, fakeClockMs);
    }

    // Mirrors finalizeControlIfUpdated().
    void userChange(const char* power, const char* mode) {
        this->wanted.power = power;
        this->wanted.mode = mode;
        if (esphome::cn105::changes_power(this->wanted)) {
            this->snapshot.cancel_restore();
        }
    }

    // Mirrors an out-of-cycle sendWantedSettingsDelegate(): any settings write makes the save stale.
    void outOfCycleSettingsWrite() { this->snapshot.discard(); }

    // Mirrors beginFunctionsRestore(kPart2Code): the saved power goes back right away, no check first.
    bool beginRestore() {
        const auto restore = this->snapshot.take_restore(    // also spends the save
            esphome::cn105::changes_power(this->wanted), fakeClockMs);
        if (!restore.restore) return false;
        return this->startRestore(kPart2Code);
    }

    // Mirrors startFunctionsPowerRestore().
    bool startRestore(uint8_t resumeCode) {
        this->resumeCode = resumeCode;
        if (!esphome::cn105::begin_claim(this->gate, functions_claim::restore_power(), fakeClockMs)) return false;
        this->timers.set(kRestoreTimer, kResponseGapMs, [this]() {
            this->restoreWrittenAtMs.push_back(fakeClockMs);   // the power-on settings write
        });
        return true;
    }

    // Mirrors getDataFromResponsePacket().
    bool deliver(uint8_t code) {
        const auto kind = this->gate.complete(BusResponse::DATA, fakeClockMs, code);
        if (!kind.has_value()) return false;
        const bool handled = this->scheduler.process_response(code);
        this->timers.advance(kResponseGapMs);
        return handled;
    }

    // Mirrors handleHeatpumpAck() for the power restore, then finishFunctionsRestore().
    bool ackRestore() {
        const auto kind = this->gate.complete(BusResponse::ACK, fakeClockMs);
        if (!kind.has_value() || *kind != BusRequestKind::FUNCTIONS_RESTORE_POWER) return false;
        this->scheduler.resume_after(this->resumeCode);
        this->timers.advance(kResponseGapMs);
        return true;
    }

    // Mirrors checkBusTimeout() for a lost ack of the power restore.
    bool loseRestoreAck() {
        fakeClockMs += BusGate::kReplyTimeoutMs;
        const auto kind = this->gate.expire(fakeClockMs);
        if (!kind.has_value() || *kind != BusRequestKind::FUNCTIONS_RESTORE_POWER) return false;
        this->scheduler.resume_after(this->resumeCode);
        this->timers.advance(kResponseGapMs);
        return true;
    }

    bool fireTimeoutFor(uint8_t code) { return this->timers.fire(softTimeoutName(code)); }

    bool sent(uint8_t code) const {
        return std::find(this->sentCodes.begin(), this->sentCodes.end(), code) != this->sentCodes.end();
    }

    int countSent(uint8_t code) const {
        return static_cast<int>(std::count(this->sentCodes.begin(), this->sentCodes.end(), code));
    }

    CN105Climate climate;
    esphome::cn105::FunctionsReadSupport reads;
    wantedHeatpumpSettings wanted{};
    bool writePending = false;
    uint8_t resumeCode = 0;
    BusGate gate;
    FunctionsSnapshot snapshot;
    FakeTimers timers;
    heatpumpSettings current{};     // what the last 0x02 reply left behind (power unknown at boot)
    heatpumpSettings reported = settingsWithPower("ON");   // what the next 0x02 reply says
    std::vector<uint8_t> sentCodes;
    std::vector<uint32_t> sentAtMs;
    std::vector<uint8_t> respondedCodes;
    std::vector<uint32_t> restoreWrittenAtMs;
    int terminateCount = 0;
    int abandonCount = 0;
    int retryCount = 0;
    RequestScheduler scheduler;
};

}  // namespace

// --- order: the reads sit right behind the settings read ---

TEST(FunctionsReadsInCycle, RunRightAfterTheSettingsReadThenThePowerRestoreThenTheRestOfTheCycle) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kPart1Code, kPart2Code}))
        << "the rest of the cycle waits for the power restore";
    EXPECT_EQ(h.restoreWrittenAtMs.size(), 1u);

    ASSERT_TRUE(h.ackRestore());                      // its ack resumes the cycle
    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kPart1Code, kPart2Code, kRoomCode}));

    ASSERT_TRUE(h.deliver(kRoomCode));
    EXPECT_EQ(h.terminateCount, 1);
}

TEST(FunctionsReadsInCycle, NoSettingsReadAfterTheFunctionsReads) {
    // the power is read once, right before 0x20; the restore does not need another read
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.ackRestore());
    ASSERT_TRUE(h.deliver(kRoomCode));
    EXPECT_EQ(h.countSent(0x02), 1);
}

TEST(FunctionsReadsInCycle, ReadsAreRegisteredBeforeThePollRequests) {
    // Regardless of the check: 0x20 comes straight after 0x02, 0x03 only after 0x22.
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_EQ(h.sentCodes.back(), kPart1Code);
    ASSERT_TRUE(h.deliver(kPart1Code));
    EXPECT_EQ(h.sentCodes.back(), kPart2Code);
    ASSERT_TRUE(h.deliver(kPart2Code));
    EXPECT_EQ(h.sentCodes.back(), kRoomCode);
}

TEST(FunctionsReadsInCycle, DisabledReadsAreNotSent) {
    FunctionsHarness h(/*functionsEnabled=*/false);
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kRoomCode}));
}

TEST(FunctionsReadsInCycle, WithoutTheRestoreOptionNothingIsSavedOrRestored) {
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    EXPECT_FALSE(h.snapshot.valid());
    ASSERT_TRUE(h.deliver(kPart2Code));
    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kPart1Code, kPart2Code, kRoomCode}))
        << "nothing holds the cycle";
    EXPECT_TRUE(h.restoreWrittenAtMs.empty());
    EXPECT_FALSE(h.scheduler.is_held());
}

TEST(FunctionsReadsInCycle, WithoutTheRestoreOptionTheReadsDoNotWaitForThePower) {
    // the power guard is part of the save: with the option off there is nothing to wait for
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    h.reported.power = nullptr;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kPart1Code}));
}

// --- skipped until the power mode is known ---

TEST(FunctionsReadsInCycle, SkippedWhileThePowerIsUnknown) {
    FunctionsHarness h;
    h.reported.power = nullptr;                       // the 0x02 reply carries no power
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));

    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kRoomCode})) << "reads must be skipped, and the cycle must go on";
    EXPECT_FALSE(h.snapshot.valid());
    ASSERT_TRUE(h.deliver(kRoomCode));
    EXPECT_EQ(h.terminateCount, 1);
}

// --- the reads need the immediately previous settings read (0x02) to have succeeded ---

TEST(FunctionsReadsInCycle, TheSaveIsDroppedWhenASettingsReadGoesOutAndSetByItsReply) {
    FunctionsHarness h;
    h.startCycle();
    EXPECT_FALSE(h.snapshot.valid()) << "0x02 went out, its reply has not arrived";
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_TRUE(h.snapshot.valid());
}

TEST(FunctionsReadsInCycle, SkippedWhenAnOutOfCycleSettingsWriteMadeTheSettingsReadStale) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.gate.complete(BusResponse::DATA, fakeClockMs, 0x02).has_value());
    h.scheduler.process_response(0x02);               // 0x02 succeeded, the gap before 0x20 has not elapsed
    ASSERT_TRUE(h.snapshot.valid());

    h.outOfCycleSettingsWrite();                      // a settings write changed the power in between
    h.timers.advance(kResponseGapMs);

    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kRoomCode})) << "no read on a stale settings read";
    EXPECT_FALSE(h.snapshot.valid());
}

TEST(FunctionsReadsInCycle, PowerRecoveryMakesTheSettingsReadStale) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));               // power recovery starts and spends the save
    EXPECT_FALSE(h.snapshot.valid());
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(h.snapshot));
}

TEST(FunctionsReadsInCycle, EachCycleNeedsItsOwnSettingsRead) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.ackRestore());
    ASSERT_TRUE(h.deliver(kRoomCode));

    h.sentCodes.clear();
    h.startCycle();
    EXPECT_FALSE(h.snapshot.valid()) << "the previous cycle's save must not carry over";
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kPart1Code}));
}

TEST(FunctionsReadsInCycle, ANewSettingsReadDropsTheSaveUntilItsReply) {
    // functions reads disabled: nothing spends the save, so it is still there when the next cycle starts
    FunctionsHarness h(/*functionsEnabled=*/false);
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kRoomCode));
    ASSERT_TRUE(h.snapshot.valid());

    h.startCycle();                                   // the next cycle's 0x02 goes out
    EXPECT_FALSE(h.snapshot.valid()) << "a lost reply must not leave the old save behind";
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_TRUE(h.snapshot.valid());
}

TEST(FunctionsReadsInCycle, ReadsComeBackOnceThePowerIsKnown) {
    FunctionsHarness h;
    h.reported.power = nullptr;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kRoomCode));
    ASSERT_FALSE(h.sent(kPart1Code));

    h.reported = settingsWithPower("ON");
    h.sentCodes.clear();
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kPart1Code}));
}

TEST(FunctionsReadsInCycle, PowerIsLearnedFromTheSettingsReplyOfTheSameCycle) {
    // Nothing is known when the cycle starts: the reads can only follow the 0x02 reply.
    FunctionsHarness h;
    ASSERT_EQ(h.current.power, nullptr);
    h.startCycle();
    EXPECT_FALSE(h.sent(kPart1Code));
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_TRUE(h.sent(kPart1Code));
}

// --- soft timeout on 0x20 / 0x22 ---

TEST(FunctionsReadsInCycle, BothReadsHaveASoftTimeout) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    const auto* timer1 = h.timers.find(softTimeoutName(kPart1Code));
    ASSERT_NE(timer1, nullptr) << "0x20 must not wait for the cycle timeout";
    EXPECT_GT(timer1->delayMs, 0u);
    EXPECT_LE(timer1->delayMs, BusGate::kReplyTimeoutMs);
    EXPECT_EQ(timer1->delayMs, FUNCTIONS_READ_SOFT_TIMEOUT_MS);

    ASSERT_TRUE(h.deliver(kPart1Code));
    const auto* timer2 = h.timers.find(softTimeoutName(kPart2Code));
    ASSERT_NE(timer2, nullptr) << "0x22 must not wait for the cycle timeout";
    EXPECT_GT(timer2->delayMs, 0u);
    EXPECT_LE(timer2->delayMs, BusGate::kReplyTimeoutMs);
}

TEST(FunctionsReadsInCycle, LostPartOneReplyAbortsTheReadAndRestoresThePower) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));

    EXPECT_EQ(h.abandonCount, 1);
    EXPECT_EQ(h.retryCount, 1) << "a failed read is tried again next cycle";
    EXPECT_FALSE(h.sent(kPart2Code)) << "the read is aborted: 0x22 is not sent";
    EXPECT_TRUE(h.scheduler.is_held());

    h.timers.advance(kResponseGapMs);
    EXPECT_EQ(h.restoreWrittenAtMs.size(), 1u) << "0x20 may have switched the unit off: the power goes back on";
    ASSERT_TRUE(h.ackRestore());
    EXPECT_EQ(h.sentCodes, (std::vector<uint8_t>{0x02, kPart1Code, kRoomCode}));
}

TEST(FunctionsReadsInCycle, LostPartOneReplyWithoutTheRestoreOptionJustMovesOn) {
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));

    EXPECT_EQ(h.abandonCount, 1);
    EXPECT_EQ(h.retryCount, 1);
    EXPECT_EQ(h.sentCodes.back(), kPart2Code);
    EXPECT_TRUE(h.restoreWrittenAtMs.empty());
}

TEST(FunctionsReadsInCycle, ReplyAfterTheSoftTimeoutIsIgnored) {
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));        // 0x22 now outstanding

    EXPECT_FALSE(h.deliver(kPart1Code));              // 0x20's late reply: stray
    EXPECT_EQ(h.gate.outstanding_kind(), BusRequestKind::INFO_REQUEST);
    EXPECT_EQ(h.respondedCodes, std::vector<uint8_t>{});
}

TEST(FunctionsReadsInCycle, LostPartTwoReplyRestoresThePower) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.fireTimeoutFor(kPart2Code));

    EXPECT_EQ(h.retryCount, 1);
    h.timers.advance(kResponseGapMs);
    EXPECT_EQ(h.restoreWrittenAtMs.size(), 1u) << "a lost 0x22 reply must not skip the restore";
    ASSERT_TRUE(h.ackRestore());
    EXPECT_EQ(h.sentCodes.back(), kRoomCode);
}

TEST(FunctionsReadsInCycle, AReadGivenUpForGoodIsNotRetried) {
    // three lost replies disable both reads: the last timeout reports `disabled`, so no retry is requested
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    for (int cycle = 0; cycle < 3; ++cycle) {
        h.startCycle();
        ASSERT_TRUE(h.deliver(0x02));
        ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));
        if (cycle < 2) ASSERT_TRUE(h.deliver(kPart2Code));
        ASSERT_TRUE(h.deliver(kRoomCode));
    }
    EXPECT_EQ(h.retryCount, 2);
    EXPECT_EQ(h.countSent(kPart2Code), 2) << "0x22 is given up together with 0x20";
}

// --- the snapshot comes from the 0x02 right before 0x20 ---

TEST(FunctionsReadsInCycle, SnapshotIsTakenFromTheSettingsReplyRightBeforePartOne) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_FALSE(h.snapshot.valid());
    h.reported = settingsWithPower("ON");
    ASSERT_TRUE(h.gate.complete(BusResponse::DATA, fakeClockMs, 0x02).has_value());
    h.scheduler.process_response(0x02);               // reply handled, gap not yet elapsed
    ASSERT_TRUE(h.snapshot.valid()) << "the 0x02 reply is what saves the power";
    EXPECT_STREQ(h.snapshot.saved().power, "ON");
    EXPECT_FALSE(h.sent(kPart1Code));                 // 0x20 has not gone out yet
    h.timers.advance(kResponseGapMs);                 // 0x20 goes out, on that save
    EXPECT_TRUE(h.sent(kPart1Code));
    EXPECT_STREQ(h.snapshot.saved().power, "ON");
}

TEST(FunctionsReadsInCycle, SnapshotHoldsWhatThePrecedingSettingsReplyReported) {
    FunctionsHarness h;
    h.reported = settingsWithPower("ON");
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    h.reported = settingsWithPower("OFF");            // the unit switches off later: the save does not change
    EXPECT_STREQ(h.snapshot.saved().power, "ON");
}

TEST(FunctionsReadsInCycle, EachCycleSavesItsOwnState) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.ackRestore());
    ASSERT_TRUE(h.deliver(kRoomCode));
    ASSERT_FALSE(h.snapshot.valid());                 // spent by the restore
    ASSERT_EQ(h.restoreWrittenAtMs.size(), 1u);

    h.scheduler.disable_request(kPart1Code);          // two plain poll cycles use up the checks
    for (int cycle = 0; cycle < 2; ++cycle) {
        h.startCycle();
        ASSERT_TRUE(h.deliver(0x02));
        ASSERT_TRUE(h.deliver(kRoomCode));
    }
    h.reads.enable(h.scheduler);

    h.reported = settingsWithPower("OFF");            // the user switched it off with the remote
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.snapshot.valid());
    EXPECT_STREQ(h.snapshot.saved().power, "OFF");
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    EXPECT_EQ(h.restoreWrittenAtMs.size(), 1u) << "a unit that was off is not switched on";
    EXPECT_EQ(h.sentCodes.back(), kRoomCode);
}

// --- the power goes back right after the last functions packet ---

TEST(FunctionsReadsInCycle, PowerIsRestoredRightAfterPartTwoIsAnswered) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    h.timers.advance(100);                            // the reply takes 100 ms
    const uint32_t replyMs = fakeClockMs;
    ASSERT_TRUE(h.deliver(kPart2Code));

    ASSERT_EQ(h.restoreWrittenAtMs.size(), 1u);
    EXPECT_EQ(h.restoreWrittenAtMs[0], replyMs + kResponseGapMs) << "no waiting, no check first";
    EXPECT_EQ(h.gate.outstanding_kind(), BusRequestKind::FUNCTIONS_RESTORE_POWER);
}

TEST(FunctionsReadsInCycle, UnitThatWasOffIsNotSwitchedOn) {
    FunctionsHarness h;
    h.reported = settingsWithPower("OFF");
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    EXPECT_TRUE(h.restoreWrittenAtMs.empty());
    EXPECT_FALSE(h.scheduler.is_held());
    EXPECT_EQ(h.sentCodes.back(), kRoomCode);
}

TEST(FunctionsReadsInCycle, LostRestoreAckDoesNotStallTheCycle) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_EQ(h.restoreWrittenAtMs.size(), 1u);

    ASSERT_TRUE(h.loseRestoreAck());                  // checkBusTimeout() reacts to the lost ack
    EXPECT_EQ(h.sentCodes.back(), kRoomCode);
}

TEST(FunctionsReadsInCycle, LateRestoreAckIsIgnored) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.ackRestore());
    const auto sentBefore = h.sentCodes;

    EXPECT_FALSE(h.ackRestore()) << "the restore is one-shot";
    EXPECT_EQ(h.sentCodes, sentBefore);
}

// --- the hold cannot stall the cycle ---

TEST(FunctionsReadsInCycle, RestoreHoldIsBoundedByATimeout) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.scheduler.is_held());

    const auto* timer = h.timers.find("info_hold_timeout");
    ASSERT_NE(timer, nullptr);
    EXPECT_EQ(timer->delayMs, FUNCTIONS_HOLD_TIMEOUT_MS);
}

TEST(FunctionsReadsInCycle, CycleCarriesOnWhenTheRestoreNeverFinishes) {
    // neither the ack nor the bus timeout handler ever runs: only the hold timeout is left
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_EQ(h.sentCodes.back(), kPart2Code);

    h.timers.advance(FUNCTIONS_HOLD_TIMEOUT_MS);
    EXPECT_FALSE(h.scheduler.is_held());
    EXPECT_EQ(h.sentCodes.back(), kRoomCode) << "the cycle must not stall behind a lost restore";

    // the late ack must not fork the cycle
    const auto sentBefore = h.sentCodes;
    h.ackRestore();
    h.timers.advance(1000);
    EXPECT_EQ(h.sentCodes, sentBefore);
}

// --- a user change during a read: only a power change cancels the restore ---

TEST(FunctionsReadsInCycle, UserSetpointChangeBetweenTheReadsKeepsPartTwoAndTheRestore) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    h.userChange(nullptr, nullptr);                   // setpoint, fan or vane
    ASSERT_TRUE(h.deliver(kPart1Code));
    EXPECT_EQ(h.sentCodes.back(), kPart2Code);
    ASSERT_TRUE(h.deliver(kPart2Code));
    EXPECT_EQ(h.restoreWrittenAtMs.size(), 1u);
}

TEST(FunctionsReadsInCycle, UserModeChangeWithoutPowerKeepsTheRestore) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    h.userChange(nullptr, "COOL");
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    EXPECT_EQ(h.restoreWrittenAtMs.size(), 1u);
}

TEST(FunctionsReadsInCycle, UserPowerOffBetweenTheReadsFinishesTheReadWithoutRestoring) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    h.userChange("OFF", nullptr);
    ASSERT_TRUE(h.deliver(kPart1Code));
    EXPECT_EQ(h.sentCodes.back(), kPart2Code) << "the read is not left half done";
    ASSERT_TRUE(h.deliver(kPart2Code));
    EXPECT_TRUE(h.restoreWrittenAtMs.empty());
}

// --- the restore follows the last functions packet actually sent ---

TEST(FunctionsReadsInCycle, RestoresAfterPartOneWhenPartTwoWillNotBeSent) {
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    h.scheduler.disable_request(kPart2Code);
    ASSERT_TRUE(h.deliver(kPart1Code));
    EXPECT_EQ(h.restoreWrittenAtMs.size(), 1u);
    ASSERT_TRUE(h.ackRestore());
    EXPECT_EQ(h.sentCodes.back(), kRoomCode);
}

TEST(FunctionsReadsInCycle, PartTwoFollowsPartOneEvenInsideItsOwnInterval) {
    FunctionsHarness h(true, true, /*intervalMs=*/60000);
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.ackRestore());
    ASSERT_TRUE(h.deliver(kRoomCode));

    h.scheduler.timer_bypass(kPart1Code);             // only 0x20 is due
    h.sentCodes.clear();
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    EXPECT_EQ(h.sentCodes.back(), kPart2Code);
}

// --- giving up on the reads ---

TEST(FunctionsReadsInCycle, SilentPartTwoDisablesBothReads) {
    FunctionsHarness h;
    for (int attempt = 0; attempt < 3; ++attempt) {
        h.reads.enable(h.scheduler);
        h.startCycle();
        ASSERT_TRUE(h.deliver(0x02));
        ASSERT_TRUE(h.deliver(kPart1Code));
        ASSERT_TRUE(h.fireTimeoutFor(kPart2Code));
        h.timers.advance(kResponseGapMs);
        ASSERT_TRUE(h.ackRestore());
        ASSERT_TRUE(h.deliver(kRoomCode));
    }
    EXPECT_TRUE(h.scheduler.is_disabled(kPart1Code)) << "0x20 alone must not be sent";
    EXPECT_TRUE(h.scheduler.is_disabled(kPart2Code));
}

TEST(FunctionsReadsInCycle, SilentUnitGetsThreeAttemptsDespiteTheAutomaticRetry) {
    FunctionsHarness h;
    for (int cycle = 0; cycle < 8; ++cycle) {
        h.reads.enable(h.scheduler);                  // loop() before a retry cycle
        h.startCycle();
        ASSERT_TRUE(h.deliver(0x02));
        if (h.sentCodes.back() == kPart1Code) {
            ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));
            h.timers.advance(kResponseGapMs);
            ASSERT_TRUE(h.ackRestore());
        }
        ASSERT_TRUE(h.deliver(kRoomCode));
    }
    EXPECT_EQ(h.countSent(kPart1Code), 3);
    EXPECT_EQ(h.countSent(kPart2Code), 0);
}

TEST(FunctionsReadsInCycle, TheUserCanAskAgainAfterTheReadsWereGivenUp) {
    FunctionsHarness h;
    h.reads.give_up(h.scheduler);
    h.reads.enable(h.scheduler);
    EXPECT_TRUE(h.scheduler.is_disabled(kPart1Code));
    h.reads.user_request(h.scheduler);
    h.reads.enable(h.scheduler);
    EXPECT_FALSE(h.scheduler.is_disabled(kPart1Code));
    EXPECT_FALSE(h.scheduler.is_disabled(kPart2Code));
}

TEST(FunctionsReadsInCycle, IsGivenUpFollowsTheStateOfTheReads) {
    // PAC passthrough asks before re-reading after the controller changed function settings:
    // enable() would do nothing for reads that were given up
    FunctionsHarness h;
    EXPECT_FALSE(h.reads.is_given_up());
    h.reads.give_up(h.scheduler);
    EXPECT_TRUE(h.reads.is_given_up());
    h.reads.enable(h.scheduler);
    EXPECT_TRUE(h.reads.is_given_up()) << "enable() does not bring them back";
    h.reads.user_request(h.scheduler);
    EXPECT_FALSE(h.reads.is_given_up());
}

TEST(FunctionsReadsInCycle, ThreeFailedAttemptsMakeTheReadsGivenUp) {
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    for (int cycle = 0; cycle < 3; ++cycle) {
        EXPECT_FALSE(h.reads.is_given_up()) << "before attempt " << (cycle + 1);
        h.reads.enable(h.scheduler);
        h.startCycle();
        ASSERT_TRUE(h.deliver(0x02));
        ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));
        if (!h.scheduler.is_disabled(kPart2Code)) ASSERT_TRUE(h.deliver(kPart2Code));
        ASSERT_TRUE(h.deliver(kRoomCode));
    }
    EXPECT_TRUE(h.reads.is_given_up());
}

TEST(FunctionsReadsInCycle, NoReadWhileAWriteIsPending) {
    FunctionsHarness h;
    h.writePending = true;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_EQ(h.sentCodes.back(), kRoomCode);
}

TEST(FunctionsReadsInCycle, NoLonePartTwoWhileAWriteIsPendingWithTheOptionOff) {
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    h.writePending = true;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    EXPECT_EQ(h.sentCodes.back(), kRoomCode);
}

TEST(FunctionsReadsInCycle, AUserRequestGetsThreeAttemptsAgain) {
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    auto failingCycle = [&h]() {
        h.reads.enable(h.scheduler);
        h.startCycle();
        ASSERT_TRUE(h.deliver(0x02));
        ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));
        if (!h.scheduler.is_disabled(kPart2Code)) ASSERT_TRUE(h.deliver(kPart2Code));
        ASSERT_TRUE(h.deliver(kRoomCode));
    };
    for (int i = 0; i < 3; ++i) failingCycle();
    ASSERT_TRUE(h.scheduler.is_disabled(kPart1Code));
    h.reads.user_request(h.scheduler);
    failingCycle();
    EXPECT_FALSE(h.scheduler.is_disabled(kPart1Code));
}

// --- nothing is checked after the restore ---

TEST(FunctionsReadsInCycle, LaterSettingsRepliesAreNeverActedOn) {
    // an IR power-off after the restore must not be undone: the next replies are plain polls
    FunctionsHarness h;
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.ackRestore());
    ASSERT_TRUE(h.deliver(kRoomCode));
    h.scheduler.disable_request(kPart1Code);
    h.scheduler.disable_request(kPart2Code);
    h.reported = settingsWithPower("OFF");
    for (int cycle = 0; cycle < 3; ++cycle) {
        h.startCycle();
        ASSERT_TRUE(h.deliver(0x02));
        EXPECT_FALSE(h.scheduler.is_held());
        ASSERT_TRUE(h.deliver(kRoomCode));
    }
    EXPECT_EQ(h.restoreWrittenAtMs.size(), 1u);
}

// ════════════════════════════════════════════════════════════════
// WRITE retries
// ════════════════════════════════════════════════════════════════

TEST(FunctionsWriteRetry, ThreeAttemptsAPollCycleApart) {
    esphome::cn105::FunctionsWriteRetry retry;
    retry.requested();
    for (int attempt = 1; attempt < 3; ++attempt) {
        EXPECT_TRUE(retry.failed());
        EXPECT_FALSE(retry.may_start()) << "a poll cycle comes first";
        retry.cycle_started();
        EXPECT_TRUE(retry.may_start());
    }
    EXPECT_FALSE(retry.failed());
    EXPECT_TRUE(retry.may_start()) << "the next write is not held back";
}

TEST(FunctionsWriteRetry, ANewRequestGetsAllItsAttempts) {
    esphome::cn105::FunctionsWriteRetry retry;
    EXPECT_TRUE(retry.failed());
    EXPECT_TRUE(retry.failed());
    retry.requested();
    EXPECT_TRUE(retry.failed());
    EXPECT_TRUE(retry.failed());
    EXPECT_FALSE(retry.failed());
}

TEST(FunctionsReadsInCycle, FailedReadAttemptsAreCountedForThePairNotPerRequest) {
    // 0x20 fails, 0x20 gets through but 0x22 fails, 0x20 fails again: three failed attempts, even
    // though neither request failed three times on its own
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    h.reads.enable(h.scheduler);
    h.startCycle();                                          // attempt 1: 0x20 silent
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.deliver(kRoomCode));

    h.reads.enable(h.scheduler);
    h.startCycle();                                          // attempt 2: 0x22 silent
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.fireTimeoutFor(kPart2Code));
    ASSERT_TRUE(h.deliver(kRoomCode));
    ASSERT_FALSE(h.scheduler.is_disabled(kPart1Code));

    h.reads.enable(h.scheduler);
    h.startCycle();                                          // attempt 3: 0x20 silent
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));
    EXPECT_TRUE(h.scheduler.is_disabled(kPart1Code));
    EXPECT_TRUE(h.scheduler.is_disabled(kPart2Code));
}

TEST(FunctionsReadsInCycle, AReadThatGetsThroughClearsTheFailedAttempts) {
    FunctionsHarness h(/*functionsEnabled=*/true, /*restoreOption=*/false);
    for (int i = 0; i < 2; ++i) {
        h.reads.enable(h.scheduler);
        h.startCycle();
        ASSERT_TRUE(h.deliver(0x02));
        ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));
        ASSERT_TRUE(h.deliver(kPart2Code));
        ASSERT_TRUE(h.deliver(kRoomCode));
    }
    h.reads.enable(h.scheduler);
    h.startCycle();                                          // a good read
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.deliver(kPart1Code));
    ASSERT_TRUE(h.deliver(kPart2Code));
    ASSERT_TRUE(h.deliver(kRoomCode));
    h.reads.enable(h.scheduler);
    h.startCycle();
    ASSERT_TRUE(h.deliver(0x02));
    ASSERT_TRUE(h.fireTimeoutFor(kPart1Code));
    EXPECT_FALSE(h.scheduler.is_disabled(kPart1Code)) << "the count started again";
}
