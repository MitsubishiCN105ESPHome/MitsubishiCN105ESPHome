#include "cn105.h"
#include "heatpump_profile_protocol.h"
#include <cstdarg>
#include <cstdio>
#include <algorithm>

using namespace esphome;

namespace {
    struct DescBuf {
        char buf[160] = {};
        size_t used = 0;

        __attribute__((format(printf, 2, 3)))
        void append(const char* fmt, ...) {
            if (used >= sizeof(buf) - 1) {
                // already full/truncated
                return;
            }
            va_list args;
            va_start(args, fmt);
            int n = vsnprintf(buf + used, sizeof(buf) - used, fmt, args);
            va_end(args);
            if (n > 0) {
                // vsnprintf returns the would-be length; clamp so `used` never passes the buffer
                used += std::min(static_cast<size_t>(n), sizeof(buf) - 1 - used);
            }
        }
        bool empty() const { return used == 0; }
    };
}

static const char* const PAC_TAG = "PAC";
// A cached reply older than this is not served: the ESP stays silent rather than lie to the controller
// (function settings excepted). The limit grows to two poll intervals when update_interval is long:
// see cn105_protocol::pac_cache_expired().
static constexpr uint32_t PAC_CACHE_STALE_AFTER_MS = 30000;

bool CN105Climate::processInputPac(void) {
    if (this->pac_uart_ == nullptr) {
        return false;
    }
    this->sweepStalePacTimestamps(CUSTOM_MILLIS);
    bool processed = false;
    while (this->get_pac_uart_()->available()) {
        processed = true;
        uint8_t inputData;
        if (this->get_pac_uart_()->read_byte(&inputData)) {
            this->pac_parser_.feed(inputData);
            if (this->pac_parser_.frame_complete()) {
                this->processPacFrame();
                this->pac_parser_.reset();
            }
        }
    }
    return processed;
}

void CN105Climate::processPacFrame() {
    if (!this->pac_parser_.checksum_valid() || !this->pac_parser_.header_valid(profile_->id())) {
        ESP_LOGD(PAC_TAG, "dropping invalid frame (cmd=0x%02X)", this->pac_parser_.command());
        return;
    }
    this->hpPacketDebug(this->pac_parser_.raw(), this->pac_parser_.frame_size(), "PAC_READ");

    // Nothing is answered until the heat pump session is fully established (isHeatpumpConnected() turns true
    // only after the standard AND the installer handshake, or its timeout). CONNECT frames are held off too,
    // on purpose: a controller CONNECT answered before the ESP knows whether the unit accepts installer mode
    // would leave the controller in a user session it never retries. Unanswered, it retries and gets the right
    // answer. See cn105_protocol::pac_frame_gate().
    switch (cn105_protocol::pac_frame_gate(this->pac_disconnect_forced_, this->isHeatpumpConnected())) {
    case cn105_protocol::PacFrameGate::DROP_DISCONNECT_FORCED:
        ESP_LOGD(PAC_TAG, "force disconnect is active, dropping upstream frame (cmd=0x%02X)", this->pac_parser_.command());
        return;
    case cn105_protocol::PacFrameGate::DROP_HP_NOT_CONNECTED:
        ESP_LOGD(PAC_TAG, "heat pump not connected, dropping upstream frame (cmd=0x%02X)", this->pac_parser_.command());
        return;
    case cn105_protocol::PacFrameGate::SERVE:
        break;
    }

    // header_valid() above guarantees data_length() >= 1, so data()[0] (the requested info code)
    // is always part of the frame in the cases below.
    switch (this->pac_parser_.command()) {
    case 0x5A: // connect (user)
        // answered locally, never forwarded: the ESP owns the HP session.
        // Only reached while that session is fully up (the gate above), so during the handshake or a
        // reconnect the controller gets no reply and retries.
        this->replyPacConnect();
        break;
    case 0x5B: // connect (installer)
        // answered locally only when installer_mode is enabled and heat pump responsed to installer connect, never forwarded.
        if (this->handshake_.installer_session_active()) {
            this->replyPacInstallerConnect();
        } else {
            ESP_LOGD(PAC_TAG, "installer connect requested but installer_mode is not active, not answering");
        }
        break;
    case 0x41: // set
        // acknowledged and ignored: Home Assistant is the only controller
        this->replyPacSetAck();
        this->logPacSet(this->pac_parser_.data(), this->pac_parser_.data_length());
        break;
    case 0x42: // info request
        this->replyCachedInfo(this->pac_parser_.data()[0]);
        break;
    default:
        ESP_LOGD(PAC_TAG, "unhandled upstream cmd 0x%02X", this->pac_parser_.command());
        break;
    }
}

