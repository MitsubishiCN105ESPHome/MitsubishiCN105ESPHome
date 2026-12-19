#pragma once
/// functions_sequence.h — How a Functions (ISU) access is laid out on the bus.
///
/// Two accesses, both bracketed by the power save/restore of functions_restore.h (only when
/// restore_state_after_functions is on; otherwise there is no save and no restore):
///
///   READ (in the poll cycle):  0x02 -> 0x20 -> 0x22 -> [power restore] -> 0x03 -> ...
///   WRITE (own sequence):      0x02 -> 0x20 -> 0x22 -> 0x1F -> 0x21 -> 0x20 -> 0x22 -> [power restore]
///
/// The WRITE sequence, step by step:
///   1. Snapshot the power from a 0x02 reply.                       Fails: abort (nothing was sent to the unit).
///   2. Refresh the in-memory table from the unit (0x20 -> 0x22).   Fails: abort.
///   3. Apply ONLY the codes the user changed, write it (0x1F -> 0x21).  Fails: go on to step 4.
///      An edit the unit's table cannot take (a code it does not hold) can never succeed: give up at once.
///   4. Read the table back (0x20 -> 0x22).                         Fails: abort. A value that does not
///      read back as written is logged as a warning (the write is still a success).
///   5. Restore the power (plain power-on write, not verified).     Fails: nothing, never retried.
/// A failure in steps 1 to 4 counts as one failed attempt: the whole sequence is tried again after the next
/// poll cycle, FUNCTIONS_MAX_ATTEMPTS times in total (a failure that a retry cannot change is given up at
/// once, see FunctionsWriteRetry::give_up()). Once a functions packet has been sent, every path out
/// of the sequence (steps 2, 3, 4 failed or not) still goes through step 5, because the access may have
/// switched the unit off and the retry's step 1 would otherwise save that OFF as the state to restore.
///
/// The power is saved from the settings read (0x02) right before the access. The power restore is a plain
/// power-on settings write sent right after the last functions packet actually sent is answered,
/// and also after ANY failure in the sequence (lost reply or ack): the unit is assumed to have been switched
/// off by the access. Nothing is checked afterwards: the sequence stays tight, so a power change made meanwhile
/// (IR remote) is never overridden.
/// A failed read is retried on the next cycle, a failed write (or save) after the next poll cycle, each
/// FUNCTIONS_MAX_ATTEMPTS times in total (FunctionsReadSupport, FunctionsWriteRetry), then given up.
/// A read or write that was given up is not started again by itself, only by a new user request. A write
/// attempt always runs steps 2 to 4 in full, never half: a failure of either part of step 3 still reads the
/// table back, restores the power and counts as one failed attempt.
///
/// Every step follows the bus discipline of bus_gate.h: send packet -> wait for its reply or timeout ->
/// send the next packet, each step claiming the bus in the call that handled the previous reply or timeout.
/// Nothing else can write between two steps of a write, and the restore always finds the bus free: there
/// is no queue and no retry for it.
///
/// Nothing here depends on ESPHome: it is the same code the firmware runs, so the unit tests
/// exercise it directly.

#include <cstdint>
#include <functional>
#include <utility>
#include <vector>
#include "bus_gate.h"
#include "cn105_types.h"
#include "functions_restore.h"
#include "info_request.h"
#include "request_scheduler.h"

