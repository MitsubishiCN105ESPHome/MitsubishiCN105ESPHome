#pragma once
/// functions_restore.h — Save and restore the unit's power around a Functions (ISU) access.
///
/// Reading or writing Function Settings can make some units power themselves off (#784).
/// The access is assumed to have switched the unit off, so there is no check afterwards:
///   1. capture():       every settings reply (0x02) saves the power it reported. The save is the
///                       one the access starts from: the 0x02 right before 0x20, or at the start of a write.
///   2. can_access():    a functions packet (0x20/0x22 read, 0x1F/0x21 write) may go out only while that
///                       save is valid. Anything that may change the power makes it stale (discard()):
///                       sending another 0x02, a settings write, a user change, a link reset.
///   3. take_restore():  right after the last functions packet (or after any failure in the
///                       sequence) says whether the saved power has to be sent back
/// Only the power is restored: the access changes nothing else, and anything changed in the
/// meantime (for example with the IR remote) must be left alone.
///
/// Everything is skipped when the option (restore_state_after_functions) is off: capture()
/// then saves nothing, can_access() always allows, and take_restore() never asks for anything.
///
/// Nothing here depends on ESPHome. Time is passed in and unsigned subtraction keeps
/// every age correct across millis() rollover. CN105Climate stores the snapshot,
/// supplies the clock and applies the returned Restore.

#include <cstdint>
#include <cstring>
#include "cn105_protocol.h"
#include "cn105_types.h"

namespace esphome::cn105 {

/// The settings request the power is read with.
static constexpr uint8_t kFunctionsSettingsCode = 0x02;

class FunctionsSnapshot {
public:
    /// What to send after a functions access: the power state to put back.
    struct Restore {
        bool restore = false;
        const char* power = nullptr;
    };

    void set_enabled(bool enabled) { this->enabled_ = enabled; }
    bool enabled() const { return this->enabled_; }
    /// A power is saved, from a settings read that succeeded and has not been made stale since.
    bool valid() const { return this->valid_; }
    const heatpumpSettings& saved() const { return this->saved_; }

    /// May a functions packet (0x20/0x22 read, 0x1F/0x21 write) be sent? With the option on, only while the
    /// immediately previous settings read succeeded: the power to restore must be the one it reported.
    /// With the option off there is no power logic: always.
    bool can_access() const { return !this->enabled_ || this->valid_; }

    /// The saved power is stale: another 0x02 is on its way, a settings write, a user change or a
    /// link reset may have changed the power since. The next settings reply saves it again.
    void discard() { this->valid_ = false; }

    /// A settings reply (0x02) succeeded: save the power it reported. Called with every one, so the
    /// save always comes from the settings read immediately before the access.
    /// Always replaces what was saved. A reply without power, or the option off, leaves nothing saved.
    /// @return true when a power was saved
    bool capture(const heatpumpSettings& current, uint32_t now_ms) {
        this->discard();
        if (!this->enabled_ || current.power == nullptr) {
            return false;
        }
        this->saved_ = current;
        this->valid_ = true;
        this->saved_ms_ = now_ms;
        return true;
    }

    /// A save that was never restored is dropped after FUNCTIONS_SNAPSHOT_MAX_AGE_MS.
    bool expired(uint32_t now_ms) const {
        return cn105_protocol::is_wanted_settings_expired(this->saved_ms_, now_ms, FUNCTIONS_SNAPSHOT_MAX_AGE_MS);
    }

    /// Consume the save: has the saved power to be sent back now?
    /// One shot: the save is spent whatever the answer, so the next access needs a fresh settings read.
    /// @param user_change_pending  wantedSettings.hasChanged: someone else owns the state
    Restore take_restore(bool user_change_pending, uint32_t now_ms) {
        Restore result;
        if (!this->valid_) {
            return result;
        }
        const bool stale = this->expired(now_ms);
        const char* saved_power = this->saved_.power;  // capture() guarantees non-null power
        this->discard();
        if (stale || user_change_pending) {
            return result;
        }
        if (std::strcmp(saved_power, "ON") != 0) {
            return result;  // it was off: nothing to restore
        }
        result.restore = true;
        result.power = saved_power;
        return result;
    }

private:
    bool enabled_ = false;
    bool valid_ = false;
    uint32_t saved_ms_ = 0;
    heatpumpSettings saved_{};
};

/// An info request is about to be written (the bus is already claimed for it).
/// 0x02 starts a settings read: until its reply arrives, the previous save no longer counts.
inline void before_info_request(FunctionsSnapshot& snapshot, uint8_t code) {
    if (code == kFunctionsSettingsCode) {
        snapshot.discard();
    }
}

}  // namespace esphome::cn105