// ───────────── slave emulation (normal mode) ─────────────

void CN105Climate::sendPacFrame(uint8_t cmd, const uint8_t* payload, uint8_t len) {
    if (this->pac_uart_ == nullptr || len > 32) {
        return;
    }
    uint8_t frame_buffer[5 + 32 + 1];
    const int frame_size = cn105_protocol::build_frame(cmd, this->profile_->id(), payload, len, frame_buffer);
    this->hpPacketDebug(frame_buffer, frame_size, "PAC_WRITE");
    this->get_pac_uart_()->write_array(frame_buffer, frame_size);
}

void CN105Climate::replyPacConnect() {
    const uint8_t success_status = 0x00;
    this->sendPacFrame(0x7A, &success_status, 1);
}

void CN105Climate::replyPacInstallerConnect() {
    if (this->handshake_.installer_session_active()) {
        ESP_LOGD(PAC_TAG, "installer connect requested, answering with cached heat pump reply");
        this->sendPacFrame(0x7B, this->installer_connect_reply_, this->installer_connect_reply_len_);
    } else {
        ESP_LOGD(PAC_TAG, "installer connect requested, installer mode not enabled, ignoring");
    }
}

// The heat pump acks every SET with an all-zero payload. Echoing the SET type
// made the PAC treat the ack as a failure and re-handshake.
void CN105Climate::replyPacSetAck() {
    uint8_t payload[16] = {};
    this->sendPacFrame(0x61, payload, sizeof(payload));
}

void CN105Climate::replyCachedInfo(uint8_t code) {
    // Function settings are configuration, read only every hardware_settings interval
    // (24 h by default) and re-read after every change the ESP makes, so they never go stale.
    const cn105_protocol::PacResponseCache::Entry* cache_entry = nullptr;
    switch (this->pac_cache_.lookup(code, CUSTOM_MILLIS, this->update_interval_, PAC_CACHE_STALE_AFTER_MS, &cache_entry)) {
    case cn105_protocol::PacResponseCache::Lookup::HIT:
        this->sendPacFrame(0x62, cache_entry->data, cache_entry->len);
        break;
    case cn105_protocol::PacResponseCache::Lookup::NOT_CACHEABLE:
        ESP_LOGD(PAC_TAG, "0x%02X is not a cacheable code, not answering", code);
        break;
    case cn105_protocol::PacResponseCache::Lookup::EMPTY:
        ESP_LOGD(PAC_TAG, "no cached reply for 0x%02X, not answering", code);
        break;
    case cn105_protocol::PacResponseCache::Lookup::STALE:
        ESP_LOGD(PAC_TAG, "cache for 0x%02X is stale, not answering", code);
        break;
    }
}

void CN105Climate::cacheInfoResponse() {
    if (this->pac_uart_ == nullptr) {
        return;
    }
    // A length that does not fit, or a code the scheduler does not poll, is not stored (and never evicts a
    // useful entry).
    this->pac_cache_.store(this->parser_.data(), this->parser_.data_length(), CUSTOM_MILLIS);
}

// Stop answering `code` from the cache until the heat pump's reply to it is seen again.
void CN105Climate::invalidatePacCacheEntry(uint8_t code) {
    this->pac_cache_.invalidate(code);
}

// The ages below are `now - then` in 32 bits, which wrap after about 49.7 days: a value nobody
// refreshed would look recent again. Called on every loop pass, this notices the staleness long
// before that and latches it, so only a new reply revives it.
// (The Home Assistant heartbeat is latched the same way in updateHaAvailability().)
void CN105Climate::sweepStalePacTimestamps(uint32_t now_ms) {
    // Cached heat pump replies. Function settings have no age limit (see PacResponseCache::lookup()).
    this->pac_cache_.sweep(now_ms, this->update_interval_, PAC_CACHE_STALE_AFTER_MS);
}