namespace esphome::cn105 {

// A held cycle resumes by itself after FUNCTIONS_HOLD_TIMEOUT_MS. That must be longer than the bus reply
// timeout: a lost ack is then handled by the bus (checkBusTimeout) first, and when the hold does give up,
// the restore's claim has expired, so the cycle's next request can claim the bus. If this were shorter,
// the cycle could write while the restore is still waiting for its ack, breaking the bus discipline.
static_assert(FUNCTIONS_HOLD_TIMEOUT_MS > BusGate::kReplyTimeoutMs,
              "the cycle hold must outlast the bus reply timeout (see bus_gate.h)");

/// canSend guard of the FIRST packet of an access: 0x20 (read, or step 2 of a write).
/// With the restore option on, an access starts only while the power is saved from the immediately
/// previous settings read (0x02), so that the power restored is the real one. That save is made stale by
/// another 0x02, an out-of-cycle settings write, a user change of power, or a link reset.
/// With the option off there is no power logic: always allowed.
inline bool can_send_functions_packet(const FunctionsSnapshot& snapshot) {
    return snapshot.can_access();
}

// ════════════════════════════════════════════════════════════════
// READ: the functions requests in the poll cycle
// ════════════════════════════════════════════════════════════════

/// Whether the functions reads have been given up on (declined, or unanswered too often).
/// 0x20 and 0x22 are always given up together: 0x20 alone would switch the unit off for half an answer.
/// Failed read attempts are counted for the pair, not per request: FUNCTIONS_MAX_ATTEMPTS failed
/// attempts in a row (0x20 or 0x22 unanswered), cleared by a read that got through 0x22.
class FunctionsReadSupport {
public:
    /// A read attempt failed. @return true when the reads have to be given up now
    bool failed() {
        this->attempt_failed_ = true;
        return ++this->failures_ >= FUNCTIONS_MAX_ATTEMPTS;
    }
    /// 0x20 got its reply: a new attempt begins.
    void part1_answered() { this->attempt_failed_ = false; }
    /// 0x22 got its reply. The count restarts only if 0x20 got through as well.
    void succeeded() {
        if (!this->attempt_failed_) {
            this->failures_ = 0;
        }
    }
    void give_up(RequestScheduler& scheduler) {
        this->given_up_ = true;
        scheduler.disable_request(FUNCTIONS_GET_PART1);
        scheduler.disable_request(FUNCTIONS_GET_PART2);
    }
    /// The user asked for a read (get button): try again even after giving up.
    void user_request(RequestScheduler& scheduler) {
        this->given_up_ = false;
        this->failures_ = 0;
        scheduler.reset_failures(FUNCTIONS_GET_PART1);
        scheduler.reset_failures(FUNCTIONS_GET_PART2);
    }
    /// The reads were given up: enable() does nothing until the user asks again.
    bool is_given_up() const { return this->given_up_; }
    /// Before the cycle that serves a read request or a retry: enable both reads, unless given up.
    void enable(RequestScheduler& scheduler) const {
        if (this->given_up_) {
            return;
        }
        for (uint8_t code : {FUNCTIONS_GET_PART1, FUNCTIONS_GET_PART2}) {
            scheduler.enable_request(code);
            scheduler.timer_bypass(code);
        }
    }

private:
    bool given_up_ = false;
    bool attempt_failed_ = false;
    uint8_t failures_ = 0;
};

struct FunctionsReadHooks {
    /// 0x20, and so the whole read, is skipped while this is false. Owner: no write is pending, and
    /// can_send_functions_packet(snapshot).
    std::function<bool(const CN105Climate&)> can_read;
    /// 0x22 is skipped while this is false. Owner: snapshot.can_continue_read(), i.e. 0x20 went out
    /// (or the option is off and no write is pending).
    std::function<bool(const CN105Climate&)> can_continue;
    std::function<void(CN105Climate&)> on_part1;
    std::function<void(CN105Climate&)> on_part2;
    /// After the last read actually sent is answered (0x22, or 0x20 when 0x22 will not follow): return
    /// true to hold the cycle while the power is restored.
    std::function<bool(CN105Climate&)> hold_after_last;
    /// A read got no reply (soft timeout): the sequence failed. Retry it next cycle, and return true
    /// to hold the cycle while the power is restored. `disabled`: the read was just given up for good.
    std::function<bool(CN105Climate&, bool disabled)> on_timeout;
};

/// Register 0x20 and 0x22. Call it right AFTER registering the settings request (0x02):
/// requests are sent in registration order, so the reads start the cycle right behind the
/// settings read whose reply the power is saved from.
/// `scheduler` and `support` are kept by reference: both must outlive the registered requests.
inline void register_functions_reads(RequestScheduler& scheduler, bool enabled, uint32_t interval_ms,
                                     const FunctionsReadHooks& hooks, FunctionsReadSupport& support) {
    const auto on_timeout = [&scheduler, &support, notify = hooks.on_timeout](CN105Climate& self, bool disabled) {
        disabled = support.failed() || disabled;
        if (disabled) {
            support.give_up(scheduler);
        }
        return notify && notify(self, disabled);
    };

    InfoRequest part1("functions1", "Functions Part 1", FUNCTIONS_GET_PART1, 3,
                      FUNCTIONS_READ_SOFT_TIMEOUT_MS, interval_ms, LOG_FUNCTIONS_TAG);
    part1.canSend = hooks.can_read;
    part1.onResponse = [&support, on_part1 = hooks.on_part1](CN105Climate& self) {
        support.part1_answered();
        if (on_part1) on_part1(self);
    };
    part1.holdNext = [&scheduler, hold = hooks.hold_after_last](CN105Climate& self) {
        if (scheduler.is_disabled(FUNCTIONS_GET_PART2)) {
            return hold && hold(self);  // 0x20 was the last packet of this read
        }
        scheduler.timer_bypass(FUNCTIONS_GET_PART2);  // 0x22 follows 0x20, whatever its own interval says
        return false;
    };
    part1.onTimeout = on_timeout;
    part1.hold_timeout_ms = FUNCTIONS_HOLD_TIMEOUT_MS;
    scheduler.register_request(part1);

    InfoRequest part2("functions2", "Functions Part 2", FUNCTIONS_GET_PART2, 3,
                      FUNCTIONS_READ_SOFT_TIMEOUT_MS, interval_ms, LOG_FUNCTIONS_TAG);
    part2.canSend = hooks.can_continue;
    part2.onResponse = [&support, on_part2 = hooks.on_part2](CN105Climate& self) {
        support.succeeded();
        if (on_part2) on_part2(self);
    };
    part2.holdNext = hooks.hold_after_last;
    part2.onTimeout = on_timeout;
    part2.hold_timeout_ms = FUNCTIONS_HOLD_TIMEOUT_MS;
    scheduler.register_request(part2);

    if (!enabled) {
        scheduler.disable_request(FUNCTIONS_GET_PART1);
        scheduler.disable_request(FUNCTIONS_GET_PART2);
    }
}

// ════════════════════════════════════════════════════════════════
// WRITE: values the user changed
// ════════════════════════════════════════════════════════════════

/// The function values the user changed and that are not written yet (or not acknowledged). A read reply
/// overwrites the whole functions buffer with what the unit holds, so these are put back on top of it:
/// without that, a write that is pending or retried would send the old values and report success.
class FunctionsEdits {
public:
    void add(int code, int value) {
        for (auto& edit : this->edits_) {
            if (edit.first == code) {
                edit.second = value;
                return;
            }
        }
        this->edits_.emplace_back(code, value);
    }
    /// Put the edits on top of freshly decoded values. `Functions` needs `bool setValue(int, int)`.
    /// @return false when `setValue` rejects an edit (code or value out of range, or a code the unit's
    ///         table does not hold): such an edit can never be written, and reporting the write as done
    ///         would be wrong. Every edit is still tried.
    template <class Functions>
    bool apply(Functions& functions) const {
        bool all_applied = true;
        for (const auto& edit : this->edits_) {
            if (!functions.setValue(edit.first, edit.second)) {
                all_applied = false;
            }
        }
        return all_applied;
    }
    /// After the read back: compare what the unit holds with the values that were written (the edits
    /// of begin_write(); edits made since were not part of the write).
    /// `Functions` needs `int getValue(int)`. `on_mismatch(code, written, read_back)` is called for every
    /// edit whose value the unit does not hold.
    /// @return how many edits do not match
    template <class Functions, class OnMismatch>
    size_t check_read_back(Functions& functions, OnMismatch&& on_mismatch) const {
        size_t mismatches = 0;
        for (size_t i = 0; i < this->sent_ && i < this->edits_.size(); ++i) {
            const auto& edit = this->edits_[i];
            const int read_back = functions.getValue(edit.first);
            if (read_back != edit.second) {
                on_mismatch(edit.first, edit.second, read_back);
                ++mismatches;
            }
        }
        return mismatches;
    }
    /// A write starts with the edits made so far.
    void begin_write() { this->sent_ = this->edits_.size(); }
    /// The write was acknowledged: its edits are in the unit now. Edits made since stay.
    void write_done() {
        this->edits_.erase(this->edits_.begin(), this->edits_.begin() + this->sent_);
        this->sent_ = 0;
    }
    /// The write was given up: show what the unit holds.
    void clear() {
        this->edits_.clear();
        this->sent_ = 0;
    }
    bool empty() const { return this->edits_.empty(); }

private:
    std::vector<std::pair<int, int>> edits_;
    size_t sent_ = 0;
};

// ════════════════════════════════════════════════════════════════
// WRITE: retries
// ════════════════════════════════════════════════════════════════

/// How often a failed write is tried again. A poll cycle runs between two attempts, so a unit that
/// keeps failing neither gets back to back writes nor stalls the polling.
class FunctionsWriteRetry {
public:
    /// The user asked for a write: a full set of attempts.
    void requested() {
        this->failures_ = 0;
        this->waiting_ = false;
    }
    /// An attempt failed. @return true to try again, false to give the write up
    bool failed() {
        if (++this->failures_ >= FUNCTIONS_MAX_ATTEMPTS) {
            this->requested();
            return false;
        }
        this->waiting_ = true;
        return true;
    }
    void succeeded() { this->requested(); }
    /// A failure that trying again cannot change: no more attempts, the next write is a new request.
    void give_up() { this->requested(); }
    void cycle_started() { this->waiting_ = false; }
    bool may_start() const { return !this->waiting_; }

private:
    uint8_t failures_ = 0;
    bool waiting_ = false;
};

// ════════════════════════════════════════════════════════════════
// WRITE: bus claims of each step
// ════════════════════════════════════════════════════════════════

struct BusClaim {
    BusRequestKind kind;
    BusExpectedResponse expected;
    uint16_t code;
};

namespace functions_claim {

/// 0x02 at the start: the reply is DATA for code 0x02.
inline BusClaim save_power() {
    return {BusRequestKind::FUNCTIONS_SAVE_POWER, BusExpectedResponse::DATA, kFunctionsSettingsCode};
}
inline BusClaim part1() {
    return {BusRequestKind::SET_FUNCTIONS_PART1, BusExpectedResponse::ACK, BusGate::kAnyCode};
}
inline BusClaim part2() {
    return {BusRequestKind::SET_FUNCTIONS_PART2, BusExpectedResponse::ACK, BusGate::kAnyCode};
}
/// 0x20 / 0x22 inside a write (steps 2 and 4): the reply is DATA for that code.
inline BusClaim read_part1() {
    return {BusRequestKind::FUNCTIONS_READ_PART1, BusExpectedResponse::DATA, FUNCTIONS_GET_PART1};
}
inline BusClaim read_part2() {
    return {BusRequestKind::FUNCTIONS_READ_PART2, BusExpectedResponse::DATA, FUNCTIONS_GET_PART2};
}
/// The power-on settings write at the end (of a read or a write): answered by an ACK.
inline BusClaim restore_power() {
    return {BusRequestKind::FUNCTIONS_RESTORE_POWER, BusExpectedResponse::ACK, BusGate::kAnyCode};
}

}  // namespace functions_claim

inline bool begin_claim(BusGate& gate, const BusClaim& claim, uint32_t now_ms) {
    return gate.begin(claim.kind, claim.expected, now_ms, BusGate::kReplyTimeoutMs, claim.code);
}

}  // namespace esphome::cn105
