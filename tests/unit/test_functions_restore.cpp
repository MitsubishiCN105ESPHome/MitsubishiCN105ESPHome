/// test_functions_restore.cpp — Tests for esphome::cn105::FunctionsSnapshot and the bus claims of
/// the functions write sequence (production code).
/// Deps: functions_restore.h, functions_sequence.h, bus_gate.h, cn105_protocol.h, cn105_types.h
///
/// Reading or writing Function Settings can switch some units off (#784). With
/// restore_state_after_functions on, every settings reply (0x02) saves the power it reported; a
/// functions access may start only while that save is valid (the immediately previous 0x02
/// succeeded and nothing changed the power since); and right after the last functions packet, or
/// after any failure of the sequence, the saved power goes back if it was ON. The access is
/// assumed to have switched the unit off: there is no check first or afterwards.
/// With the option off none of this happens. Time is passed in, so every limit is tested with
/// explicit timestamps.
#include <gtest/gtest.h>
#include <cstdint>
#include <array>
#include <map>
#include <utility>
#include <vector>
#include "functions_restore.h"
#include "functions_sequence.h"
#include "heatpump_profile_protocol.h"

using esphome::cn105::before_info_request;
using esphome::cn105::BusGate;
using esphome::cn105::BusRequestKind;
using esphome::cn105::BusResponse;
using esphome::cn105::FunctionsSnapshot;
namespace claim = esphome::cn105::functions_claim;

namespace {

constexpr uint32_t kStartMs = 10000;
constexpr uint32_t kMaxAgeMs = FUNCTIONS_SNAPSHOT_MAX_AGE_MS;   // a saved power never restored is dropped after this

heatpumpSettings unitOn() {
    heatpumpSettings s{};
    s.power = "ON";
    s.mode = "HEAT";
    s.fan = "2";
    s.vane = "↓";
    s.wideVane = "|";
    s.temperature = 21.5f;
    return s;
}

heatpumpSettings unitOff() {
    heatpumpSettings s = unitOn();
    s.power = "OFF";
    return s;
}

FunctionsSnapshot enabledSnapshot() {
    FunctionsSnapshot snap;
    snap.set_enabled(true);
    return snap;
}

}  // namespace

// ----------------------------------------------------------------------------
// capture(): every settings reply saves the power it reported
// ----------------------------------------------------------------------------

TEST(FunctionsSnapshotCapture, SavesStateWhenEnabled) {
    FunctionsSnapshot snap = enabledSnapshot();
    EXPECT_TRUE(snap.capture(unitOn(), kStartMs));
    EXPECT_TRUE(snap.valid());
    EXPECT_STREQ(snap.saved().power, "ON");
    EXPECT_STREQ(snap.saved().mode, "HEAT");
}

TEST(FunctionsSnapshotCapture, DisabledSavesNothing) {
    FunctionsSnapshot snap;
    snap.set_enabled(false);
    EXPECT_FALSE(snap.capture(unitOn(), kStartMs));
    EXPECT_FALSE(snap.valid());
}

TEST(FunctionsSnapshotCapture, DefaultIsDisabled) {
    FunctionsSnapshot snap;
    EXPECT_FALSE(snap.enabled());
    EXPECT_FALSE(snap.capture(unitOn(), kStartMs));
}

TEST(FunctionsSnapshotCapture, NullPowerSavesNothing) {
    FunctionsSnapshot snap = enabledSnapshot();
    heatpumpSettings noPower = unitOn();
    noPower.power = nullptr;
    EXPECT_FALSE(snap.capture(noPower, kStartMs));
    EXPECT_FALSE(snap.valid());
}

TEST(FunctionsSnapshotCapture, NullModeStillSaves) {
    // Only the power is restored, so a unit that has not reported its mode yet is still covered.
    FunctionsSnapshot snap = enabledSnapshot();
    heatpumpSettings noMode = unitOn();
    noMode.mode = nullptr;
    EXPECT_TRUE(snap.capture(noMode, kStartMs));
}

TEST(FunctionsSnapshotCapture, EachSettingsReplyReplacesTheSave) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    EXPECT_TRUE(snap.capture(unitOff(), kStartMs + 1000));
    EXPECT_STREQ(snap.saved().power, "OFF");
}

TEST(FunctionsSnapshotCapture, ReplyWithoutPowerDropsThePreviousSave) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    heatpumpSettings noPower = unitOn();
    noPower.power = nullptr;
    EXPECT_FALSE(snap.capture(noPower, kStartMs + 1000));
    EXPECT_FALSE(snap.valid());   // a stale ON must not be restored for an access that saved nothing
}

// ----------------------------------------------------------------------------
// take_restore(): the saved power goes back, no check first
// ----------------------------------------------------------------------------

TEST(FunctionsSnapshotRestore, SavedOnIsRestoredWithoutAnyCheck) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    const auto r = snap.take_restore(false, kStartMs + 500);
    ASSERT_TRUE(r.restore);
    EXPECT_STREQ(r.power, "ON");
}

TEST(FunctionsSnapshotRestore, RestoresRightAwayWhateverTheDelay) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    EXPECT_TRUE(snap.take_restore(false, kStartMs).restore);   // immediately after the save
}

TEST(FunctionsSnapshotRestore, SavedOffIsNotSwitchedOn) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOff(), kStartMs));
    const auto r = snap.take_restore(false, kStartMs + 500);
    EXPECT_FALSE(r.restore);
    EXPECT_EQ(r.power, nullptr);
}

