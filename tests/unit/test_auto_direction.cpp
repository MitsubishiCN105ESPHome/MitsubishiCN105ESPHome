/// test_auto_direction.cpp — Regression tests for the HEAT_COOL/AUTO hvac_action
/// bug in CN105Climate::updateAction (components/cn105/climateControls.cpp).
///
/// Bug: in HEAT_COOL (hardware AUTO) the action was inferred from the room
/// temperature versus the dual band. With the room at or above the high
/// setpoint and the compressor running, it reported COOLING while the unit's
/// own auto sub mode was AUTO_HEAT and the room was being heated.
/// The fix trusts the unit's reported direction and only falls back to the
/// band inference when the direction is unknown.
#include <gtest/gtest.h>
#include "cn105_protocol.h"

using cn105_protocol::AutoCoolingRun;
using cn105_protocol::AutoDirection;
using cn105_protocol::auto_direction;

TEST(AutoDirectionTest, AutoHeat_IsHeat) {
    EXPECT_EQ(auto_direction("AUTO_HEAT"), AutoDirection::HEAT);
}

TEST(AutoDirectionTest, AutoCool_IsCool) {
    EXPECT_EQ(auto_direction("AUTO_COOL"), AutoDirection::COOL);
}

TEST(AutoDirectionTest, NonDirectionalSubModes_AreUnknown) {
    for (const char* s : {"AUTO_OFF", "AUTO_LEADER", "AUTO_INACTIVE", "AUTO_IDLE", "AUTO_ACTIVE"}) {
        EXPECT_EQ(auto_direction(s), AutoDirection::UNKNOWN) << s;
    }
}

TEST(AutoDirectionTest, Null_IsUnknown) {
    EXPECT_EQ(auto_direction(nullptr), AutoDirection::UNKNOWN);
}

// AutoCoolingRun: an MSZ-AP changes from AUTO_COOL to AUTO_LEADER while it cools, and reports
// AUTO_LEADER again when it restarts. With heating and cooling enabled, one setpoint and the room
// above the target, the band estimate shows that as idle.

namespace {
constexpr float SETPOINT = 21.0f;
constexpr float WARM = 24.0f;  // room above the setpoint
constexpr float COLD = 18.0f;  // room more than 1 C below it

uint32_t now_ms = 0;

// One round of replies in the order of the scheduler: 0x02, 0x06, 0x09. Returns active().
bool round(AutoCoolingRun& run, uint8_t sub_mode, uint8_t auto_sub_mode, bool operating = true, float room = WARM) {
    now_ms += 2300;
    run.on_settings(true, SETPOINT);
    run.on_operating(operating, room, now_ms);
    run.on_sub_modes(sub_mode, auto_sub_mode);
    return run.active();
}
// Two running rounds of AUTO_LEADER: a restart counts from its second 0x09.
bool cools(AutoCoolingRun& run) {
    round(run, 0x00, 0x03);
    return round(run, 0x00, 0x03);
}
AutoCoolingRun cooling() {
    AutoCoolingRun run;
    round(run, 0x00, 0x01);
    round(run, 0x00, 0x03);
    return run;
}
}  // namespace

TEST(AutoCoolingRunTest, CoolThenLeader_IsCooling) {
    AutoCoolingRun run;
    EXPECT_FALSE(round(run, 0x00, 0x01));  // AUTO_COOL itself is handled by auto_direction()
    for (int i = 0; i < 100; i++) EXPECT_TRUE(round(run, 0x00, 0x03));
}

TEST(AutoCoolingRunTest, OnSubModes_ReportsAChangeOnce) {
    AutoCoolingRun run;
    round(run, 0x00, 0x01);
    run.on_operating(true, WARM, now_ms);
    EXPECT_TRUE(run.on_sub_modes(0x00, 0x03));
    run.on_operating(true, WARM, now_ms);
    EXPECT_FALSE(run.on_sub_modes(0x00, 0x03));
    run.on_operating(true, WARM, now_ms);
    EXPECT_TRUE(run.on_sub_modes(0x00, 0x02));
}

TEST(AutoCoolingRunTest, SubModeBit0_IsIgnored) {
    AutoCoolingRun run;
    round(run, 0x01, 0x01);
    EXPECT_TRUE(round(run, 0x01, 0x03));
}