// Decode an upstream SET (0x41) payload. data starts at the type byte (packet[5]),
// so data[1]/data[2] are the control masks (packet[6]/[7]) and data[n] is packet[5+n].
void CN105Climate::logPacSet(const uint8_t* payload, int len) {
#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_DEBUG
    if (len < 1) {
        return;
    }
    const uint8_t type = payload[0];

    if (len < 15) {
        ESP_LOGD(PAC_TAG, "SET 0x%02X from upstream ignored (HA in control): short payload (%d bytes)", type, len);
        return;
    }

    DescBuf desc;

    switch (type) {
    case 0x01: {  // settings
        const uint8_t primary_mask = payload[1];
        const uint8_t secondary_mask = payload[2];
        if (primary_mask & 0x01) {
            desc.append("power=%s ", cn105_protocol::lookup_value_opt(POWER_MAP, POWER, 2, payload[3]).value_or("?"));
        }
        if (primary_mask & 0x02) {
            desc.append("mode=%s ", cn105_protocol::lookup_value_opt(MODE_MAP, MODE, 5, payload[4]).value_or("?"));
        }
        if (primary_mask & 0x04) {
            if (payload[14] != 0) {
                // encoding B: packet[19]
                desc.append("temp=%.1fC ", (payload[14] - 128) / 2.0f);
            } else if (auto temp = cn105_protocol::lookup_value_opt(TEMP_MAP, TEMP, 16, payload[5])) {
                // encoding A: packet[10]
                desc.append("temp=%dC ", *temp);
            } else {
                // no args: fine, the literal is checked at the call site
                desc.append("temp=? ");
            }
        }
        if (primary_mask & 0x08) {
            desc.append("fan=%s ", cn105_protocol::lookup_value_opt(FAN_MAP, FAN, 6, payload[6]).value_or("?"));
        }
        if (primary_mask & 0x10) {
            desc.append("vane=%s ", cn105_protocol::lookup_value_opt(VANE_MAP, VANE, 7, payload[7]).value_or("?"));
        }
        if (secondary_mask & 0x01) {
            desc.append("widevane=%s%s ",
                cn105_protocol::lookup_value_opt(WIDEVANE_MAP, WIDEVANE, 8, payload[13] & 0x0F).value_or("?"),
                (payload[13] & 0x80) ? "(adj)" : "");
        }
        if (primary_mask & ~0x1F) {
            desc.append("unknown_mask1=0x%02X ", primary_mask & ~0x1F);
        }
        if (secondary_mask & ~0x01) {
            desc.append("unknown_mask2=0x%02X ", secondary_mask & ~0x01);
        }
        break;
    }
    case 0x07: {  // remote temperature
        // Same decoder as the one that feeds pac_remote_temp_, so the log shows what is acted on.
        // payload is pac_parser_.data(), i.e. packet[5] of the frame that decoder reads.
        const float remote_temp = cn105::HeatPumpProtocol::decode_remote_temperature(this->pac_parser_.raw());
        if (remote_temp > 0) {
            desc.append("remote_temp=%.1fC ", remote_temp);
        } else {
            desc.append("remote_temp=revert to internal sensor ");
        }
        break;
    }
    case 0x08: {  // run states
        const uint8_t primary_mask = payload[1];
        const uint8_t secondary_mask = payload[2];
        if (primary_mask & 0x20) {
            desc.append("airflow=%s ", cn105_protocol::lookup_value_opt(AIRFLOW_CONTROL_MAP, AIRFLOW_CONTROL, 3, payload[6]).value_or("?"));
        }
        if (secondary_mask & 0x04) {
            desc.append("air_purifier=%s ", payload[12] ? "ON" : "OFF");
        }
        if (secondary_mask & 0x08) {
            desc.append("night_mode=%s ", payload[13] ? "ON" : "OFF");
        }
        if (secondary_mask & 0x10) {
            desc.append("circulator=%s ", payload[14] ? "ON" : "OFF");
        }
        break;
    }
    case 0x1F:
    case 0x21:  // function settings: 15 bytes of ((code-100)<<2)|value
        for (int i = 1; i <= 15 && i < len; i++) {
            if (payload[i] == 0) {
                continue;
            }
            desc.append("fn%d=%d ", ((payload[i] >> 2) & 0xFF) + 100, payload[i] & 3);
        }
        break;
    default:
        desc.append("unknown SET type, raw: ");
        for (int i = 1; i < len && desc.used + 3 < sizeof(desc.buf); i++) {
            desc.append("%02X ", payload[i]);
        }
        break;
    }

    if (desc.empty()) {
        desc.append("(no fields flagged)");
    }
    ESP_LOGD(PAC_TAG, "SET 0x%02X from upstream ignored (HA in control): %s", type, desc.buf);
#endif
}

void CN105Climate::cacheInstallerConnectReply() {
    const int payload_length = this->parser_.data_length();
    if (payload_length < 1 || payload_length > static_cast<int>(sizeof(this->installer_connect_reply_))) {
        ESP_LOGW(PAC_TAG, "installer connect reply has unexpected length %d, not caching", payload_length);
        return;
    }
    memcpy(this->installer_connect_reply_, this->parser_.data(), payload_length);
    this->installer_connect_reply_len_ = static_cast<uint8_t>(payload_length);
    ESP_LOGD(PAC_TAG, "cached installer connect reply (%d bytes)", payload_length);
}
