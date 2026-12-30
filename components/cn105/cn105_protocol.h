/// cn105_protocol.h — Pure protocol functions for the Mitsubishi CN105 UART protocol.
/// Role: Decoupled, testable logic for checksum, temperature encoding/decoding, and byte-map lookups.
/// Deps: <cstdint>, <cmath>, <cstring>, <optional> (no ESPHome dependency)
#pragma once

#include <algorithm>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <optional>

namespace cn105_protocol {

// ════════════════════════════════════════════════════════════════
// Checksum
// ════════════════════════════════════════════════════════════════

/// Compute the CN105 packet checksum.
/// The checksum is: (0xFC - sum_of_all_bytes) & 0xFF.
/// @param bytes  Pointer to the full packet (header + payload), excluding the checksum byte itself.
/// @param len    Number of bytes to sum (packet length minus the final checksum byte).
/// @return       The expected checksum byte.
inline uint8_t checksum(const uint8_t* bytes, int len) {
    uint8_t sum = 0;
    for (int i = 0; i < len; i++) {
        sum += bytes[i];
    }
    return (0xfc - sum) & 0xff;
}

// ════════════════════════════════════════════════════════════════
// PAC UART
// ════════════════════════════════════════════════════════════════

/// Build a complete CN105 frame: FC cmd 01 30 len payload... checksum.
/// @return total frame size (len + 6). `frame_buffer` must hold at least len + 6 bytes.
inline int build_frame(uint8_t cmd, uint8_t profile, const uint8_t* payload, uint8_t len, uint8_t* frame_buffer) {
    frame_buffer[0] = 0xFC;
    frame_buffer[1] = cmd;
    frame_buffer[2] = 0x01;
    frame_buffer[3] = profile;
    frame_buffer[4] = len;
    if (len > 0 && payload != nullptr) {
        std::memcpy(&frame_buffer[5], payload, len);
    }
    frame_buffer[5 + len] = checksum(frame_buffer, 5 + len);
    return len + 6;
}

// ════════════════════════════════════════════════════════════════
// Temperature decoding / encoding
// ════════════════════════════════════════════════════════════════

/// Decode a temperature from the two encoding variants used by the CN105 protocol.
///
/// Encoding B (half-degree precision):
///   When enc_b != 0, temperature = (enc_b - 128) / 2.0  (range: 10.0..31.5°C typically)
///
/// Encoding A (integer precision, legacy):
///   When enc_b == 0, temperature = enc_a + offset  (offset is typically 10 for room temp)
///
/// This function unifies both branches into a single call, eliminating the need
/// for callers to manually check which encoding variant is in use.
///
/// @param enc_a   Encoding A raw byte (e.g., data[3] for room temp, data[5] for settings)
/// @param enc_b   Encoding B raw byte (e.g., data[6] for room temp, data[11] for settings)
/// @param offset  Additive offset for encoding A (10 for room temp, use TEMP_MAP for settings)
/// @return        Decoded temperature in °C as a float.
inline float decode_temperature(uint8_t enc_a, uint8_t enc_b, int offset = 10) {
    if (enc_b != 0) {
        return static_cast<float>(enc_b - 128) / 2.0f;
    }
    return static_cast<float>(enc_a) + static_cast<float>(offset);
}

/// Encode a target temperature into the encoding B format (half-degree precision).
/// Formula: byte = round(temp * 2) + 128
///
/// @param temperature  Target temperature in °C.
/// @return             The encoded byte value for encoding B.
inline uint8_t encode_temperature_b(float temperature) {
    return static_cast<uint8_t>(std::round(temperature * 2.0f) + 128);
}

/// Encode a remote temperature into the two-byte format used by SET remote temp packets.
/// Byte 1 (encoding A legacy): round(temp * 2) - legacy_offset (17 by default; some units need 16)
/// Byte 2 (encoding B):        round(temp * 2) + 128
///
/// @param temperature  Remote temperature in °C.
/// @param[out] enc_a   Output: encoding A byte for the remote temp packet.
/// @param[out] enc_b   Output: encoding B byte for the remote temp packet.
/// @param legacy_offset Value subtracted from round(temp * 2) in the legacy byte (default 17).
inline void encode_remote_temperature(float temperature, uint8_t& enc_a, uint8_t& enc_b,
                                      int legacy_offset = 17) {
    float rounded = std::round(temperature * 2.0f);
    // Clamp each byte to 0..255 before the cast: a float outside that range cast to uint8_t is
    // undefined (70°C sent 12 = -58°C in encoding B). The legacy byte bottoms out at
    // legacy_offset / 2 (8.5°C), encoding B tops out at 63.5°C; the other byte keeps its value.
    enc_a = static_cast<uint8_t>(std::clamp(rounded - static_cast<float>(legacy_offset), 0.0f, 255.0f));
    enc_b = static_cast<uint8_t>(std::clamp(rounded + 128, 0.0f, 255.0f));
}

/// Decode an MSZ-A24NA setpoint byte (data[5]) into °C.
/// The A24NA uses the low nibble as the integer part and bit 4 as a +0.5 °C indicator:
///   temperature = 31.0 - (byte & 0x0F) + 0.5 * ((byte >> 4) & 0x01)
inline float decode_msz_a24na_setpoint(uint8_t byte) {
    return 31.0f - static_cast<float>(byte & 0x0F)
           + 0.5f * static_cast<float>((byte >> 4) & 0x01);
}

/// Encode a target setpoint temperature (16.0 .. 31.0 °C, 0.5 steps) into the MSZ-A24NA byte format.
inline uint8_t encode_msz_a24na_setpoint(float temperature) {
    float clamped = std::clamp(temperature, 16.0f, 31.0f);
    int half_steps = static_cast<int>(std::round((clamped - 16.0f) * 2.0f));
    uint8_t low = static_cast<uint8_t>(15 - (half_steps / 2));
    uint8_t high = static_cast<uint8_t>((half_steps % 2) << 4);
    return high | low;
}

// ════════════════════════════════════════════════════════════════
// Byte-map lookups — fallback variant (legacy compatibility)
// ════════════════════════════════════════════════════════════════

/// Look up a mapped value from a parallel byte-map / value-map pair.
/// Scans the byteMap for a matching byteValue and returns the corresponding entry in valuesMap.
/// Returns valuesMap[0] if no match is found (safe fallback for protocol continuity).
///
/// @tparam T         Value type (typically const char* or int).
/// @param valuesMap  Array of mapped values.
/// @param byteMap    Array of protocol byte codes (same length as valuesMap).
/// @param len        Number of entries in both arrays.
/// @param byteValue  The raw protocol byte to look up.
/// @return           The corresponding value, or valuesMap[0] if not found.
template <typename T>
inline T lookup_value(const T valuesMap[], const uint8_t byteMap[], int len, uint8_t byteValue) {
    for (int i = 0; i < len; i++) {
        if (byteMap[i] == byteValue) {
            return valuesMap[i];
        }
    }
    return valuesMap[0];
}

/// Look up the index of a value in a value-map.
/// Returns the index (usable as an offset into the parallel byte-map), or -1 if not found.
///
/// @param valuesMap   Array of mapped values (int variant).
/// @param len         Number of entries.
/// @param lookupValue The value to search for.
/// @return            Index of the match, or -1 if not found.
inline int lookup_index(const int valuesMap[], int len, int lookupValue) {
    for (int i = 0; i < len; i++) {
        if (valuesMap[i] == lookupValue) {
            return i;
        }
    }
    return -1;
}

/// Look up the index of a string value in a value-map (case-insensitive).
///
/// @param valuesMap   Array of mapped string values.
/// @param len         Number of entries.
/// @param lookupValue The string to search for.
/// @return            Index of the match, or -1 if not found.
inline int lookup_index(const char* valuesMap[], int len, const char* lookupValue) {
    for (int i = 0; i < len; i++) {
        if (strcasecmp(valuesMap[i], lookupValue) == 0) {
            return i;
        }
    }
    return -1;
}

// ════════════════════════════════════════════════════════════════
// Byte-map lookups — std::optional variant (graceful degradation)
// ════════════════════════════════════════════════════════════════

/// Look up a mapped value, returning std::nullopt on miss.
/// Unlike lookup_value(), this does NOT silently fall back to index 0.
/// Callers can decide how to handle unknown bytes (keep previous value, log, etc.).
///
/// @tparam T         Value type (typically const char* or int).
/// @param valuesMap  Array of mapped values.
/// @param byteMap    Array of protocol byte codes (same length as valuesMap).
/// @param len        Number of entries in both arrays.
/// @param byteValue  The raw protocol byte to look up.
/// @return           The corresponding value, or std::nullopt if not found.
template <typename T>
inline std::optional<T> lookup_value_opt(const T valuesMap[], const uint8_t byteMap[], int len, uint8_t byteValue) {
    for (int i = 0; i < len; i++) {
        if (byteMap[i] == byteValue) {
            return valuesMap[i];
        }
    }
    return std::nullopt;
}

/// Look up the index of a value in a value-map, returning std::nullopt on miss.
///
/// @param valuesMap   Array of mapped values (int variant).
/// @param len         Number of entries.
/// @param lookupValue The value to search for.
/// @return            Index of the match, or std::nullopt if not found.
inline std::optional<int> lookup_index_opt(const int valuesMap[], int len, int lookupValue) {
    for (int i = 0; i < len; i++) {
        if (valuesMap[i] == lookupValue) {
            return i;
        }
    }
    return std::nullopt;
}

/// Look up the index of a string value (case-insensitive), returning std::nullopt on miss.
///
/// @param valuesMap   Array of mapped string values.
/// @param len         Number of entries.
/// @param lookupValue The string to search for.
/// @return            Index of the match, or std::nullopt if not found.
inline std::optional<int> lookup_index_opt(const char* valuesMap[], int len, const char* lookupValue) {
    for (int i = 0; i < len; i++) {
        if (strcasecmp(valuesMap[i], lookupValue) == 0) {
            return i;
        }
    }
    return std::nullopt;
}

// ════════════════════════════════════════════════════════════════
// Unknown-lookup diagnostics (log-once, no HVAC semantics)
// ════════════════════════════════════════════════════════════════

/// Small fixed cache of (label, value) pairs already reported as unknown.
/// Capacity is tiny on purpose: ESP8266 RAM, and the #668 failure mode is the
/// same miss repeating every poll cycle — not dozens of distinct unknowns.
inline constexpr int kUnknownLookupCacheSize = 8;

struct unknown_lookup_cache {
    const char* labels[kUnknownLookupCacheSize]{};
    int values[kUnknownLookupCacheSize]{};
    uint8_t size = 0;
};

/// Returns true the first time this (label, value) pair is recorded on `cache`.
/// Later identical observations return false so callers can log once (DEBUG)
/// instead of WARN-spamming every UART poll (#668).
/// Label is compared by pointer (callers pass string literals).
inline bool first_unknown_lookup(unknown_lookup_cache& cache, const char* label, int value) {
    for (uint8_t i = 0; i < cache.size; i++) {
        if (cache.labels[i] == label && cache.values[i] == value) {
            return false;
        }
    }
    if (cache.size >= kUnknownLookupCacheSize) {
        // Cache full: suppress further logs rather than rotating (avoids re-spam).
        return false;
    }
    cache.labels[cache.size] = label;
    cache.values[cache.size] = value;
    cache.size++;
    return true;
}

// ════════════════════════════════════════════════════════════════
// Grace window predicates (pure, testable)
// ════════════════════════════════════════════════════════════════

/// Check if incoming setpoint disagrees with last user command within grace window.
/// @param incoming           Temperature reported by PAC
/// @param last_user          Last user-commanded temperature (<=0 means none)
/// @param last_user_ms       Timestamp of last user command (0 means none)
/// @param now_ms             Current time in ms
/// @param grace_window_ms    Grace window duration
/// @return true if incoming should be ignored
inline bool setpoint_disagrees_within_grace(
    float incoming, float last_user, uint32_t last_user_ms,
    uint32_t now_ms, uint32_t grace_window_ms
) {
    if (last_user <= 0 || last_user_ms == 0) return false;
    uint32_t elapsed = now_ms - last_user_ms;
    if (elapsed >= grace_window_ms) return false;
    return std::abs(incoming - last_user) > 0.5f;
}

/// Check if incoming vane disagrees with last user command within grace window.
/// @param incoming           Vane string reported by PAC
/// @param last_user          Last user-commanded vane (nullptr means none)
/// @param last_user_ms       Timestamp of last user command (0 means none)
/// @param now_ms             Current time in ms
/// @param grace_window_ms    Grace window duration
/// @return true if incoming should be ignored
inline bool vane_disagrees_within_grace(
    const char* incoming, const char* last_user, uint32_t last_user_ms,
    uint32_t now_ms, uint32_t grace_window_ms
) {
    if (last_user == nullptr || last_user_ms == 0) return false;
    uint32_t elapsed = now_ms - last_user_ms;
    if (elapsed >= grace_window_ms) return false;
    if (incoming == nullptr) return false;
    return std::strcmp(incoming, last_user) != 0;
}

/// Check if data[11]=0x80 indicates unused temperature slot.
inline bool is_temp_byte_unused(uint8_t data11) {
    return data11 == 0x80;
}

/// Whether the Home Assistant heartbeat requirement is currently satisfied.
/// Unsigned subtraction keeps this correct across millis() rollover.
inline bool is_ha_heartbeat_fresh(uint32_t last_heartbeat_ms, uint32_t now_ms, uint32_t timeout_ms) {
    return (timeout_ms == UINT32_MAX) || ((now_ms - last_heartbeat_ms) < timeout_ms);
}

/// Latch a staleness verdict so that it cannot revert by itself.
///
/// An age computed as `now - then` is correct across millis() rollover, but only for ages below
/// 2^32 ms (about 49.7 days). A timestamp that nobody refreshed would look recent again after that.
/// The owner therefore evaluates the age on every loop pass and latches the first "stale" verdict
/// with this function. Only a new timestamp (a heartbeat, a reply) clears the latch.
inline bool latch_stale(bool already_stale, bool fresh_by_age) {
    return already_stale || !fresh_by_age;
}

/// True when something stamped at `then_ms` is more than `max_age_ms` old.
/// Unsigned subtraction keeps the age correct across millis() rollover.
inline bool is_older_than(uint32_t then_ms, uint32_t now_ms, uint32_t max_age_ms) {
    return (now_ms - then_ms) > max_age_ms;
}

/// Remote temperature to send to the heat pump during PAC passthrough.
///   - Home Assistant's value while it is set (> 0).
///   - Otherwise the controller's last value, if it is set and no older than `max_age_ms`.
///     The controller resends it periodically, so the caller passes its keep-alive interval plus
///     some slack.
///   - Otherwise 0: revert to the heat pump's internal sensor.
/// Unsigned subtraction keeps the age correct across millis() rollover.
inline float passthrough_remote_temperature(
    float ha_temperature,
    float controller_temperature,
    uint32_t controller_ms,
    uint32_t now_ms,
    uint32_t max_age_ms
) {
    if (ha_temperature > 0) {
        return ha_temperature;
    }
    if (controller_temperature > 0 && (now_ms - controller_ms) <= max_age_ms) {
        return controller_temperature;
    }
    return 0;
}

/// Decide whether the upstream controller (PAC) should own the heat pump bus.
///
/// Hysteresis rules, so a flapping Home Assistant connection cannot bounce the bus:
///   - Forced (switch on)           -> always passthrough.
///   - Currently in passthrough     -> stay until HA has been continuously available
///                                     for `leave_stable_ms`.
///   - Currently in normal mode     -> enter once HA has been continuously unavailable
///                                     for `enter_timeout_ms` (UINT32_MAX = never enter automatically).
///
/// @param home_assistant_state_age_ms  Time since HA availability last changed.
inline bool should_pac_passthrough_be_active(
    bool passthrough_currently_active,
    bool passthrough_forced,
    bool home_assistant_available,
    uint32_t home_assistant_state_age_ms,
    uint32_t enter_timeout_ms,
    uint32_t leave_stable_ms
) {
    if (passthrough_forced) {
        return true;
    }

    if (passthrough_currently_active) {
        const bool home_assistant_stable = home_assistant_state_age_ms >= leave_stable_ms;
        return !home_assistant_available || !home_assistant_stable;
    }

    const bool automatic_entry_enabled = enter_timeout_ms != UINT32_MAX;
    const bool home_assistant_timed_out = home_assistant_state_age_ms >= enter_timeout_ms;
    return !home_assistant_available && automatic_entry_enabled && home_assistant_timed_out;
}

/// Whether to tear down and re-establish the heat pump session during PAC passthrough.
///
/// The trigger is a run of forwarded controller requests that all went unanswered. Silence
/// alone is not used: the ESP does not poll in passthrough, so a quiet controller looks the
/// same as a dead link. The counter is reset by any relayed reply.
///
/// @param handshake_in_flight         A CONNECT is already waiting for its reply (it has its own retry).
/// @param unanswered_forwards         Consecutive forwarded requests that timed out.
/// @param max_unanswered_forwards     Run length that counts as a lost session.
/// @param since_last_reconnect_ms     Unsigned age of the previous reconnect, rollover safe.
/// @param min_reconnect_interval_ms   Floor between reconnects, so a failing link cannot storm.
inline bool should_reconnect_during_passthrough(
    bool handshake_in_flight,
    uint8_t unanswered_forwards,
    uint8_t max_unanswered_forwards,
    uint32_t since_last_reconnect_ms,
    uint32_t min_reconnect_interval_ms
) {
    if (handshake_in_flight || since_last_reconnect_ms < min_reconnect_interval_ms) {
        return false;
    }
    return unanswered_forwards >= max_unanswered_forwards;
}

/// Request codes the ESP polls, and therefore can answer for the upstream controller.
inline constexpr uint8_t kPacCacheableCodes[] = {0x02, 0x03, 0x04, 0x06, 0x09, 0x42, 0x20, 0x22};
inline constexpr int kPacCacheSlotCount = sizeof(kPacCacheableCodes) / sizeof(kPacCacheableCodes[0]);

/// @return slot index for `code`, or -1 if the code is not cacheable.
inline int pac_cache_index_for_code(uint8_t code) {
    for (int slot_index = 0; slot_index < kPacCacheSlotCount; slot_index++) {
        if (kPacCacheableCodes[slot_index] == code) {
            return slot_index;
        }
    }
    return -1;
}

/// Function settings GET code whose cached reply a function SET makes stale:
/// 0x1F (part 1) -> 0x20, 0x21 (part 2) -> 0x22.
/// @return the GET code, or 0 if `set_code` is not a function settings SET.
inline uint8_t functions_get_code_for_set(uint8_t set_code) {
    switch (set_code) {
    case 0x1F: return 0x20;
    case 0x21: return 0x22;
    default: return 0;
    }
}

/// True for the codes the scheduler polls every cycle: the cacheable codes except the function
/// settings reads (0x20/0x22), which are slow-interval or on-demand and have their own bus claims.
/// Derived from kPacCacheableCodes so the two cannot drift apart.
inline bool is_scheduler_polled_code(uint8_t code) {
    return pac_cache_index_for_code(code) >= 0 &&
           code != functions_get_code_for_set(0x1F) &&
           code != functions_get_code_for_set(0x21);
}

/// True when a cached reply is too old to serve to the controller (the ESP then stays silent).
/// A reply expires once it is older than `floor_ms`, or than two poll intervals if that is longer:
/// the cache is refreshed once per poll cycle, so with a long update_interval a fixed floor would
/// make every entry look stale.
/// Unsigned subtraction keeps the age correct across millis() rollover. The limit is computed in
/// 64 bits, so a huge update_interval means "never expires" instead of overflowing.
/// @param cached_ms           When the reply was cached.
/// @param update_interval_ms  The poll interval.
inline bool pac_cache_expired(uint32_t cached_ms, uint32_t now_ms, uint32_t update_interval_ms, uint32_t floor_ms) {
    const uint64_t two_intervals = static_cast<uint64_t>(update_interval_ms) * 2;
    const uint64_t max_age_ms = std::max<uint64_t>(floor_ms, two_intervals);
    return static_cast<uint64_t>(now_ms - cached_ms) > max_age_ms;
}

/// True for the function settings GET codes (0x20, 0x22). Their cached replies never expire.
inline bool is_function_settings_get_code(uint8_t code) {
    return code == functions_get_code_for_set(0x1F) || code == functions_get_code_for_set(0x21);
}

/// Default of `pac_passthrough_timeout`, and the delay used for dropping Home Assistant's remote
/// temperature when the option is `never` (see ha_loss_drop_delay_ms()).
inline constexpr uint32_t kPacDefaultPassthroughTimeoutMs = 60000;

/// How long Home Assistant must have been unavailable before its remote temperature is dropped in
/// passthrough. This is `pac_passthrough_timeout`, except for `never` (UINT32_MAX): `never` only means
/// "do not START passthrough automatically". Passthrough can still be active (forced by the switch), and
/// a dead Home Assistant's last value must not stay active and block the controller's temperature forever.
inline uint32_t ha_loss_drop_delay_ms(uint32_t passthrough_timeout_ms) {
    return passthrough_timeout_ms == UINT32_MAX ? kPacDefaultPassthroughTimeoutMs : passthrough_timeout_ms;
}

/// Whether to drop Home Assistant's remote temperature now (called while in passthrough).
/// Done once per outage: `already_dropped` is cleared when Home Assistant returns.
/// @param unavailable_for_ms  Unsigned time since Home Assistant became unavailable.
inline bool should_drop_remote_temperature_on_ha_loss(
    bool ha_available,
    bool already_dropped,
    uint32_t unavailable_for_ms,
    uint32_t passthrough_timeout_ms
) {
    if (ha_available || already_dropped) {
        return false;
    }
    return unavailable_for_ms >= ha_loss_drop_delay_ms(passthrough_timeout_ms);
}

/// What the ESP does with a frame from the upstream controller before looking at its command.
enum class PacFrameGate : uint8_t {
    SERVE,                   // handle it (answer locally, or forward in passthrough)
    DROP_DISCONNECT_FORCED,  // `pac_disconnect_switch` is on: the controller is isolated
    DROP_HP_NOT_CONNECTED,   // the heat pump session is not established yet
};

/// Gate for every upstream frame, CONNECT (0x5A / 0x5B) included.
///
/// The controller is held off until the ESP's own heat pump session is fully established, i.e.
/// after the standard handshake AND the installer handshake (or its timeout). Passthrough can
/// start before that. If a controller CONNECT were answered earlier, the ESP could not yet tell whether
/// the unit supports installer mode, so the controller could end up in a user session on a unit
/// that would have given it an installer session, and then talk to the heat pump successfully
/// before it ever retries. Unanswered, it retries its CONNECT and gets the right answer.
/// The same gate applies while the ESP reconnects to the heat pump.
inline PacFrameGate pac_frame_gate(bool disconnect_forced, bool hp_session_established) {
    if (disconnect_forced) {
        return PacFrameGate::DROP_DISCONNECT_FORCED;
    }
    if (!hp_session_established) {
        return PacFrameGate::DROP_HP_NOT_CONNECTED;
    }
    return PacFrameGate::SERVE;
}

/// What to do with a 0x41 SET from the controller while in passthrough.
enum class PacPassthroughSetAction : uint8_t {
    ACK_FUNCTIONS_BLOCKED,        // function SET and `pac_block_functions_set`: ack, do not forward
    ACK_REMOTE_TEMP_OVERRIDDEN,   // temperature SET while the ESP's remote temperature is active
    FORWARD,                      // relay to the heat pump
};

inline PacPassthroughSetAction pac_passthrough_set_action(
    bool is_functions_set,
    bool is_remote_temperature_set,
    bool block_functions_set,
    bool esp_remote_temperature_active
) {
    if (is_functions_set && block_functions_set) {
        return PacPassthroughSetAction::ACK_FUNCTIONS_BLOCKED;
    }
    if (is_remote_temperature_set && esp_remote_temperature_active) {
        return PacPassthroughSetAction::ACK_REMOTE_TEMP_OVERRIDDEN;
    }
    return PacPassthroughSetAction::FORWARD;
}

/// Everything that stops the ESP from switching INTO passthrough right now.
struct PassthroughEntryBlockers {
    bool cycle_running = false;             // a poll cycle is running
    bool functions_write_pending = false;   // isSetFunctions_: a functions write waits to start or be retried
    bool wanted_settings_pending = false;   // a Home Assistant settings change is waiting to be sent
    bool wanted_run_states_pending = false; // a Home Assistant run state change is waiting to be sent
    bool functions_write_in_flight = false; // a functions write sequence is running
    bool functions_restore_pending = false; // a power restore holds the cycle
    bool scheduler_held = false;            // a request holds the cycle (power restore after a read)
    bool bus_busy = false;                  // a request still waits for its heat pump reply
};

/// True when nothing is in flight or queued, so switching masters cannot strand a reply or lose a command.
inline bool is_quiet_for_passthrough_entry(const PassthroughEntryBlockers& blockers) {
    return !(blockers.cycle_running || blockers.functions_write_pending || blockers.wanted_settings_pending ||
             blockers.wanted_run_states_pending || blockers.functions_write_in_flight ||
             blockers.functions_restore_pending || blockers.scheduler_held || blockers.bus_busy);
}

/// True when a queued user change is too old to still be sent.
/// Unsigned subtraction keeps this correct across millis() rollover.
inline bool is_wanted_settings_expired(uint32_t changed_ms, uint32_t now_ms, uint32_t max_age_ms) {
    return (now_ms - changed_ms) > max_age_ms;
}

// ════════════════════════════════════════════════════════════════
// Hardware AUTO operating direction
// ════════════════════════════════════════════════════════════════

enum class AutoDirection { UNKNOWN, HEAT, COOL };

/// Operating direction the unit reports while in hardware AUTO (HEAT_COOL / AUTO).
/// @param auto_sub_mode  Decoded AUTO_SUB_MODE_MAP string (may be nullptr before the first 0x09 packet)
/// @return HEAT or COOL for AUTO_HEAT / AUTO_COOL, UNKNOWN for anything else
inline AutoDirection auto_direction(const char* auto_sub_mode) {
    if (auto_sub_mode == nullptr) return AutoDirection::UNKNOWN;
    if (std::strcmp(auto_sub_mode, "AUTO_HEAT") == 0) return AutoDirection::HEAT;
    if (std::strcmp(auto_sub_mode, "AUTO_COOL") == 0) return AutoDirection::COOL;
    return AutoDirection::UNKNOWN;
}

/// Follows a cooling run in hardware AUTO through AUTO_LEADER (0x03).
///
/// An MSZ-AP changes from AUTO_COOL (0x01) to 0x03 while it cools, and keeps reporting 0x03
/// after a stop, also when it cools again. So 0x03 after 0x01 counts as cooling while the unit
/// operates. Heating may report the same bytes: a heating start can still say 0x03 before 0x02
/// comes, and other units may use 0x01 and 0x03 for something else. By its service manual (OBH788),
/// an MSZ-AP that starts AUTO from OFF cools when the room is above the setpoint, and changes from
/// cooling to heating after about 15 minutes with the room 1 C below it. Three checks look for heating:
/// - 0x01 counts only with the room above the setpoint at the first operating 0x06 in AUTO after a
///   stop or a reset;
/// - while active() is false, the room 1 C or more below the setpoint ends the run, at once when the
///   unit operates and after 10 minutes when it does not;
/// - when the unit operates again with 0x03, active() waits for the second 0x09.
/// 0x03 alone gives no direction.
class AutoCoolingRun {
 public:
    /// 0x02 reply, the first one of a round. The run ends, and no other reply counts, when this may not
    /// be followed (the unit is off or not in AUTO, or a PAC controller polls) or the unit has reported
    /// no setpoint (-1). It also ends at the fourth 0x02 since the last 0x09 that followed a 0x06.
    /// Returns true when active() changed.
    bool on_settings(bool follow, float setpoint) {
        const bool was_active = active_;
        const bool usable = follow && setpoint > 0.0f;
        if (!usable || ++rounds_ > 3) reset();
        setpoint_ = usable ? setpoint : NAN;
        return was_active && !active_;
    }
    /// Operating flag of a 0x06 reply, with the room temperature of the last 0x03. A stop ends active() at once.
    void on_operating(bool operating, float room, uint32_t now_ms) {
        if (std::isnan(setpoint_)) return;  // no usable 0x02 yet
        const bool cold = !(room - setpoint_ > -1.0f);  // also when the room temperature is unknown
        const bool cold_stop = cold && !operating;
        if (!cold_stop || !cold_stop_) cold_stop_ms_ = now_ms;
        cold_stop_ = cold_stop;
        if (operating && !operating_) warm_start_ = room > setpoint_;
        status_seen_ = true;
        operating_ = operating;
        operated_ = operated_ && operating;
        active_ = active_ && operating;
        if (cold && !active_ && (operating || now_ms - cold_stop_ms_ >= COLD_STOP_MS)) cool_reported_ = false;
    }
    /// Sub mode and auto sub mode bytes of a 0x09 reply. Returns true when active() changed.
    bool on_sub_modes(uint8_t sub_mode, uint8_t auto_sub_mode) {
        const bool running = (sub_mode & 0xFE) == 0;  // no defrost, preheat, standby or off; bit 0 is ignored
        const bool was_active = active_;
        const bool fresh = status_seen_;
        if (fresh) rounds_ = 0;
        status_seen_ = false;
        if (auto_sub_mode != 0x03 || !running) {
            cool_reported_ = auto_sub_mode == 0x01 && running && operating_ && fresh && warm_start_;
        }
        active_ = cool_reported_ && auto_sub_mode == 0x03 && operating_ && (was_active || (fresh && operated_));
        operated_ = operating_ && (fresh || operated_);
        return active_ != was_active;
    }
    void reset() { *this = AutoCoolingRun(); }
    bool active() const { return active_; }