TEST(AutoCoolingRunTest, LeaderAlone_IsNoDirection) {
    AutoCoolingRun run;
    EXPECT_FALSE(cools(run));
}

TEST(AutoCoolingRunTest, CoolWhileNotOperating_StartsNothing) {
    for (bool operated_before : {false, true}) {
        AutoCoolingRun run;
        if (operated_before) round(run, 0x00, 0x01);
        round(run, 0x00, 0x01, false);
        EXPECT_FALSE(cools(run)) << operated_before;
    }
}

TEST(AutoCoolingRunTest, StopAndRestart) {
    AutoCoolingRun run = cooling();
    for (int i = 0; i < 100; i++) EXPECT_FALSE(round(run, 0x00, 0x03, false));
    EXPECT_FALSE(round(run, 0x00, 0x03));  // the first round of a restart
    run.on_settings(true, SETPOINT);
    run.on_operating(true, WARM, now_ms);
    EXPECT_FALSE(run.active());  // until the 0x09 of the second round
    EXPECT_TRUE(run.on_sub_modes(0x00, 0x03));
    EXPECT_TRUE(run.active());
}

TEST(AutoCoolingRunTest, HeatingAfterCooling_IsNotCooling) {
    for (int late : {0, 1, 2, 3, 100}) {  // rounds of the heating run that still say 0x03
        AutoCoolingRun run = cooling();
        round(run, 0x00, 0x03, false, COLD);
        for (int i = 0; i < late; i++) EXPECT_FALSE(round(run, 0x00, 0x03, true, COLD)) << late;
        EXPECT_FALSE(round(run, 0x00, 0x02, true, COLD));
        EXPECT_FALSE(cools(run));
    }
}

TEST(AutoCoolingRunTest, FirstLateLeaderReply_IsNotCoolingInAWarmRoom) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false);
    EXPECT_FALSE(round(run, 0x00, 0x03));
    EXPECT_FALSE(round(run, 0x00, 0x02));
    EXPECT_FALSE(cools(run));
}

// The room passes the setpoint while the unit still heats and says 0x03.
TEST(AutoCoolingRunTest, ColdRestart_StaysOutWhenTheRoomWarmsUp) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false, COLD);
    round(run, 0x00, 0x03, true, COLD);
    for (float room : {20.5f, 21.0f, 21.5f, 24.0f}) EXPECT_FALSE(round(run, 0x00, 0x03, true, room)) << room;
    round(run, 0x00, 0x03, false);
    EXPECT_FALSE(cools(run));
}

TEST(AutoCoolingRunTest, ColdRestartWithoutItsFirstSubModes_IsNotCooling) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false, 20.0f);
    run.on_settings(true, SETPOINT);
    run.on_operating(true, 20.0f, now_ms);  // 0x09 lost
    for (int i = 0; i < 5; i++) EXPECT_FALSE(round(run, 0x00, 0x03, true, 20.5f)) << i;
}

TEST(AutoCoolingRunTest, RestartCoolsUntilOneDegreeBelowTheSetpoint) {
    struct { float room; bool cooling; } cases[] = {
        {21.5f, true}, {21.0f, true}, {20.5f, true}, {20.0f, false}, {19.5f, false}, {NAN, false},
    };
    for (const auto& c : cases) {
        AutoCoolingRun run = cooling();
        round(run, 0x00, 0x03, false, c.room);
        EXPECT_FALSE(round(run, 0x00, 0x03, true, c.room)) << c.room;
        EXPECT_EQ(round(run, 0x00, 0x03, true, c.room), c.cooling) << c.room;
    }
}

TEST(AutoCoolingRunTest, RoomThatDropsAtTheSecondReplyOfARestart_IsNotCooling) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false);
    round(run, 0x00, 0x03);
    EXPECT_FALSE(round(run, 0x00, 0x03, true, COLD));
    EXPECT_FALSE(cools(run));
}

