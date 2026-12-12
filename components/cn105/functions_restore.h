#pragma once
/// functions_restore.h — Save and restore the unit's power around a Functions (ISU) access.
///
/// Reading or writing Function Settings can make some units power themselves off (#784).
/// The access is assumed to have switched the unit off:
///   1. capture():       every settings reply (0x02) saves the power it reported. The save is the
///                       one the access starts from: the 0x02 right before 0x20, or at the start of a write.
///   2. can_access():    an access (0x20: a read, or step 2 of a write) may START only while that save is valid.
///                       It is dropped by another 0x02, a settings write, a user change of power,
///                       or a link reset. The later packets of the access (0x22, and for a write 0x1F, 0x21
///                       and the read back) do not check it again.
///   3. take_restore():  right after the last functions packet actually sent (or after any failure in the
///                       sequence) says whether the saved power has to be sent back
/// A user change of power cancels both the restore and the check (cancel_restore()). Other
/// changes (setpoint, fan, vanes) leave them alone.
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

/// Does this pending change say what the power should be? Only then does it override the restore.
/// Anything else (mode alone, setpoint, fan, vanes) leaves it alone. Note that the climate entity sets
/// the power to ON together with every mode except OFF, so those count as a power change here.
inline bool changes_power(const wantedHeatpumpSettings& wanted) {
    return wanted.power != nullptr;
}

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

    /// May a functions access start (0x20 read, 0x1F write)? With the option on, only while the
    /// immediately previous settings read succeeded: the power to restore must be the one it reported.
    /// With the option off there is no power logic: always.
    bool can_access() const { return !this->enabled_ || this->valid_; }

    /// May a read that has started go on to 0x22? Yes once 0x20 went out, whatever happened to the
    /// save since: stopping half way would also lose the restore.
    /// With the option off 0x22 may also go out without 0x20, except while a write is pending: its
    /// reply would overwrite the values to be written.
    bool can_continue_read(bool write_pending) const {
        return this->read_started_ || (!this->enabled_ && !write_pending);
    }

    /// The saved power is stale: another 0x02 is on its way, or a settings write may have changed
    /// the power since. The next settings reply saves it again.
    void discard() { this->valid_ = false; }

    /// The user said what the power should be: nothing saved earlier may be sent over it.
    void cancel_restore() { this->discard(); }

    /// The link was reset: nothing from the old session carries over.
    void reset() {
        this->cancel_restore();
        this->read_started_ = false;
    }

    /// 0x20 is going out.
    void start_read() { this->read_started_ = true; }
    /// A new cycle is starting: no read is under way.
    void end_read() { this->read_started_ = false; }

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
    /// @param user_change_pending  changes_power(wantedSettings): the user owns the power
    Restore take_restore(bool user_change_pending, uint32_t now_ms) {
        Restore result;
        this->read_started_ = false;  // the access is over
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
    bool read_started_ = false;
    uint32_t saved_ms_ = 0;
    heatpumpSettings saved_{};
};

/// An info request is about to be written (the bus is already claimed for it).
/// 0x02 starts a settings read: until its reply arrives, the previous save no longer counts.
/// 0x20 starts a functions read: 0x22 may follow it.
inline void before_info_request(FunctionsSnapshot& snapshot, uint8_t code) {
    if (code == kFunctionsSettingsCode) {
        snapshot.end_read();
        snapshot.discard();
    } else if (code == FUNCTIONS_GET_PART1) {
        snapshot.start_read();
    }
}

}  // namespace esphome::cn105
