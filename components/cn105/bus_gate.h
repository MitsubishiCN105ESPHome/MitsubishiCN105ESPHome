#pragma once
/// bus_gate.h — Single-outstanding-request gate for the heat pump UART.
///
/// The heat pump answers one request at a time and its 0x61 acknowledgements carry no
/// identity, so replies can only be matched to requests by order. BusGate records the one
/// request that is waiting for a reply. Every sender must call begin() first and may only
/// write when it returns true. Replies are matched with complete().
///
/// A reply that does not match the outstanding request is stray and must be ignored.
/// The reply timeout is long enough that a request still outstanding after it is assumed
/// lost: late replies are not handled. Measured heat pump replies take 214 to 224 ms against
/// a 2000 ms timeout (500 ms for passthrough forwards).
///
/// BUS DISCIPLINE (read this before changing any sender, sequence or handler)
///
/// Writes are strictly sequential, and every step is:
///
///     claim the bus -> write the packet -> wait for its reply or its timeout -> next packet
///
/// - Who writes: the poll cycle (the RequestScheduler sends one request, then the next one when its
///   reply or soft timeout arrives), or loop() when no cycle is running (pending settings, run states,
///   functions write). loop() only starts a write when `!isCycleRunning() && bus_idle`. The remote
///   temperature is sent at the end of a cycle, or after a cycle timeout. In PAC passthrough the poll
///   cycle and loop() write nothing: the writers are forwardPacFrameToHp() (a controller request, claimed
///   as PASSTHROUGH_FORWARD with the shorter forward timeout) and sendRemoteTemperatureDuringPassthrough()
///   (only while the bus is idle). Passthrough is entered only at a quiet moment (bus idle, no cycle,
///   functions write or power restore in flight) and left only while the bus is idle. The handshake packets are
///   the only writes that do not claim the bus: they run before a session exists.
///   (The scheduler claims for its next request only after RESPONSE_GAP_MS, so the bus is idle during
///   that gap. This is safe only because nothing else writes while a cycle is running.)
/// - A handler that reacts to a reply, a soft timeout or a bus timeout and wants to write next must
///   claim the bus IN THE SAME CALL, before returning to the loop. Nothing else can run in between,
///   so the claim cannot fail. Do not claim from a later callback or timer: the bus is idle in between
///   and something else may take it. Claim first, then wait out the idle gap (RESPONSE_GAP_MS), then
///   write, as the functions sequence does.
/// - A reply that arrives after its request timed out is never handled (complete() returns nothing
///   and the reply is dropped), and a timeout is long enough that no reply to a previous packet is
///   still on its way when the next one is sent. So there is never more than one request in flight.
/// - Consequence: a claim that fails where this sequencing says it cannot (the functions power
///   restore, the next part of a functions write) is a sequencing bug, not a condition to queue and
///   retry later. Log it loudly and fix the sequence.
///
/// Nothing here depends on ESPHome. Time is passed in, and unsigned subtraction keeps
/// every age correct across millis() rollover.

#include <cstdint>
#include <optional>

namespace esphome::cn105 {

enum class BusRequestKind : uint8_t {
    NONE,
    INFO_REQUEST,
    SET_SETTINGS,
    SET_RUN_STATES,
    SET_REMOTE_TEMPERATURE,
    SET_FUNCTIONS_PART1,
    SET_FUNCTIONS_PART2,
    FUNCTIONS_SAVE_POWER,
    FUNCTIONS_READ_PART1,   // 0x20 inside a functions write (not the poll cycle's read)
    FUNCTIONS_READ_PART2,   // 0x22 inside a functions write
    FUNCTIONS_RESTORE_POWER,
    PASSTHROUGH_FORWARD,
};

enum class BusExpectedResponse : uint8_t {
    ACK,
    DATA,
    EITHER,
};

enum class BusResponse : uint8_t {
    ACK,
    DATA,
};

class BusGate {
public:
    static constexpr uint32_t kReplyTimeoutMs = 2000;
    static constexpr uint32_t kForwardedRequestTimeoutMs = 500;
    /// "Any reply of the expected type" (ACKs carry no identity).
    static constexpr uint16_t kAnyCode = UINT16_MAX;