// #768: 0x01 and 0x03 as bits of a unit that heats, here without the heat demand bit in the sub mode.
TEST(AutoCoolingRunTest, StartAtOrBelowTheSetpoint_IsNotCooling) {
    for (float room : {COLD, 20.5f, SETPOINT, NAN}) {
        AutoCoolingRun run;
        EXPECT_FALSE(round(run, 0x00, 0x01, true, room)) << room;
        EXPECT_FALSE(round(run, 0x00, 0x01, true, 21.5f)) << room;  // the room warms up
        EXPECT_FALSE(cools(run)) << room;
        round(run, 0x00, 0x03, false);
        EXPECT_FALSE(cools(run)) << room;
    }
}

TEST(AutoCoolingRunTest, EveryStartDecidesForItself) {
    for (float first : {COLD, WARM}) {
        const float second = first == COLD ? WARM : COLD;
        AutoCoolingRun run;
        round(run, 0x00, 0x01, true, first);
        round(run, 0x00, 0x01, false, first);
        round(run, 0x00, 0x01, true, second);
        EXPECT_EQ(round(run, 0x00, 0x03, true, 21.0f), second == WARM) << first;
    }
}

TEST(AutoCoolingRunTest, StartAboveTheSetpoint_CoolsAtTheSetpoint) {
    AutoCoolingRun run;
    round(run, 0x00, 0x01, true, 21.5f);
    round(run, 0x00, 0x01, true, SETPOINT);
    EXPECT_TRUE(round(run, 0x00, 0x03, true, SETPOINT));
}

// The unit keeps operating while its mode changes to AUTO: only what it reports in AUTO counts.
TEST(AutoCoolingRunTest, RepliesBeforeAuto_DoNotDecide) {
    for (float before : {COLD, WARM}) {
        const float in_auto = before == COLD ? WARM : COLD;
        AutoCoolingRun run;
        for (int i = 0; i < 3; i++) {
            run.on_settings(false, SETPOINT);
            run.on_operating(true, before, now_ms);
            run.on_sub_modes(0x00, 0x00);
        }
        round(run, 0x00, 0x01, true, in_auto);
        EXPECT_EQ(round(run, 0x00, 0x03, true, 20.5f), in_auto == WARM) << before;
    }
}

TEST(AutoCoolingRunTest, FirstKnownSetpointDecides) {
    for (float first : {20.5f, WARM}) {
        AutoCoolingRun run;
        run.on_settings(true, -1.0f);
        run.on_operating(true, WARM, now_ms);
        run.on_sub_modes(0x00, 0x01);
        round(run, 0x00, 0x01, true, first);
        EXPECT_EQ(round(run, 0x00, 0x03, true, SETPOINT), first == WARM) << first;
    }
}

TEST(AutoCoolingRunTest, SetpointOfTheSameRoundDecides) {
    AutoCoolingRun run;
    run.on_settings(true, 28.0f);
    run.on_operating(false, WARM, now_ms);
    run.on_sub_modes(0x00, 0x01);
    round(run, 0x00, 0x01);  // lowered to SETPOINT, and the unit starts
    EXPECT_TRUE(round(run, 0x00, 0x03));
}

TEST(AutoCoolingRunTest, UnknownSetpointAtTheStart_IsNotCooling) {
    for (float unknown : {-1.0f, NAN}) {
        AutoCoolingRun run;
        run.on_settings(true, unknown);
        run.on_operating(true, WARM, now_ms);
        run.on_sub_modes(0x00, 0x01);
        EXPECT_FALSE(cools(run)) << unknown;
    }
}

TEST(AutoCoolingRunTest, ActiveRun_StaysCoolingBelowTheSetpoint) {
    AutoCoolingRun run = cooling();
    EXPECT_TRUE(round(run, 0x00, 0x03, true, COLD));  // the unit has not stopped yet
    EXPECT_FALSE(round(run, 0x00, 0x03, false, COLD));
}

TEST(AutoCoolingRunTest, RoomThatIsColdOnlyWhileStopped_KeepsTheRun) {
    AutoCoolingRun run = cooling();
    for (int i = 0; i < 3; i++) round(run, 0x00, 0x03, false, COLD);
    EXPECT_TRUE(cools(run));
}