TEST(FunctionsSnapshotRestore, OnlyAUnitThatWasOnIsSwitchedBackOn) {
    // restoring means: on only if it was on before the functions packets
    for (const auto& [saved, expectRestore] : {std::pair{unitOn(), true}, std::pair{unitOff(), false}}) {
        FunctionsSnapshot snap = enabledSnapshot();
        ASSERT_TRUE(snap.capture(saved, kStartMs));
        const auto r = snap.take_restore(false, kStartMs + 300);
        EXPECT_EQ(r.restore, expectRestore);
        if (expectRestore) EXPECT_STREQ(r.power, "ON");
    }
}

TEST(FunctionsSnapshotRestore, NothingSavedNothingRestored) {
    FunctionsSnapshot snap = enabledSnapshot();
    EXPECT_FALSE(snap.take_restore(false, kStartMs).restore);
}

TEST(FunctionsSnapshotRestore, OptionOffNeverRestores) {
    FunctionsSnapshot snap;                                    // default: option off
    snap.capture(unitOn(), kStartMs);
    EXPECT_FALSE(snap.take_restore(false, kStartMs + 500).restore);
}

TEST(FunctionsSnapshotRestore, IsOneShot) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    ASSERT_TRUE(snap.take_restore(false, kStartMs + 500).restore);
    EXPECT_FALSE(snap.valid());
    EXPECT_FALSE(snap.take_restore(false, kStartMs + 600).restore);
}

TEST(FunctionsSnapshotRestore, UserPowerOrModeChangeWinsAndSpendsTheSnapshot) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    EXPECT_FALSE(snap.take_restore(/*user_change_pending=*/true, kStartMs + 500).restore);
    EXPECT_FALSE(snap.valid());
}

TEST(FunctionsSnapshotRestore, StaleSnapshotIsDroppedNotRestored) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    EXPECT_FALSE(snap.take_restore(false, kStartMs + kMaxAgeMs + 1).restore);
    EXPECT_FALSE(snap.valid());
}

TEST(FunctionsSnapshotRestore, ExactlyAtTheAgeLimitIsStillRestored) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    EXPECT_TRUE(snap.take_restore(false, kStartMs + kMaxAgeMs).restore);
}

TEST(FunctionsSnapshotRestore, AgeSurvivesMillisRollover) {
    const uint32_t start = UINT32_MAX - 200;
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), start));
    EXPECT_TRUE(snap.take_restore(false, start + 500).restore);   // wrapped, still 500 ms old
    ASSERT_TRUE(snap.capture(unitOn(), start));
    EXPECT_FALSE(snap.take_restore(false, start + kMaxAgeMs + 1).restore);
}

TEST(FunctionsSnapshotRestore, CanBeReusedAfterARestore) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    ASSERT_TRUE(snap.take_restore(false, kStartMs + 500).restore);
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs + 60000));
    EXPECT_TRUE(snap.take_restore(false, kStartMs + 60500).restore);
}

// ----------------------------------------------------------------------------
// The save comes from the 0x02 right before the access, and goes stale when the power may have changed
// ----------------------------------------------------------------------------

TEST(FunctionsSnapshotStale, SendingASettingsReadDropsTheOldSave) {
    // only the reply of THIS 0x02 may save again: a lost reply leaves nothing saved
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    before_info_request(snap, esphome::cn105::kFunctionsSettingsCode);
    EXPECT_FALSE(snap.valid());
}

TEST(FunctionsSnapshotStale, OtherRequestsKeepTheSave) {
    // 0x20 and 0x22 themselves must not drop it: part 2 follows part 1 on the same save
    for (uint8_t code : {uint8_t{0x03}, uint8_t{0x06}, uint8_t{0x09}, uint8_t{FUNCTIONS_GET_PART1},
                         uint8_t{FUNCTIONS_GET_PART2}, uint8_t{0x42}}) {
        FunctionsSnapshot snap = enabledSnapshot();
        ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
        before_info_request(snap, code);
        EXPECT_TRUE(snap.valid()) << "request 0x" << std::hex << int(code);
    }
}

TEST(FunctionsSnapshotStale, TheSavedPowerIsWhatTheSettingsReplyReported) {
    FunctionsSnapshot snap = enabledSnapshot();
    heatpumpSettings current = unitOn();                       // the 0x02 reply just before 0x20
    ASSERT_TRUE(snap.capture(current, kStartMs));
    current = unitOff();                                       // the unit switches itself off during the read
    EXPECT_STREQ(snap.saved().power, "ON");
}

TEST(FunctionsSnapshotStale, ASettingsWriteInBetweenDropsTheSave) {
    // a settings write (out of cycle, or a user change) may change the power: the old save must not
    // be sent back over it
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    snap.discard();                                            // sendWantedSettingsDelegate()
    EXPECT_FALSE(snap.take_restore(false, kStartMs + 500).restore);
}

TEST(FunctionsSnapshotStale, UserPowerOrModeChangeCancelsTheRestore) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    snap.cancel_restore();                                     // finalizeControlIfUpdated()
    EXPECT_FALSE(snap.take_restore(false, kStartMs + 500).restore);
}

