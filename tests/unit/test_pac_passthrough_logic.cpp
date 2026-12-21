/// test_pac_passthrough_logic.cpp — Tests for the passthrough decisions that sit in front of the bus:
/// what a SET turns into, when the ESP may enter passthrough, and when Home Assistant's remote
/// temperature is dropped.
/// Deps: cn105_protocol.h (production code)
#include <gtest/gtest.h>
#include "cn105_protocol.h"

using namespace cn105_protocol;

// ════════════════════════════════════════════════════════════════
// pac_passthrough_set_action
// ════════════════════════════════════════════════════════════════

TEST(PacSetAction, OrdinarySetIsForwarded) {
    EXPECT_EQ(pac_passthrough_set_action(false, false, true, true), PacPassthroughSetAction::FORWARD);
}

TEST(PacSetAction, FunctionsSetIsBlockedByDefault) {
    EXPECT_EQ(pac_passthrough_set_action(true, false, true, false), PacPassthroughSetAction::ACK_FUNCTIONS_BLOCKED);
}

TEST(PacSetAction, FunctionsSetIsForwardedWhenNotBlocked) {
    EXPECT_EQ(pac_passthrough_set_action(true, false, false, false), PacPassthroughSetAction::FORWARD);
}

TEST(PacSetAction, TemperatureSetIsOverriddenWhileTheEspTemperatureIsActive) {
    EXPECT_EQ(pac_passthrough_set_action(false, true, true, true), PacPassthroughSetAction::ACK_REMOTE_TEMP_OVERRIDDEN);
}

TEST(PacSetAction, TemperatureSetIsForwardedWhenTheEspTemperatureIsNotActive) {
    EXPECT_EQ(pac_passthrough_set_action(false, true, true, false), PacPassthroughSetAction::FORWARD);
}

TEST(PacSetAction, BlockSettingDoesNotAffectTemperatureSets) {
    EXPECT_EQ(pac_passthrough_set_action(false, true, false, true), PacPassthroughSetAction::ACK_REMOTE_TEMP_OVERRIDDEN);
    EXPECT_EQ(pac_passthrough_set_action(false, true, false, false), PacPassthroughSetAction::FORWARD);
}

// ════════════════════════════════════════════════════════════════
// is_quiet_for_passthrough_entry
// ════════════════════════════════════════════════════════════════

TEST(PassthroughEntry, QuietWhenNothingIsInFlightOrQueued) {
    EXPECT_TRUE(is_quiet_for_passthrough_entry(PassthroughEntryBlockers{}));
}

TEST(PassthroughEntry, EachBlockerAloneBlocksTheEntry) {
    bool PassthroughEntryBlockers::* const fields[] = {
        &PassthroughEntryBlockers::cycle_running,
        &PassthroughEntryBlockers::functions_write_pending,
        &PassthroughEntryBlockers::wanted_settings_pending,
        &PassthroughEntryBlockers::wanted_run_states_pending,
        &PassthroughEntryBlockers::functions_write_in_flight,
        &PassthroughEntryBlockers::functions_restore_pending,
        &PassthroughEntryBlockers::scheduler_held,
        &PassthroughEntryBlockers::bus_busy,
    };
    int index = 0;
    for (auto field : fields) {
        PassthroughEntryBlockers blockers;
        blockers.*field = true;
        EXPECT_FALSE(is_quiet_for_passthrough_entry(blockers)) << "blocker #" << index;
        ++index;
    }
    EXPECT_EQ(index, 8);   // a new blocker must be added to this list
}

TEST(PassthroughEntry, SeveralBlockersStillBlock) {
    PassthroughEntryBlockers blockers;
    blockers.cycle_running = true;
    blockers.bus_busy = true;
    EXPECT_FALSE(is_quiet_for_passthrough_entry(blockers));
}

// ════════════════════════════════════════════════════════════════
// Dropping Home Assistant's remote temperature when it is lost
// ════════════════════════════════════════════════════════════════

TEST(HaLossDropDelay, FiniteTimeoutIsUsedAsIs) {
    EXPECT_EQ(ha_loss_drop_delay_ms(60000), 60000u);
    EXPECT_EQ(ha_loss_drop_delay_ms(0), 0u);
    EXPECT_EQ(ha_loss_drop_delay_ms(300000), 300000u);
}

TEST(HaLossDropDelay, NeverFallsBackToTheDefaultTimeout) {
    EXPECT_EQ(ha_loss_drop_delay_ms(UINT32_MAX), kPacDefaultPassthroughTimeoutMs);
    EXPECT_EQ(kPacDefaultPassthroughTimeoutMs, 60000u);
}

TEST(DropRemoteTemperature, NotWhileHomeAssistantIsAvailable) {
    EXPECT_FALSE(should_drop_remote_temperature_on_ha_loss(true, false, 999999, 60000));
}

TEST(DropRemoteTemperature, OnlyOncePerOutage) {
    EXPECT_FALSE(should_drop_remote_temperature_on_ha_loss(false, true, 999999, 60000));
}

TEST(DropRemoteTemperature, DropsOnceTheTimeoutHasPassed) {
    EXPECT_FALSE(should_drop_remote_temperature_on_ha_loss(false, false, 59999, 60000));
    EXPECT_TRUE(should_drop_remote_temperature_on_ha_loss(false, false, 60000, 60000));
}

TEST(DropRemoteTemperature, ZeroTimeoutDropsImmediately) {
    EXPECT_TRUE(should_drop_remote_temperature_on_ha_loss(false, false, 0, 0));
}

// Regression: `pac_passthrough_timeout: never` used to mean "never drop", so a dead Home Assistant's last
// value stayed active in forced passthrough and the controller's temperature stayed blocked for good.
TEST(DropRemoteTemperature, NeverStillDropsAfterTheDefaultTimeout) {
    EXPECT_FALSE(should_drop_remote_temperature_on_ha_loss(false, false, 59999, UINT32_MAX));
    EXPECT_TRUE(should_drop_remote_temperature_on_ha_loss(false, false, 60000, UINT32_MAX));
    EXPECT_TRUE(should_drop_remote_temperature_on_ha_loss(false, false, 3600000, UINT32_MAX));
}

TEST(DropRemoteTemperature, NeverStillDropsOnlyOnceAndNotWhileAvailable) {
    EXPECT_FALSE(should_drop_remote_temperature_on_ha_loss(false, true, 3600000, UINT32_MAX));
    EXPECT_FALSE(should_drop_remote_temperature_on_ha_loss(true, false, 3600000, UINT32_MAX));
}

TEST(DropRemoteTemperature, NeverDoesNotStartPassthroughByItself) {
    // The same `never` value still disables automatic entry; only the drop delay has a fallback.
    EXPECT_FALSE(should_pac_passthrough_be_active(false, false, false, 3600000, UINT32_MAX, 5000));
    EXPECT_TRUE(should_pac_passthrough_be_active(false, true, false, 3600000, UINT32_MAX, 5000));
}
