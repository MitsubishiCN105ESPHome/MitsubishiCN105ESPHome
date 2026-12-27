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
// One round of replies in the order of the scheduler: 0x02, 0x06, 0x09. Returns active().
bool round(AutoCoolingRun& run, uint8_t sub_mode, uint8_t auto_sub_mode, bool operating = true) {
    run.on_settings(true);
    run.on_operating(operating);
    run.on_sub_modes(sub_mode, auto_sub_mode, operating);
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
    run.on_operating(true);
    EXPECT_TRUE(run.on_sub_modes(0x00, 0x03, true));
    run.on_operating(true);
    EXPECT_FALSE(run.on_sub_modes(0x00, 0x03, true));
    run.on_operating(true);
    EXPECT_TRUE(run.on_sub_modes(0x00, 0x02, true));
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
    AutoCoolingRun run;
    round(run, 0x00, 0x01, false);
    EXPECT_FALSE(cools(run));
}

TEST(AutoCoolingRunTest, StopAndRestart) {
    AutoCoolingRun run = cooling();
    for (int i = 0; i < 100; i++) EXPECT_FALSE(round(run, 0x00, 0x03, false));
    EXPECT_FALSE(round(run, 0x00, 0x03));  // the first round of a restart
    run.on_settings(true);
    run.on_operating(true);
    EXPECT_FALSE(run.active());  // until the 0x09 of the second round
    EXPECT_TRUE(run.on_sub_modes(0x00, 0x03, true));
    EXPECT_TRUE(run.active());
}

TEST(AutoCoolingRunTest, HeatingAfterCooling_IsNotCooling) {
    for (int late : {0, 1}) {  // rounds of the heating run that still say 0x03
        AutoCoolingRun run = cooling();
        round(run, 0x00, 0x03, false);
        for (int i = 0; i < late; i++) EXPECT_FALSE(round(run, 0x00, 0x03));
        EXPECT_FALSE(round(run, 0x00, 0x02));
        EXPECT_FALSE(cools(run));
    }
}

TEST(AutoCoolingRunTest, AnyOtherState_EndsTheRun) {
    const uint8_t others[][2] = {
        {0x00, 0x00}, {0x00, 0x02}, {0x00, 0x43}, {0x00, 0x42},  // auto sub mode, the last one unknown
        {0x02, 0x03}, {0x04, 0x03}, {0x08, 0x03}, {0x10, 0x03},  // defrost, preheat, standby, off
        {0x09, 0x03}, {0x04, 0x01},                              // standby in #768, preheat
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
    EXPECT_TRUE(run.on_settings(false));
    EXPECT_FALSE(run.on_settings(false));
    EXPECT_FALSE(cools(run));
}

TEST(AutoCoolingRunTest, MissingReplies_EndTheRun) {
    for (int missing : {0x06, 0x09, 0}) {  // 0: both
        AutoCoolingRun run = cooling();
        int ended = 0;
        for (int i = 1; i <= 10; i++) {
            if (run.on_settings(true)) ended = i;
            if (missing == 0x09) run.on_operating(true);
            if (missing == 0x06) run.on_sub_modes(0x00, 0x03, true);
        }
        EXPECT_EQ(ended, 4) << missing;
        EXPECT_FALSE(cools(run)) << missing;
    }
}

TEST(AutoCoolingRunTest, OneMissingReply_KeepsTheRun) {
    AutoCoolingRun run = cooling();
    run.on_settings(true);
    run.on_operating(true);  // no 0x09
    EXPECT_TRUE(run.active());
    EXPECT_TRUE(round(run, 0x00, 0x03));
}

TEST(AutoCoolingRunTest, NoNewStatusCannotStartCooling) {
    AutoCoolingRun run;
    round(run, 0x00, 0x00);
    run.on_settings(true);
    run.on_sub_modes(0x00, 0x01, true);  // cached operating, no new 0x06
    EXPECT_FALSE(cools(run));
}

TEST(AutoCoolingRunTest, FirstLeaderNeedsNewStatus) {
    AutoCoolingRun run;
    round(run, 0x00, 0x01);
    run.on_settings(true);
    EXPECT_FALSE(run.on_sub_modes(0x00, 0x03, true));
    EXPECT_FALSE(run.active());
    EXPECT_TRUE(round(run, 0x00, 0x03));
}

TEST(AutoCoolingRunTest, StopAppliesBeforeSubModes) {
    AutoCoolingRun run = cooling();
    run.on_settings(true);
    run.on_operating(false);
    EXPECT_FALSE(run.active());
    EXPECT_FALSE(run.on_sub_modes(0x00, 0x03, false));
}

TEST(AutoCoolingRunTest, ExpiryAndExitForgetCoolingWhileStopped) {
    for (bool leave_auto : {false, true}) {
        AutoCoolingRun run = cooling();
        round(run, 0x00, 0x03, false);
        if (leave_auto) {
            EXPECT_FALSE(run.on_settings(false));
        } else {
            for (int i = 0; i < 3; ++i) {
                EXPECT_FALSE(run.on_settings(true));
                run.on_operating(false);
            }
        }
        EXPECT_FALSE(cools(run));
    }
}

TEST(AutoCoolingRunTest, LostSubModesAtStop_StillARestart) {
    AutoCoolingRun run = cooling();
    run.on_settings(true);
    run.on_operating(false);  // 0x09 lost
    EXPECT_FALSE(round(run, 0x00, 0x03));
    EXPECT_TRUE(round(run, 0x00, 0x03));
}

TEST(AutoCoolingRunTest, LostSubModesAtRestartRecoversOnce) {
    AutoCoolingRun run = cooling();
    round(run, 0x00, 0x03, false);
    run.on_settings(true);
    run.on_operating(true);  // 0x09 lost
    EXPECT_FALSE(run.active());
    EXPECT_FALSE(round(run, 0x00, 0x03));
    run.on_settings(true);
    run.on_operating(true);
    EXPECT_FALSE(run.active());
    EXPECT_TRUE(run.on_sub_modes(0x00, 0x03, true));
    EXPECT_TRUE(run.active());
    run.on_settings(true);
    run.on_operating(true);
    EXPECT_FALSE(run.on_sub_modes(0x00, 0x03, true));
}

TEST(AutoCoolingRunTest, Reset_EndsTheRun) {
    AutoCoolingRun run = cooling();
    run.reset();
    EXPECT_FALSE(run.active());
    EXPECT_FALSE(cools(run));
}