TEST(FunctionsSnapshotStale, PowerOffByTheReadIsUndoneRightAfterThePartTwoReply) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));             // 0x02 said ON, 0x20 and 0x22 follow
    const auto r = snap.take_restore(false, kStartMs + 400);   // 0x22 answered
    ASSERT_TRUE(r.restore);
    EXPECT_STREQ(r.power, "ON");
}

// ----------------------------------------------------------------------------
// canSend guard: 0x20/0x22 and 0x1F/0x21 need the immediately previous settings read to have succeeded
// ----------------------------------------------------------------------------

TEST(FunctionsSaveGuard, StartsClosed) {
    FunctionsSnapshot snap = enabledSnapshot();
    EXPECT_FALSE(snap.valid());
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));
}

TEST(FunctionsSaveGuard, ASettingsReplyThatReportedThePowerOpensIt) {
    FunctionsSnapshot snap = enabledSnapshot();
    snap.capture(unitOn(), kStartMs);
    EXPECT_TRUE(esphome::cn105::can_send_functions_packet(snap));
}

TEST(FunctionsSaveGuard, ASettingsReplyWithoutPowerKeepsItClosed) {
    FunctionsSnapshot snap = enabledSnapshot();
    heatpumpSettings noPower = unitOn();
    noPower.power = nullptr;
    snap.capture(noPower, kStartMs);
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));
}

TEST(FunctionsSaveGuard, AReplyWithoutPowerClosesAnEarlierGoodOne) {
    FunctionsSnapshot snap = enabledSnapshot();
    snap.capture(unitOn(), kStartMs);
    heatpumpSettings noPower = unitOn();
    noPower.power = nullptr;
    snap.capture(noPower, kStartMs + 1000);
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));
}

TEST(FunctionsSaveGuard, ASettingsWriteClosesIt) {
    FunctionsSnapshot snap = enabledSnapshot();
    snap.capture(unitOn(), kStartMs);
    snap.discard();
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));
}

TEST(FunctionsSaveGuard, SendingAnotherSettingsReadClosesItUntilItsReply) {
    FunctionsSnapshot snap = enabledSnapshot();
    snap.capture(unitOn(), kStartMs);
    before_info_request(snap, esphome::cn105::kFunctionsSettingsCode);
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));
    snap.capture(unitOn(), kStartMs + 500);                    // its reply
    EXPECT_TRUE(esphome::cn105::can_send_functions_packet(snap));
}

TEST(FunctionsSaveGuard, PowerRecoveryClosesItSoTheNextAccessNeedsAFreshRead) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    ASSERT_TRUE(snap.take_restore(false, kStartMs + 300).restore);   // beginFunctionsRestore()
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));
}

TEST(FunctionsSaveGuard, PartOneKeepsItOpenSoPartTwoIsAllowedToo) {
    FunctionsSnapshot snap = enabledSnapshot();
    snap.capture(unitOn(), kStartMs);
    EXPECT_TRUE(esphome::cn105::can_send_functions_packet(snap));       // 0x20 / part 1 (0x1F)
    EXPECT_TRUE(esphome::cn105::can_send_functions_packet(snap));       // 0x22 / part 2 (0x21)
}

TEST(FunctionsSaveGuard, AWriteBeforePartTwoStopsItAndTheOldPowerIsNotRestored) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    ASSERT_TRUE(esphome::cn105::can_send_functions_packet(snap));       // part 1 went out
    snap.discard();                                            // a settings write got in before part 2
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));      // part 2 must not follow
    EXPECT_FALSE(snap.take_restore(false, kStartMs + 500).restore);     // and the old power must not override the write
}

TEST(FunctionsSaveGuard, OptionOffAlwaysAllows) {
    // no power logic at all with the option off, even if no settings read ever succeeded
    FunctionsSnapshot snap;
    EXPECT_FALSE(snap.valid());
    EXPECT_TRUE(esphome::cn105::can_send_functions_packet(snap));
}

// ----------------------------------------------------------------------------
// The write sequence on the bus
// ----------------------------------------------------------------------------
//
// Each step claims the bus with the claim production uses (functions_sequence.h). The settings
// read that starts the write is a DATA reply for code 0x02; the table reads of steps 2 and 4 are DATA replies
// for 0x20 and 0x22; the two write parts and the final
// power-on write are answered by an ACK. There is no 0x02 read at the end.

namespace {

// Claim a step and complete it with the reply it expects.
void expectStepCompletes(BusGate& gate, const esphome::cn105::BusClaim& step, BusResponse reply,
                         uint16_t code, uint32_t& now, BusRequestKind expectedKind) {
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, step, now));
    now += 200;
    const auto completed = gate.complete(reply, now, code);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, expectedKind);
}

}  // namespace

TEST(FunctionsSetSequence, StartsWithASettingsReadNotAnAck) {
    BusGate gate;
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::save_power(), kStartMs));
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + 100).has_value());
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 100, 0x03).has_value());
    const auto completed = gate.complete(BusResponse::DATA, kStartMs + 200, 0x02);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::FUNCTIONS_SAVE_POWER);
}

TEST(FunctionsSetSequence, PartsAreAckedNotAnsweredWithData) {
    BusGate gate;
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::part1(), kStartMs));
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 100, 0x02).has_value());
    EXPECT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 200).has_value());

    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::part2(), kStartMs + 210));
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 300, 0x02).has_value());
    EXPECT_TRUE(gate.complete(BusResponse::ACK, kStartMs + 400).has_value());
}