 private:
    static constexpr uint32_t COLD_STOP_MS = 10 * 60 * 1000;
    uint8_t rounds_ = 0;        // 0x02 replies since the last 0x09 that followed a 0x06
    bool status_seen_ = false;  // a 0x06 came since the last 0x09
    bool operating_ = false;    // of the last 0x06
    bool operated_ = false;     // the unit operated at the last 0x09, without a stop since
    bool warm_start_ = false;   // the room was above the setpoint at the first 0x06 that said operating
    bool cold_stop_ = false;    // the last 0x06 said stopped, with the room 1 C or more below the setpoint
    uint32_t cold_stop_ms_ = 0;  // the first 0x06 in a row that said so
    bool cool_reported_ = false;
    bool active_ = false;
    float setpoint_ = NAN;      // of the last 0x02
};

// ════════════════════════════════════════════════════════════════
// Dual-setpoint band outside HEAT_COOL
// ════════════════════════════════════════════════════════════════

struct DualBand {
    float low;
    float high;
};

/// Band after a settings packet while the climate is OFF or FAN_ONLY.
/// A defined band is kept: it waits for the next HEAT_COOL, and the unit's single
/// setpoint is whatever it last ran (in HEAT_COOL usually one band edge), so it says
/// nothing about the band. Re-centring on the rounded midpoint whenever the two
/// differed moved a 20-23.5 band to 20.25-23.75 each time the unit was switched off.
/// A missing edge is still filled from the reported setpoint and the band centred.
/// @param reported  Single setpoint the unit reports
/// @param quantize  calculateTemperatureSetting: the setpoint the unit would accept
template <typename Quantize>
inline DualBand idle_dual_band(float low, float high, float reported, Quantize quantize) {
    if (!std::isnan(low) && !std::isnan(high)) return {low, high};
    if (std::isnan(low)) low = reported;
    if (std::isnan(high)) high = reported;
    const float centre = quantize((low + high) / 2.0f);
    if (centre != reported) {
        const float delta = (high - low) / 2.0f;
        return {centre - delta, centre + delta};
    }
    return {low, high};
}

}  // namespace cn105_protocol