    /// Reply timeout for a request the ESP sends on its own behalf (for example its remote temperature
    /// packet). In passthrough it holds the bus, so the controller's requests are refused while it is
    /// outstanding: it must give up before the controller's retry interval, like a forward does.
    static constexpr uint32_t own_request_timeout_ms(bool passthrough_active) {
        return passthrough_active ? kForwardedRequestTimeoutMs : kReplyTimeoutMs;
    }

    /// Claim the bus for one request.
    /// @param timeout_ms  How long to wait for the reply before treating the request as lost.
    ///                    Passthrough forwards use kForwardedRequestTimeoutMs, which is shorter than
    ///                    the controller's own retry interval (about 650 ms), so a retry after a lost
    ///                    reply finds the bus free instead of being rejected as pipelined.
    /// @return false when another request is still waiting for its reply.
    bool begin(BusRequestKind kind, BusExpectedResponse expected_response, uint32_t now_ms,
               uint32_t timeout_ms = kReplyTimeoutMs, uint16_t expected_code = kAnyCode) {
        if (this->is_outstanding_(now_ms)) {
            return false;
        }
        this->outstanding_kind_ = kind;
        this->expected_response_ = expected_response;
        this->expected_code_ = expected_code;
        this->started_ms_ = now_ms;
        this->timeout_ms_ = timeout_ms;
        return true;
    }

    /// True when no request is waiting. A request past the timeout counts as gone.
    bool is_idle(uint32_t now_ms) const {
        return !this->is_outstanding_(now_ms);
    }

    /// Kind of the request currently recorded, whether or not it has timed out.
    BusRequestKind outstanding_kind() const {
        return this->outstanding_kind_;
    }

    /// Match a reply against the outstanding request and clear it on success.
    /// @return the kind that was completed, or std::nullopt when the reply is stray
    ///         (nothing outstanding, timed out, or the wrong type of reply).
    /// @param code  Code carried by the reply (data[0] of a 0x62 frame), or kAnyCode for ACKs.
    std::optional<BusRequestKind> complete(BusResponse response, uint32_t now_ms, uint16_t code = kAnyCode) {
        if (!this->is_outstanding_(now_ms)) {
            return std::nullopt;
        }
        if (!this->accepts_(response)) {
            return std::nullopt;
        }
        // A reply that names a different request than the one we wait for is stray.
        if (this->expected_code_ != kAnyCode && code != this->expected_code_) {
            return std::nullopt;
        }
        const BusRequestKind completed_kind = this->outstanding_kind_;
        this->clear_();
        return completed_kind;
    }

    /// Collect a request that timed out. Call every loop pass so the owner can react.
    /// @return the kind that timed out, or std::nullopt when nothing did.
    std::optional<BusRequestKind> expire(uint32_t now_ms) {
        if (this->outstanding_kind_ == BusRequestKind::NONE) {
            return std::nullopt;
        }
        if (this->is_outstanding_(now_ms)) {
            return std::nullopt;
        }
        const BusRequestKind expired_kind = this->outstanding_kind_;
        this->clear_();
        return expired_kind;
    }

    /// Forget the outstanding request: soft timeout, disconnect or reconnect.
    void release() {
        this->clear_();
    }

private:
    bool is_outstanding_(uint32_t now_ms) const {
        if (this->outstanding_kind_ == BusRequestKind::NONE) {
            return false;
        }
        const uint32_t age_ms = now_ms - this->started_ms_;
        return age_ms < this->timeout_ms_;
    }

    bool accepts_(BusResponse response) const {
        switch (this->expected_response_) {
        case BusExpectedResponse::ACK:
            return response == BusResponse::ACK;
        case BusExpectedResponse::DATA:
            return response == BusResponse::DATA;
        case BusExpectedResponse::EITHER:
            return true;
        }
        return false;
    }

    void clear_() {
        this->outstanding_kind_ = BusRequestKind::NONE;
    }

    BusRequestKind outstanding_kind_ = BusRequestKind::NONE;
    BusExpectedResponse expected_response_ = BusExpectedResponse::EITHER;
    uint16_t expected_code_ = kAnyCode;
    uint32_t started_ms_ = 0;
    uint32_t timeout_ms_ = kReplyTimeoutMs;
};

}  // namespace esphome::cn105