TEST(FunctionsSetSequence, EndsWithAPowerOnWriteAckedNotAnotherSettingsRead) {
    BusGate gate;
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::restore_power(), kStartMs));
    // a settings reply would not answer it: no dedicated read at the end of the sequence
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 100, 0x02).has_value());
    const auto completed = gate.complete(BusResponse::ACK, kStartMs + 200);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, BusRequestKind::FUNCTIONS_RESTORE_POWER);
}

TEST(FunctionsSetSequence, FullSequenceSavesRefreshesWritesReadsBackThenRestores) {
    BusGate gate;
    FunctionsSnapshot snap = enabledSnapshot();
    uint32_t now = kStartMs;
    const uint16_t any = BusGate::kAnyCode;

    // 1. settings read: the power is saved from its reply
    expectStepCompletes(gate, claim::save_power(), BusResponse::DATA, 0x02, now, BusRequestKind::FUNCTIONS_SAVE_POWER);
    ASSERT_TRUE(snap.capture(unitOn(), now));

    // 2. refresh the table from the unit (0x20 -> 0x22). 0x20 is the first packet of the access: guarded by the save
    ASSERT_TRUE(esphome::cn105::can_send_functions_packet(snap));
    expectStepCompletes(gate, claim::read_part1(), BusResponse::DATA, FUNCTIONS_GET_PART1, now, BusRequestKind::FUNCTIONS_READ_PART1);
    expectStepCompletes(gate, claim::read_part2(), BusResponse::DATA, FUNCTIONS_GET_PART2, now, BusRequestKind::FUNCTIONS_READ_PART2);

    // 3. write the table (0x1F -> 0x21). The save stays valid all the way: nothing else wrote in between
    ASSERT_TRUE(snap.valid());
    expectStepCompletes(gate, claim::part1(), BusResponse::ACK, any, now, BusRequestKind::SET_FUNCTIONS_PART1);
    expectStepCompletes(gate, claim::part2(), BusResponse::ACK, any, now, BusRequestKind::SET_FUNCTIONS_PART2);

    // 4. read it back (0x20 -> 0x22)
    ASSERT_TRUE(snap.valid());
    expectStepCompletes(gate, claim::read_part1(), BusResponse::DATA, FUNCTIONS_GET_PART1, now, BusRequestKind::FUNCTIONS_READ_PART1);
    expectStepCompletes(gate, claim::read_part2(), BusResponse::DATA, FUNCTIONS_GET_PART2, now, BusRequestKind::FUNCTIONS_READ_PART2);

    // 5. the power goes back, nothing is read first or afterwards
    const auto r = snap.take_restore(false, now);
    ASSERT_TRUE(r.restore);
    EXPECT_STREQ(r.power, "ON");
    expectStepCompletes(gate, claim::restore_power(), BusResponse::ACK, any, now,
                        BusRequestKind::FUNCTIONS_RESTORE_POWER);
    EXPECT_TRUE(gate.is_idle(now));
}

TEST(FunctionsSetSequence, TableReadsAreAnsweredByDataForTheirOwnCode) {
    BusGate gate;
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::read_part1(), kStartMs));
    EXPECT_FALSE(gate.complete(BusResponse::ACK, kStartMs + 100).has_value());
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 100, FUNCTIONS_GET_PART2).has_value());   // 0x22 is not 0x20's reply
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 100, 0x02).has_value());
    const auto first = gate.complete(BusResponse::DATA, kStartMs + 200, FUNCTIONS_GET_PART1);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, BusRequestKind::FUNCTIONS_READ_PART1);

    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::read_part2(), kStartMs + 210));
    EXPECT_FALSE(gate.complete(BusResponse::DATA, kStartMs + 300, FUNCTIONS_GET_PART1).has_value());
    const auto second = gate.complete(BusResponse::DATA, kStartMs + 400, FUNCTIONS_GET_PART2);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(*second, BusRequestKind::FUNCTIONS_READ_PART2);
}

TEST(FunctionsSetSequence, NothingElseUsesTheBusBetweenTheStepsOfTheSequence) {
    // every step holds the bus from the call that handled the previous reply: a poll request, a settings
    // write or a remote temperature cannot take it in the gap before the packet is written
    for (const auto& step : {claim::save_power(), claim::read_part1(), claim::read_part2(), claim::part1(),
                             claim::part2(), claim::restore_power()}) {
        BusGate gate;
        ASSERT_TRUE(esphome::cn105::begin_claim(gate, step, kStartMs));
        EXPECT_FALSE(gate.begin(BusRequestKind::INFO_REQUEST, esphome::cn105::BusExpectedResponse::DATA, kStartMs + 5));
        EXPECT_FALSE(gate.begin(BusRequestKind::SET_SETTINGS, esphome::cn105::BusExpectedResponse::ACK, kStartMs + 5));
        EXPECT_FALSE(gate.begin(BusRequestKind::SET_REMOTE_TEMPERATURE, esphome::cn105::BusExpectedResponse::ACK, kStartMs + 5));
    }
}

TEST(FunctionsSetSequence, NoReplyToTheSaveAbortsBeforeAnythingIsWritten) {
    BusGate gate;
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::save_power(), kStartMs));

    const auto expired = gate.expire(kStartMs + BusGate::kReplyTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::FUNCTIONS_SAVE_POWER);    // production aborts and retries the write
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));   // nothing saved: part 1 must not follow
    EXPECT_FALSE(snap.take_restore(false, kStartMs + BusGate::kReplyTimeoutMs).restore);
}

