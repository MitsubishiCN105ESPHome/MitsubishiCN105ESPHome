#pragma once
/// pac_response_cache.h — The replies the ESP serves to the upstream controller in normal mode.
/// Deps: cn105_protocol.h (slot mapping, age limit, stale latch). Nothing here depends on ESPHome.
///
/// One fixed slot per polled request code. The ESP stores the last good heat pump reply for each code
/// and answers the controller from it, so the controller never talks to the heat pump in normal mode.
///
/// Rules this class enforces (and the unit tests pin down):
///   - only a code with a slot can be stored, and an unknown code never evicts a polled one;
///   - a reply older than the age limit is not served, and stays unserved once found stale (latch),
///     even when its 32-bit age wraps (see sweep());
///   - function settings replies (0x20, 0x22) are configuration, not readings: no age limit;
///   - invalidate() makes a code unservable until its next reply is stored. The caller invalidates the
///     function settings when they are about to change (an ESP write, or a SET forwarded from the controller).
///
/// Whether a reply may be stored at all (it must be one a request was waiting for, as decided by the
/// BusGate) is the caller's job: a late or duplicate reply must not reach store().

#include <cstdint>
#include <cstring>
#include "cn105_protocol.h"

namespace cn105_protocol {

class PacResponseCache {
public:
    static constexpr int kMaxPayloadBytes = 32;

    struct Entry {
        bool valid = false;
        uint8_t len = 0;
        uint8_t data[kMaxPayloadBytes] = {};
        uint32_t ms = 0;
        /// latched once the reply is older than the limit; cleared by the next reply for this code
        bool stale = false;
    };

    enum class Lookup : uint8_t {
        HIT,            // `*entry` may be sent to the controller
        NOT_CACHEABLE,  // the code has no slot (the ESP does not poll it)
        EMPTY,          // nothing cached yet, or invalidated
        STALE,          // too old to serve
    };

    /// Store a heat pump reply. `payload[0]` is the request code it answers.
    /// @return false when it was not stored (bad length, or a code without a slot)
    bool store(const uint8_t* payload, int payload_length, uint32_t now_ms) {
        if (payload_length < 1 || payload_length > kMaxPayloadBytes) {
            return false;
        }
        const int slot = pac_cache_index_for_code(payload[0]);
        if (slot < 0) {
            return false;
        }
        Entry& entry = entries_[slot];
        entry.valid = true;
        entry.stale = false;
        entry.len = static_cast<uint8_t>(payload_length);
        std::memcpy(entry.data, payload, static_cast<size_t>(payload_length));
        entry.ms = now_ms;
        return true;
    }

    /// Stop answering `code` until the heat pump's reply to it is stored again.
    void invalidate(uint8_t code) {
        const int slot = pac_cache_index_for_code(code);
        if (slot >= 0) {
            entries_[slot].valid = false;
        }
    }

    /// Can `code` be answered now?
    /// @param update_interval_ms  The poll interval (the age limit grows with it, see pac_cache_expired()).
    /// @param floor_ms            The age limit when the poll interval is short.
    Lookup lookup(uint8_t code, uint32_t now_ms, uint32_t update_interval_ms, uint32_t floor_ms,
                  const Entry** entry_out) const {
        const int slot = pac_cache_index_for_code(code);
        if (slot < 0) {
            return Lookup::NOT_CACHEABLE;
        }
        const Entry& entry = entries_[slot];
        if (!entry.valid) {
            return Lookup::EMPTY;
        }
        if (!is_function_settings_get_code(code) &&
            (entry.stale || pac_cache_expired(entry.ms, now_ms, update_interval_ms, floor_ms))) {
            return Lookup::STALE;
        }
        *entry_out = &entry;
        return Lookup::HIT;
    }

    /// Latch the staleness of every reading before its 32-bit age can wrap. Call it on every loop pass:
    /// an age computed as `now - then` is only right below 2^32 ms (about 49.7 days), and an entry
    /// nobody refreshed would otherwise look recent again after that.
    void sweep(uint32_t now_ms, uint32_t update_interval_ms, uint32_t floor_ms) {
        for (int slot = 0; slot < kPacCacheSlotCount; slot++) {
            Entry& entry = entries_[slot];
            if (!entry.valid || is_function_settings_get_code(kPacCacheableCodes[slot])) {
                continue;
            }
            entry.stale = latch_stale(
                entry.stale, !pac_cache_expired(entry.ms, now_ms, update_interval_ms, floor_ms));
        }
    }

private:
    Entry entries_[kPacCacheSlotCount];
};

}  // namespace cn105_protocol