// The unit changes to heating after about 15 minutes with the room 1 C below the setpoint.
TEST(AutoCoolingRunTest, TenMinutesColdWhileStopped_EndTheRun) {
    struct { uint32_t cold_ms; float room; bool cooling; } cases[] = {
        {599999, 20.0f, true}, {600000, 20.0f, false}, {3600000, 20.5f, true},
    };
    for (const auto& c : cases) {
        now_ms = 0xFFFC0000;  // the clock wraps during the stop
        AutoCoolingRun run = cooling();
        round(run, 0x00, 0x03, false, c.room);
        const uint32_t start = now_ms;
        while (now_ms - start + 2300 < c.cold_ms) round(run, 0x00, 0x03, false, c.room);
        now_ms = start + c.cold_ms - 2300;
        round(run, 0x00, 0x03, false, c.room);
        round(run, 0x00, 0x03, true, 20.5f);  // a restart at 20.0 would end the run at once
        EXPECT_EQ(round(run, 0x00, 0x03, true, 20.5f), c.cooling) << c.cold_ms << " " << c.room;
    }
}

TEST(AutoCoolingRunTest, WarmOrOperatingReply_RestartsTheTenMinutes) {
    for (bool operating : {false, true}) {
        AutoCoolingRun run = cooling();
        for (int i = 0; i < 200; i++) round(run, 0x00, 0x03, false, 20.0f);  // 200 x 2.3 s
        round(run, 0x00, 0x03, operating, 20.5f);
        for (int i = 0; i < 200; i++) round(run, 0x00, 0x03, false, 20.0f);
        EXPECT_TRUE(cools(run)) << operating;
    }
}

TEST(AutoCoolingRunTest, GapBeforeTheFirstColdReply_DoesNotCount) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false);
    now_ms += 3600000;
    round(run, 0x00, 0x03, false, COLD);
    EXPECT_TRUE(cools(run));
}

// The ten minutes start at the stop, not while the unit still cools.
TEST(AutoCoolingRunTest, LongColdActiveRun_StaysCoolingUntilTheStop) {
    AutoCoolingRun run = cooling();
    for (int i = 0; i < 1600; i++) EXPECT_TRUE(round(run, 0x00, 0x03, true, COLD));
    EXPECT_FALSE(round(run, 0x00, 0x03, false, COLD));
    EXPECT_TRUE(cools(run));
}

TEST(AutoCoolingRunTest, SetpointRaisedAndLoweredWhileStopped_KeepsTheRun) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false);
    for (int i = 0; i < 3; i++) {
        run.on_settings(true, 28.0f);
        run.on_operating(false, WARM, now_ms);
        run.on_sub_modes(0x00, 0x03);
    }
    round(run, 0x00, 0x03, false);
    EXPECT_TRUE(cools(run));
}

TEST(AutoCoolingRunTest, SetpointRaisedBeforeTheRestart_IsNotCooling) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false);
    for (int i = 0; i < 3; i++) {
        run.on_settings(true, 28.0f);
        run.on_operating(true, WARM, now_ms);
        EXPECT_FALSE(run.on_sub_modes(0x00, 0x03));
    }
    EXPECT_FALSE(cools(run));
}

TEST(AutoCoolingRunTest, AnyOtherState_EndsTheRun) {
    const uint8_t others[][2] = {
        {0x00, 0x00}, {0x00, 0x02}, {0x00, 0x43}, {0x00, 0x42},  // auto sub mode, the last one unknown
        {0x02, 0x03}, {0x04, 0x03}, {0x08, 0x03}, {0x10, 0x03},  // defrost, preheat, standby, off
        {0x09, 0x03}, {0x05, 0x03}, {0x04, 0x01}, {0x05, 0x01},  // standby and heat demand in #768, preheat
    };
    for (const auto& o : others) {
        AutoCoolingRun run = cooling();
        ASSERT_TRUE(run.active());
        EXPECT_FALSE(round(run, o[0], o[1])) << int(o[0]) << " " << int(o[1]);
        EXPECT_FALSE(cools(run)) << "resumed after " << int(o[0]) << " " << int(o[1]);
    }
}

TEST(AutoCoolingRunTest, LeavingAuto_EndsTheRun) {
    AutoCoolingRun run = cooling();
    EXPECT_TRUE(run.on_settings(false, SETPOINT));
    EXPECT_FALSE(run.on_settings(false, SETPOINT));
    EXPECT_FALSE(cools(run));
}