TEST(FunctionsSetSequence, SaveWithUnknownPowerAbortsTheWrite) {
    FunctionsSnapshot snap = enabledSnapshot();
    heatpumpSettings unknown = unitOn();
    unknown.power = nullptr;
    EXPECT_FALSE(snap.capture(unknown, kStartMs));                // production: abort, try again next cycle
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));
}

TEST(FunctionsSetSequence, LostAckOfPartOneStillRestoresThePower) {
    BusGate gate;
    FunctionsSnapshot snap = enabledSnapshot();
    uint32_t now = kStartMs;
    expectStepCompletes(gate, claim::save_power(), BusResponse::DATA, 0x02, now, BusRequestKind::FUNCTIONS_SAVE_POWER);
    ASSERT_TRUE(snap.capture(unitOn(), now));
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::part1(), now));

    const auto expired = gate.expire(now + BusGate::kReplyTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::SET_FUNCTIONS_PART1);
    const auto r = snap.take_restore(false, now + BusGate::kReplyTimeoutMs);   // the unit may have powered off
    ASSERT_TRUE(r.restore);
    EXPECT_STREQ(r.power, "ON");
}

TEST(FunctionsSetSequence, LostAckOfPartTwoStillRestoresThePower) {
    BusGate gate;
    FunctionsSnapshot snap = enabledSnapshot();
    uint32_t now = kStartMs;
    expectStepCompletes(gate, claim::save_power(), BusResponse::DATA, 0x02, now, BusRequestKind::FUNCTIONS_SAVE_POWER);
    ASSERT_TRUE(snap.capture(unitOn(), now));
    expectStepCompletes(gate, claim::part1(), BusResponse::ACK, BusGate::kAnyCode, now, BusRequestKind::SET_FUNCTIONS_PART1);
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::part2(), now));

    const auto expired = gate.expire(now + BusGate::kReplyTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::SET_FUNCTIONS_PART2);
    EXPECT_TRUE(snap.take_restore(false, now + BusGate::kReplyTimeoutMs).restore);
}

TEST(FunctionsSetSequence, NoReplyToTheFirstTableReadAbortsAndStillRestoresThePower) {
    // step 2 failed: 0x20 may already have switched the unit off
    BusGate gate;
    FunctionsSnapshot snap = enabledSnapshot();
    uint32_t now = kStartMs;
    expectStepCompletes(gate, claim::save_power(), BusResponse::DATA, 0x02, now, BusRequestKind::FUNCTIONS_SAVE_POWER);
    ASSERT_TRUE(snap.capture(unitOn(), now));
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::read_part1(), now));

    const auto expired = gate.expire(now + BusGate::kReplyTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::FUNCTIONS_READ_PART1);
    EXPECT_TRUE(snap.take_restore(false, now + BusGate::kReplyTimeoutMs).restore);
}

TEST(FunctionsSetSequence, NoReplyToTheSecondTableReadAbortsAndStillRestoresThePower) {
    BusGate gate;
    FunctionsSnapshot snap = enabledSnapshot();
    uint32_t now = kStartMs;
    expectStepCompletes(gate, claim::save_power(), BusResponse::DATA, 0x02, now, BusRequestKind::FUNCTIONS_SAVE_POWER);
    ASSERT_TRUE(snap.capture(unitOn(), now));
    expectStepCompletes(gate, claim::read_part1(), BusResponse::DATA, FUNCTIONS_GET_PART1, now, BusRequestKind::FUNCTIONS_READ_PART1);
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::read_part2(), now));

    const auto expired = gate.expire(now + BusGate::kReplyTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::FUNCTIONS_READ_PART2);
    EXPECT_TRUE(snap.take_restore(false, now + BusGate::kReplyTimeoutMs).restore);
}

TEST(FunctionsSetSequence, LostAckOfAWritePartGoesOnToTheReadBackThenRestores) {
    // step 3 failed: skip to step 4. The read back claims the bus in the call that handled the timeout.
    for (const auto& writePart : {claim::part1(), claim::part2()}) {
        BusGate gate;
        FunctionsSnapshot snap = enabledSnapshot();
        uint32_t now = kStartMs;
        expectStepCompletes(gate, claim::save_power(), BusResponse::DATA, 0x02, now, BusRequestKind::FUNCTIONS_SAVE_POWER);
        ASSERT_TRUE(snap.capture(unitOn(), now));
        expectStepCompletes(gate, claim::read_part1(), BusResponse::DATA, FUNCTIONS_GET_PART1, now, BusRequestKind::FUNCTIONS_READ_PART1);
        expectStepCompletes(gate, claim::read_part2(), BusResponse::DATA, FUNCTIONS_GET_PART2, now, BusRequestKind::FUNCTIONS_READ_PART2);
        if (writePart.kind == BusRequestKind::SET_FUNCTIONS_PART2) {
            expectStepCompletes(gate, claim::part1(), BusResponse::ACK, BusGate::kAnyCode, now, BusRequestKind::SET_FUNCTIONS_PART1);
        }
        ASSERT_TRUE(esphome::cn105::begin_claim(gate, writePart, now));

        now += BusGate::kReplyTimeoutMs;
        const auto expired = gate.expire(now);
        ASSERT_TRUE(expired.has_value());
        EXPECT_EQ(*expired, writePart.kind);
        // step 4
        expectStepCompletes(gate, claim::read_part1(), BusResponse::DATA, FUNCTIONS_GET_PART1, now, BusRequestKind::FUNCTIONS_READ_PART1);
        expectStepCompletes(gate, claim::read_part2(), BusResponse::DATA, FUNCTIONS_GET_PART2, now, BusRequestKind::FUNCTIONS_READ_PART2);
        // step 5
        EXPECT_TRUE(snap.take_restore(false, now).restore);
        expectStepCompletes(gate, claim::restore_power(), BusResponse::ACK, BusGate::kAnyCode, now,
                            BusRequestKind::FUNCTIONS_RESTORE_POWER);
    }
}

