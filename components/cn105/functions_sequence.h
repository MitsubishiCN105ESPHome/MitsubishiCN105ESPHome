#pragma once
/// functions_sequence.h — How a Functions (ISU) access is laid out on the bus.
///
/// Two accesses, both bracketed by the power save/restore of functions_restore.h (only when
/// restore_state_after_functions is on; otherwise there is no save and no restore):
///
///   READ (in the poll cycle):  0x02 -> 0x20 -> 0x22 -> [power restore] -> 0x03 -> ...
///   WRITE (own sequence):      0x02 -> part 1 -> part 2 -> [power restore]
///
/// The power is saved from the settings read (0x02) right before the access. The power restore is a plain
/// power-on settings write sent right after the last functions packet is answered,
/// and also after ANY failure in the sequence (lost reply or ack): the unit is assumed to have been switched
/// off by the access. A failed sequence is tried again on the next cycle. A failed save aborts the sequence.
///
/// Every step follows the bus discipline of bus_gate.h: send packet -> wait for its reply or timeout ->
/// send the next packet, each step claiming the bus in the call that handled the previous reply or timeout.
/// So the restore always finds the bus free: there is no queue and no retry for it.
///
/// Nothing here depends on ESPHome: it is the same code the firmware runs, so the unit tests
/// exercise it directly.

#include <cstdint>
#include <functional>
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

/// canSend guard of EVERY functions packet: reads 0x20/0x22 and writes 0x1F/0x21.
/// With the restore option on, a functions packet goes out only while the power is saved from the
/// immediately previous settings read (0x02), so that the power restored is the real one. That save is
/// made stale by another 0x02, an out-of-cycle settings write, a user change or a link reset (discard()).
/// With the option off there is no power logic: always allowed.
inline bool can_send_functions_packet(const FunctionsSnapshot& snapshot) {
    return snapshot.can_access();
}

// ════════════════════════════════════════════════════════════════
// READ: the functions requests in the poll cycle
// ════════════════════════════════════════════════════════════════

struct FunctionsReadHooks {
    /// Both reads are skipped while this is false. Owner: can_send_functions_packet(snapshot), i.e. the
    /// restore option is off, or the immediately previous settings read (0x02) succeeded.
    std::function<bool(const CN105Climate&)> can_read;
    std::function<void(CN105Climate&)> on_part1;
    std::function<void(CN105Climate&)> on_part2;
    /// After part 2 is answered: return true to hold the cycle while the power is restored.
    std::function<bool(CN105Climate&)> hold_after_part2;
    /// A read got no reply (soft timeout): the sequence failed. Retry it next cycle, and return true
    /// to hold the cycle while the power is restored. `disabled`: the read was just given up for good.
    std::function<bool(CN105Climate&, bool disabled)> on_timeout;
};

/// Register 0x20 and 0x22. Call it right AFTER registering the settings request (0x02):
/// requests are sent in registration order, so the reads start the cycle right behind the
/// settings read whose reply the power is saved from.
inline void register_functions_reads(RequestScheduler& scheduler, bool enabled, uint32_t interval_ms,
                                     const FunctionsReadHooks& hooks) {
    InfoRequest part1("functions1", "Functions Part 1", FUNCTIONS_GET_PART1, 3,
                      FUNCTIONS_READ_SOFT_TIMEOUT_MS, interval_ms, LOG_FUNCTIONS_TAG);
    part1.canSend = hooks.can_read;
    part1.onResponse = hooks.on_part1;
    part1.onTimeout = hooks.on_timeout;
    part1.hold_timeout_ms = FUNCTIONS_HOLD_TIMEOUT_MS;
    scheduler.register_request(part1);

    InfoRequest part2("functions2", "Functions Part 2", FUNCTIONS_GET_PART2, 3,
                      FUNCTIONS_READ_SOFT_TIMEOUT_MS, interval_ms, LOG_FUNCTIONS_TAG);
    part2.canSend = hooks.can_read;
    part2.onResponse = hooks.on_part2;
    part2.holdNext = hooks.hold_after_part2;
    part2.onTimeout = hooks.on_timeout;
    part2.hold_timeout_ms = FUNCTIONS_HOLD_TIMEOUT_MS;
    scheduler.register_request(part2);

    if (!enabled) {
        scheduler.disable_request(FUNCTIONS_GET_PART1);
        scheduler.disable_request(FUNCTIONS_GET_PART2);
    }
}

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
/// The power-on settings write at the end (of a read or a write): answered by an ACK.
inline BusClaim restore_power() {
    return {BusRequestKind::FUNCTIONS_RESTORE_POWER, BusExpectedResponse::ACK, BusGate::kAnyCode};
}

}  // namespace functions_claim

inline bool begin_claim(BusGate& gate, const BusClaim& claim, uint32_t now_ms) {
    return gate.begin(claim.kind, claim.expected, now_ms, BusGate::kReplyTimeoutMs, claim.code);
}

}  // namespace esphome::cn105