TEST(AutoCoolingRunTest, MissingReplies_EndTheRun) {
    for (int missing : {0x06, 0x09, 0}) {  // 0: both
        AutoCoolingRun run = cooling();
        int ended = 0;
        for (int i = 1; i <= 10; i++) {
            if (run.on_settings(true, SETPOINT)) ended = i;
            if (missing == 0x09) run.on_operating(true, WARM, now_ms);
            if (missing == 0x06) run.on_sub_modes(0x00, 0x03);
        }
        EXPECT_EQ(ended, 4) << missing;
        EXPECT_FALSE(cools(run)) << missing;
    }
}

TEST(AutoCoolingRunTest, OneMissingReply_KeepsTheRun) {
    AutoCoolingRun run = cooling();
    run.on_settings(true, SETPOINT);
    run.on_operating(true, WARM, now_ms);  // no 0x09
    EXPECT_TRUE(run.active());
    EXPECT_TRUE(round(run, 0x00, 0x03));
}

TEST(AutoCoolingRunTest, NoNewStatusCannotStartCooling) {
    AutoCoolingRun run;
    round(run, 0x00, 0x00);
    run.on_settings(true, SETPOINT);
    run.on_sub_modes(0x00, 0x01);  // cached operating, no new 0x06
    EXPECT_FALSE(cools(run));
}

TEST(AutoCoolingRunTest, FirstLeaderNeedsNewStatus) {
    AutoCoolingRun run;
    round(run, 0x00, 0x01);
    run.on_settings(true, SETPOINT);
    EXPECT_FALSE(run.on_sub_modes(0x00, 0x03));
    EXPECT_FALSE(run.active());
    EXPECT_TRUE(round(run, 0x00, 0x03));
}

TEST(AutoCoolingRunTest, StopAppliesBeforeSubModes) {
    AutoCoolingRun run = cooling();
    run.on_settings(true, SETPOINT);
    run.on_operating(false, WARM, now_ms);
    EXPECT_FALSE(run.active());
    EXPECT_FALSE(run.on_sub_modes(0x00, 0x03));
}

TEST(AutoCoolingRunTest, ExpiryAndExitForgetCoolingWhileStopped) {
    for (bool leave_auto : {false, true}) {
        AutoCoolingRun run = cooling();
        round(run, 0x00, 0x03, false);
        if (leave_auto) {
            EXPECT_FALSE(run.on_settings(false, SETPOINT));
        } else {
            for (int i = 0; i < 3; ++i) {
                EXPECT_FALSE(run.on_settings(true, SETPOINT));
                run.on_operating(false, WARM, now_ms);
            }
        }
        EXPECT_FALSE(cools(run));
    }
}

TEST(AutoCoolingRunTest, LostSubModesAtStop_StillARestart) {
    AutoCoolingRun run = cooling();
    run.on_settings(true, SETPOINT);
    run.on_operating(false, WARM, now_ms);  // 0x09 lost
    EXPECT_FALSE(round(run, 0x00, 0x03));
    EXPECT_TRUE(round(run, 0x00, 0x03));
}

TEST(AutoCoolingRunTest, LostSubModesAtRestartRecoversOnce) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false);
    run.on_settings(true, SETPOINT);
    run.on_operating(true, WARM, now_ms);  // 0x09 lost
    EXPECT_FALSE(run.active());
    EXPECT_FALSE(round(run, 0x00, 0x03));
    run.on_settings(true, SETPOINT);
    run.on_operating(true, WARM, now_ms);
    EXPECT_FALSE(run.active());
    EXPECT_TRUE(run.on_sub_modes(0x00, 0x03));
    EXPECT_TRUE(run.active());
    run.on_settings(true, SETPOINT);
    run.on_operating(true, WARM, now_ms);
    EXPECT_FALSE(run.on_sub_modes(0x00, 0x03));
}

TEST(AutoCoolingRunTest, Reset_EndsTheRun) {
    AutoCoolingRun run = cooling();
    run.reset();
    EXPECT_FALSE(run.active());
    EXPECT_FALSE(cools(run));
}