TEST(FunctionsSetSequence, NoReplyToTheReadBackAbortsAndStillRestoresThePower) {
    // step 4 failed
    BusGate gate;
    FunctionsSnapshot snap = enabledSnapshot();
    uint32_t now = kStartMs;
    expectStepCompletes(gate, claim::save_power(), BusResponse::DATA, 0x02, now, BusRequestKind::FUNCTIONS_SAVE_POWER);
    ASSERT_TRUE(snap.capture(unitOn(), now));
    expectStepCompletes(gate, claim::read_part1(), BusResponse::DATA, FUNCTIONS_GET_PART1, now, BusRequestKind::FUNCTIONS_READ_PART1);
    expectStepCompletes(gate, claim::read_part2(), BusResponse::DATA, FUNCTIONS_GET_PART2, now, BusRequestKind::FUNCTIONS_READ_PART2);
    expectStepCompletes(gate, claim::part1(), BusResponse::ACK, BusGate::kAnyCode, now, BusRequestKind::SET_FUNCTIONS_PART1);
    expectStepCompletes(gate, claim::part2(), BusResponse::ACK, BusGate::kAnyCode, now, BusRequestKind::SET_FUNCTIONS_PART2);
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::read_part1(), now));

    const auto expired = gate.expire(now + BusGate::kReplyTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::FUNCTIONS_READ_PART1);
    EXPECT_TRUE(snap.take_restore(false, now + BusGate::kReplyTimeoutMs).restore);
}

TEST(FunctionsSetSequence, SaveStaysValidThroughTheWholeSequenceAndIsSpentByTheRestore) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    EXPECT_TRUE(snap.valid());                                       // 0x20 .. 0x21 .. 0x22 never touch it
    ASSERT_TRUE(snap.take_restore(false, kStartMs + 3000).restore);
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));   // a retry's step 1 must save again
}

TEST(FunctionsSetSequence, LostAckOfTheRestoreIsTheLastStep) {
    BusGate gate;
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::restore_power(), kStartMs));
    const auto expired = gate.expire(kStartMs + BusGate::kReplyTimeoutMs);
    ASSERT_TRUE(expired.has_value());
    EXPECT_EQ(*expired, BusRequestKind::FUNCTIONS_RESTORE_POWER);   // production gives the bus back, nothing more to do
}

TEST(FunctionsSetSequence, OptionOffSavesAndRestoresNothingWhateverFails) {
    FunctionsSnapshot snap;                                       // option off
    EXPECT_FALSE(snap.capture(unitOn(), kStartMs));
    EXPECT_FALSE(snap.take_restore(false, kStartMs + 500).restore);
}

TEST(FunctionsSetSequence, NothingElseUsesTheBusBetweenTheStepsOfARestore) {
    BusGate gate;
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::restore_power(), kStartMs));
    EXPECT_FALSE(gate.begin(BusRequestKind::INFO_REQUEST, esphome::cn105::BusExpectedResponse::DATA, kStartMs + 100));
    EXPECT_FALSE(gate.begin(BusRequestKind::SET_SETTINGS, esphome::cn105::BusExpectedResponse::ACK, kStartMs + 100));
}

TEST(FunctionsSetSequence, TheRestoreIsAForcedWriteNotAQueuedOne) {
    // The restore claims the bus and writes at once. When the bus is busy it is not retried from a queue:
    // the claim is simply refused, the caller logs it.
    BusGate gate;
    ASSERT_TRUE(esphome::cn105::begin_claim(gate, claim::part2(), kStartMs));
    EXPECT_FALSE(esphome::cn105::begin_claim(gate, claim::restore_power(), kStartMs + 100));
}

// ----------------------------------------------------------------------------
// What counts as a user change, and what a reply really reports
// ----------------------------------------------------------------------------

TEST(FunctionsUserChange, OnlyPowerCounts) {
    wantedHeatpumpSettings wanted{};
    wanted.temperature = 22.0f;
    wanted.fan = "2";
    EXPECT_FALSE(esphome::cn105::changes_power(wanted));
    wanted.mode = "COOL";
    EXPECT_FALSE(esphome::cn105::changes_power(wanted)) << "a mode alone does not say what the power should be";
    wanted.power = "OFF";
    EXPECT_TRUE(esphome::cn105::changes_power(wanted));
}

TEST(FunctionsReportedPower, AnUnknownByteIsNotAPower) {
    uint8_t data[16] = {};
    data[3] = 0x01;
    EXPECT_STREQ(esphome::cn105::HeatPumpProtocol::reported_power(data), "ON");
    data[3] = 0x00;
    EXPECT_STREQ(esphome::cn105::HeatPumpProtocol::reported_power(data), "OFF");
    data[3] = 0x7F;
    EXPECT_EQ(esphome::cn105::HeatPumpProtocol::reported_power(data), nullptr);
}

// ----------------------------------------------------------------------------
// The power restore packet sets the power and nothing else
// ----------------------------------------------------------------------------
//
// writeFunctionsPowerRestore() builds the packet from a wantedSettings that holds only the power.
// resetSettings() keeps the last user vane for later SET packets, so without clearLastUserSettings()
// the restore would also set the vane, overriding a change made with the IR remote in the meantime.

namespace {

struct RestorePacket {
    uint8_t bytes[PACKET_LEN] = {};
    RestorePacket(wantedHeatpumpSettings& wanted) {
        const heatpumpSettings current{};
        esphome::cn105::HeatPumpProtocol::encode_control(bytes, wanted, current, false, false, false, false);
    }
};

// wantedSettings after the user set a vane earlier in the session and that command was sent
wantedHeatpumpSettings wantedAfterAUserVaneChange() {
    wantedHeatpumpSettings wanted{};
    esphome::cn105::HeatPumpProtocol::set_vane_setting(wanted, "\xE2\x86\x93", 1000);   // "↓"
    wanted.resetSettings();   // as after the write: pending change gone, last user vane kept
    return wanted;
}

}  // namespace

TEST(FunctionsPowerRestorePacket, WithoutClearingTheLastUserVaneItWouldSetTheVaneToo) {
    wantedHeatpumpSettings wanted = wantedAfterAUserVaneChange();
    ASSERT_NE(wanted.last_user_vane, nullptr);
    wanted.power = "ON";
    const RestorePacket packet(wanted);
    EXPECT_NE(packet.bytes[6] & CONTROL_PACKET_1[4], 0) << "documents why the restore has to clear it";
}

TEST(FunctionsPowerRestorePacket, SetsOnlyThePower) {
    wantedHeatpumpSettings wanted = wantedAfterAUserVaneChange();
    wanted.clearLastUserSettings();   // what writeFunctionsPowerRestore() does on its local copy
    wanted.power = "ON";
    const RestorePacket packet(wanted);
    EXPECT_EQ(packet.bytes[6], CONTROL_PACKET_1[0]) << "only the power bit may be set";
    EXPECT_EQ(packet.bytes[7], 0);
    EXPECT_EQ(packet.bytes[8], POWER[1]);
    EXPECT_EQ(packet.bytes[12], 0) << "no vane";
}

TEST(FunctionsPowerRestorePacket, TheQueuedWantedSettingsAreNotTouched) {
    // writeFunctionsPowerRestore() works on a copy and puts the original back: a pending user change
    // and the last user vane must both survive for the packets that do want them
    wantedHeatpumpSettings queued = wantedAfterAUserVaneChange();
    queued.fan = "2";
    queued.hasChanged = true;
    const wantedHeatpumpSettings previous = queued;
    {
        wantedHeatpumpSettings working = queued;
        working.resetSettings();
        working.clearLastUserSettings();
        working.power = "ON";
        const RestorePacket packet(working);
        queued = previous;
    }
    EXPECT_STREQ(queued.fan, "2");
    EXPECT_TRUE(queued.hasChanged);
    EXPECT_NE(queued.last_user_vane, nullptr);
}

// ----------------------------------------------------------------------------
// PAC passthrough and the saved power
// ----------------------------------------------------------------------------
//
// In passthrough the ESP reads the controller's 0x02 polls, so the snapshot gets a save. The controller
// may change the power afterwards; entering and leaving passthrough (dropPendingHaCommands) resets the
// snapshot so that save is never restored over the controller's choice.

TEST(FunctionsPassthrough, ASaveSnoopedDuringPassthroughIsNotRestoredAfterwards) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));     // the controller's 0x02, snooped
    snap.reset();                                      // passthrough ends
    EXPECT_FALSE(snap.valid());
    EXPECT_FALSE(esphome::cn105::can_send_functions_packet(snap));
    EXPECT_FALSE(snap.take_restore(false, kStartMs + 500).restore);
}

TEST(FunctionsPassthrough, TheNextAccessAfterPassthroughNeedsAFreshSettingsRead) {
    FunctionsSnapshot snap = enabledSnapshot();
    ASSERT_TRUE(snap.capture(unitOn(), kStartMs));
    snap.reset();
    ASSERT_FALSE(esphome::cn105::can_send_functions_packet(snap));
    ASSERT_TRUE(snap.capture(unitOff(), kStartMs + 5000));      // the cycle's own 0x02, after the controller turned it off
    EXPECT_TRUE(esphome::cn105::can_send_functions_packet(snap));
    EXPECT_FALSE(snap.take_restore(false, kStartMs + 5300).restore);   // it was off: stays off
}

TEST(FunctionsPassthrough, ResetKeepsTheOptionSetting) {
    FunctionsSnapshot snap = enabledSnapshot();
    snap.reset();
    EXPECT_TRUE(snap.enabled());
    FunctionsSnapshot off;
    off.reset();
    EXPECT_FALSE(off.enabled());
    EXPECT_TRUE(esphome::cn105::can_send_functions_packet(off));
}

// ----------------------------------------------------------------------------
// FunctionsEdits
// ----------------------------------------------------------------------------

namespace {

struct FakeFunctions {
    std::vector<std::pair<int, int>> applied;
    std::map<int, int> held;   // what the unit holds, for getValue
    bool setValue(int code, int value) {
        if (code < 101 || code > 128 || value < 1 || value > 3) return false;
        applied.emplace_back(code, value);
        return true;
    }
    int getValue(int code) {
        const auto it = held.find(code);
        return it == held.end() ? 0 : it->second;
    }
};

}  // namespace

TEST(FunctionsEditsApply, PutsEveryEditOnTheTableAndReportsSuccess) {
    esphome::cn105::FunctionsEdits edits;
    edits.add(101, 2);
    edits.add(125, 3);
    FakeFunctions functions;
    EXPECT_TRUE(edits.apply(functions));
    ASSERT_EQ(functions.applied.size(), 2u);
    EXPECT_EQ(functions.applied[0], std::make_pair(101, 2));
    EXPECT_EQ(functions.applied[1], std::make_pair(125, 3));
}

TEST(FunctionsEditsApply, ReportsAnEditTheTableRejectsButStillTriesTheOthers) {
    // reporting a write as done when an edit could not be applied would be wrong
    esphome::cn105::FunctionsEdits edits;
    edits.add(150, 2);      // no such code
    edits.add(101, 2);
    FakeFunctions functions;
    EXPECT_FALSE(edits.apply(functions));
    ASSERT_EQ(functions.applied.size(), 1u);
    EXPECT_EQ(functions.applied[0], std::make_pair(101, 2));
}

TEST(FunctionsEditsApply, NoEditsIsASuccess) {
    esphome::cn105::FunctionsEdits edits;
    FakeFunctions functions;
    EXPECT_TRUE(edits.apply(functions));
    EXPECT_TRUE(functions.applied.empty());
}

// ----------------------------------------------------------------------------
// FunctionsEdits: the read back is compared with what was written
// ----------------------------------------------------------------------------

TEST(FunctionsEditsReadBack, NothingToReportWhenTheUnitHoldsWhatWasWritten) {
    esphome::cn105::FunctionsEdits edits;
    edits.add(101, 2);
    edits.add(125, 3);
    edits.begin_write();
    FakeFunctions functions;
    functions.held = {{101, 2}, {125, 3}};
    int calls = 0;
    EXPECT_EQ(edits.check_read_back(functions, [&](int, int, int) { ++calls; }), 0u);
    EXPECT_EQ(calls, 0);
}

TEST(FunctionsEditsReadBack, ReportsEveryValueTheUnitDoesNotHold) {
    esphome::cn105::FunctionsEdits edits;
    edits.add(101, 2);
    edits.add(125, 3);
    edits.add(127, 1);
    edits.begin_write();
    FakeFunctions functions;
    functions.held = {{101, 1}, {125, 3}};      // 101 was not applied, 127 is gone
    std::vector<std::array<int, 3>> reported;
    const size_t mismatches = edits.check_read_back(
        functions, [&](int code, int written, int read_back) { reported.push_back({code, written, read_back}); });
    EXPECT_EQ(mismatches, 2u);
    ASSERT_EQ(reported.size(), 2u);
    EXPECT_EQ(reported[0], (std::array<int, 3>{101, 2, 1}));
    EXPECT_EQ(reported[1], (std::array<int, 3>{127, 1, 0}));
}

TEST(FunctionsEditsReadBack, EditsMadeAfterTheWriteStartedAreNotChecked) {
    // they were not part of the write: the unit cannot hold them yet
    esphome::cn105::FunctionsEdits edits;
    edits.add(101, 2);
    edits.begin_write();
    edits.add(125, 3);
    FakeFunctions functions;
    functions.held = {{101, 2}};
    EXPECT_EQ(edits.check_read_back(functions, [](int, int, int) {}), 0u);
}

TEST(FunctionsEditsReadBack, NoWriteStartedNothingToCheck) {
    esphome::cn105::FunctionsEdits edits;
    edits.add(101, 2);
    FakeFunctions functions;
    EXPECT_EQ(edits.check_read_back(functions, [](int, int, int) {}), 0u);
}

// ----------------------------------------------------------------------------
// FunctionsWriteRetry::give_up(): a failure that a retry cannot change
// ----------------------------------------------------------------------------

TEST(FunctionsWriteRetryGiveUp, TheWriteDoesNotWaitForARetryAnymore) {
    esphome::cn105::FunctionsWriteRetry retry;
    retry.requested();
    ASSERT_TRUE(retry.failed());        // an ordinary failure: tried again after the next cycle
    EXPECT_FALSE(retry.may_start());
    retry.give_up();
    EXPECT_TRUE(retry.may_start());
}

TEST(FunctionsWriteRetryGiveUp, TheNextRequestGetsAFullSetOfAttempts) {
    esphome::cn105::FunctionsWriteRetry retry;
    retry.requested();
    ASSERT_TRUE(retry.failed());
    retry.give_up();
    retry.requested();
    for (unsigned i = 1; i < FUNCTIONS_MAX_ATTEMPTS; ++i) {
        EXPECT_TRUE(retry.failed()) << "attempt " << i << " of " << FUNCTIONS_MAX_ATTEMPTS;
    }
    EXPECT_FALSE(retry.failed());       // the last one gives up
}
