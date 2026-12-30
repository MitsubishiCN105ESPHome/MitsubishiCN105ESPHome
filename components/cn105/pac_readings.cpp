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
static constexpr uint32_t HA_RETURN_DEBOUNCE_MS = 5000;
// A cached reply older than this is not served: the ESP stays silent rather than lie to the controller
// (function settings excepted). The limit grows to two poll intervals when update_interval is long:
// see cn105_protocol::pac_cache_expired().
static constexpr uint32_t PAC_CACHE_STALE_AFTER_MS = 30000;
// longer than the 10 s handshake retry in sendFirstConnectionPacket()
static constexpr uint32_t PAC_RECONNECT_MIN_INTERVAL_MS = 15000;
// Maximum age of the controller's last remote temperature before it is considered stale:
// the default keep-alive interval (20 s, based on the Kumo update interval) plus 5 s of slack.
static constexpr uint32_t PAC_REMOTE_TEMP_TIMEOUT_MS = DEFAULT_REMOTE_TEMP_KEEPALIVE_INTERVAL_MS + 5000;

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

    // Nothing is answered or forwarded until the heat pump session is fully established (isHeatpumpConnected()
    // turns true only after the standard AND the installer handshake, or its timeout). CONNECT frames are held off
    // too, on purpose: passthrough may start before the handshake is done, and a controller CONNECT answered
    // before the ESP knows whether the unit accepts installer mode would leave the controller in a user session
    // it never retries. Unanswered, it retries and gets the right answer. See cn105_protocol::pac_frame_gate().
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

    // header_valid() above guarantees data_length() >= 1, so data()[0] (the SET type or the
    // requested info code) is always part of the frame in the cases below.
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
        if (this->is_pac_passthrough()) {
            const uint8_t requestType = this->pac_parser_.data()[0];
            const bool is_temperature_set_cmd = requestType == SET_TYPE_REMOTE_TEMPERATURE;
            const bool is_functions_set_cmd = requestType == FUNCTIONS_SET_PART1 || requestType == FUNCTIONS_SET_PART2;

            if (is_temperature_set_cmd && this->pac_parser_.data_length() >= 4) {
                // kept even when blocked, as the fallback when the HA remote temperature times out
                this->pac_remote_temp_ = cn105::HeatPumpProtocol::decode_remote_temperature(this->pac_parser_.raw());
                this->pac_remote_temp_ms_ = CUSTOM_MILLIS;
            }

            switch (cn105_protocol::pac_passthrough_set_action(
                is_functions_set_cmd, is_temperature_set_cmd, this->pac_block_functions_set_, this->remoteTemperature_ > 0)) {
            case cn105_protocol::PacPassthroughSetAction::ACK_FUNCTIONS_BLOCKED:
                this->replyPacSetAck();
                ESP_LOGD(PAC_TAG, "Upstream functions SET 0x%02X ignored: in passthrough", requestType);
                break;
            case cn105_protocol::PacPassthroughSetAction::ACK_REMOTE_TEMP_OVERRIDDEN:
                this->replyPacSetAck();
                ESP_LOGD(PAC_TAG, "Upstream remote temperature ignored: ESP remote temperature is active");
                break;
            case cn105_protocol::PacPassthroughSetAction::FORWARD:
                if (this->forwardPacFrameToHp() && is_functions_set_cmd) {
                    // The unit's function settings changed behind the ESP's back: stop serving the
                    // cached GET reply for that part, and re-read both parts when passthrough ends.
                    this->invalidatePacCacheEntry(cn105_protocol::functions_get_code_for_set(requestType));
                    this->pac_functions_changed_ = true;
                }
                break;
            }
        } else {
            this->replyPacSetAck();
        }
        this->logPacSet(this->pac_parser_.data(), this->pac_parser_.data_length());
        break;
    case 0x42: // info request
        if (this->is_pac_passthrough()) {
            this->forwardPacFrameToHp();
        } else {
            this->replyCachedInfo(this->pac_parser_.data()[0]);
        }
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

// ───────────── PAC passthrough ─────────────

bool CN105Climate::forwardPacFrameToHp() {
    if (!this->isHeatpumpConnected()) {
        ESP_LOGD(PAC_TAG, "dropping upstream frame (cmd=0x%02X): heat pump session is down",
            this->pac_parser_.command());
        return false;
    }
    // The controller retries after about 650 ms, so a forwarded request that gets no reply must free
    // the bus sooner than that.
    // Only 0x41 (SET) and 0x42 (info request) are forwarded. A SET is answered by a 0x61 ack, an info
    // request by a 0x62 that carries the requested code, so anything else is a stray frame.
    const bool is_info_request = this->pac_parser_.command() == 0x42;
    const cn105::BusExpectedResponse expected_response =
        is_info_request ? cn105::BusExpectedResponse::DATA : cn105::BusExpectedResponse::ACK;
    const uint16_t expected_code =
        is_info_request ? static_cast<uint16_t>(this->pac_parser_.data()[0]) : cn105::BusGate::kAnyCode;
    if (!this->bus_gate_.begin(cn105::BusRequestKind::PASSTHROUGH_FORWARD, expected_response, CUSTOM_MILLIS,
            cn105::BusGate::kForwardedRequestTimeoutMs, expected_code)) {
        ESP_LOGD(PAC_TAG, "dropping upstream frame (cmd=0x%02X): another request is waiting for its reply",
            this->pac_parser_.command());
        return false;
    }
    this->hpPacketDebug(this->pac_parser_.raw(), this->pac_parser_.frame_size(), "PAC_FWD");
    this->get_hw_serial_()->write_array(this->pac_parser_.raw(), this->pac_parser_.frame_size());
    this->lastSend = CUSTOM_MILLIS;
    return true;
}

bool CN105Climate::relayHpFrameToPac() {
    const bool is_data_reply = this->parser_.command() != 0x61;
    const cn105::BusResponse response = is_data_reply ? cn105::BusResponse::DATA : cn105::BusResponse::ACK;
    // A data reply names the request it answers (data[0]); an ack carries no identity.
    uint16_t reply_code = cn105::BusGate::kAnyCode;
    if (is_data_reply) {
        if (this->parser_.data_length() < 1) {
            ESP_LOGD(PAC_TAG, "dropping HP data frame without a code");
            return false;
        }
        reply_code = this->parser_.data()[0];
    }
    const std::optional<cn105::BusRequestKind> completed_kind = this->bus_gate_.complete(response, CUSTOM_MILLIS, reply_code);
    if (!completed_kind.has_value()) {
        ESP_LOGD(PAC_TAG, "dropping HP frame (cmd=0x%02X, code=0x%02X): no pending request matches it",
            this->parser_.command(), is_data_reply ? static_cast<unsigned>(reply_code) : 0u);
        return false;
    }
    if (*completed_kind == cn105::BusRequestKind::SET_REMOTE_TEMPERATURE) {
        ESP_LOGD(PAC_TAG, "swallowing heat pump reply to ESP remote temperature packet");
        return false;
    }
    // Only a reply the bus gate matched to a request is cached: a late or stray one must not be served
    // to the controller as fresh data.
    if (this->parser_.command() == 0x62) {
        this->cacheInfoResponse();
    }
    this->hpPacketDebug(this->parser_.raw(), this->parser_.frame_size(), "PAC_RLY");
    this->get_pac_uart_()->write_array(this->parser_.raw(), this->parser_.frame_size());
    this->pac_unanswered_forward_count_ = 0;
    return true;
}

void CN105Climate::snoopPassthroughReply() {
    if (this->parser_.data_length() < 1) {
        return;
    }

    const uint8_t replyCode = this->parser_.data()[0];
    if (cn105_protocol::is_scheduler_polled_code(replyCode)) {
        this->scheduler_.mark_response_seen(replyCode);
    }
}

// The ages below are `now - then` in 32 bits, which wrap after about 49.7 days: a value nobody
// refreshed would look recent again. Called on every loop pass, this notices the staleness long
// before that and latches it, so only a new controller temperature or reply revives it.
// (The Home Assistant heartbeat is latched the same way in updateHaAvailability().)
void CN105Climate::sweepStalePacTimestamps(uint32_t now_ms) {
    // Controller's last remote temperature: 0 means "none", so clearing it is the latch
    if (this->pac_remote_temp_ > 0 &&
        cn105_protocol::is_older_than(this->pac_remote_temp_ms_, now_ms, PAC_REMOTE_TEMP_TIMEOUT_MS)) {
        this->pac_remote_temp_ = 0;
    }

    // Cached heat pump replies. Function settings have no age limit (see PacResponseCache::lookup()).
    this->pac_cache_.sweep(now_ms, this->update_interval_, PAC_CACHE_STALE_AFTER_MS);
}

void CN105Climate::updatePacPassthroughState() {
    if (this->pac_uart_ == nullptr) {
        return;
    }
    const uint32_t now_ms = CUSTOM_MILLIS;

    // ha_ok_ and ha_change_ms_ are kept up to date by updateHaAvailability(), which runs just before
    if (this->ha_ok_) {
        this->ha_loss_temp_dropped_ = false;
    }

    const bool want_passthrough = cn105_protocol::should_pac_passthrough_be_active(
        this->is_pac_passthrough(),
        this->pac_passthrough_forced_,
        this->ha_ok_,
        now_ms - this->ha_change_ms_,
        this->pac_passthrough_timeout_ms_,
        HA_RETURN_DEBOUNCE_MS);

    if (want_passthrough && !this->is_pac_passthrough()) {
        // Only switches at a quiet moment (no cycle, no pending writes, no recent write). The check
        // is made inside enterPacPassthrough(), under the lock that guards the pending writes.
        this->enterPacPassthrough();
    } else if (!want_passthrough && this->is_pac_passthrough() && this->bus_gate_.is_idle(now_ms)) {
        // Wait for the reply to a forwarded request or to the ESP's own packet, or it would be
        // handled as the other's. The gate frees itself when the reply timeout expires.
        this->exitPacPassthrough();
    }

    if (this->is_pac_passthrough()) {
        this->checkPacPassthroughHealth();
        this->dropRemoteTemperatureOnHaLoss(now_ms);
        this->sendRemoteTemperatureDuringPassthrough();
    }
}

void CN105Climate::enterPacPassthrough() {
    {
#ifdef USE_ESP32
        std::lock_guard<std::mutex> guard(this->wantedSettingsMutex);
#endif
        // Checked under the lock: a command accepted between an earlier check and this point would
        // otherwise be discarded by dropPendingHaCommands() below without ever being sent.
        if (!this->isBusQuietForPassthroughEntry()) {
            return;
        }
        ESP_LOGW(PAC_TAG, "Entering PAC passthrough: upstream controller now talks to the heat pump");
        this->dropPendingHaCommands();
        this->pac_unanswered_forward_count_ = 0;
        this->pac_passthrough_active_ = true;
    }
    // Published after the lock is released: the sensor's callbacks run synchronously, and an automation
    // that calls climate.control would lock wantedSettingsMutex again (std::mutex is not recursive).
    this->publishPacPassthroughState();
    this->profile_->on_passthrough_entered();
}

void CN105Climate::exitPacPassthrough() {
    ESP_LOGI(PAC_TAG, "Leaving PAC passthrough: resuming HA control and resyncing state");
    {
#ifdef USE_ESP32
        std::lock_guard<std::mutex> guard(this->wantedSettingsMutex);
#endif
        // drop anything queued during passthrough
        this->dropPendingHaCommands();
        if (this->pac_functions_changed_) {
            // Passthrough does not decode function replies, so the ESP's copy (and the next
            // functions SET built from it) would revert the controller's changes. Re-read it, but only
            // when something uses the functions: configured hardware settings, or a copy the user read
            // with the get button. A functions read can switch some units off (#784), so it is not
            // started for a unit that never reads them. Reads that were given up stay given up (enable()
            // would do nothing): the next write refreshes its own table anyway.
            if (this->functions_reads_.is_given_up()) {
                ESP_LOGD(PAC_TAG, "Controller changed function settings: the function reads were given up, not re-reading");
            } else if (!this->hardware_settings_.empty() || this->functions.isValid()) {
                ESP_LOGI(PAC_TAG, "Controller changed function settings: re-reading them");
                this->isGetFunctions_ = true;
            } else {
                ESP_LOGD(PAC_TAG, "Controller changed function settings: nothing uses them, not re-reading");
            }
            this->pac_functions_changed_ = false;
        }

        this->pac_passthrough_active_ = false;
        // force a full resync on the next poll
        this->currentSettings.resetSettings();
        this->currentRunStates.resetSettings();
        // avoid a spurious "HP lost" reconnect
        this->lastResponseMs = CUSTOM_MILLIS;
        this->loopCycle.lastCompleteCycleMs = CUSTOM_MILLIS;
    }
    // Published after the lock is released (see enterPacPassthrough()).
    this->publishPacPassthroughState();
}

// Discard queued Home Assistant commands, including the last user vane/temperature that
// resetSettings() keeps, so none of them is sent after the controller owned the bus.
// The caller holds wantedSettingsMutex.
// (isSetFunctions_ needs no reset here: entering passthrough requires it to be false, and the callbacks
// ignore function writes while in passthrough.)
void CN105Climate::dropPendingHaCommands() {
    this->wantedSettings.resetSettings();
    this->wantedSettings.clearLastUserSettings();
    this->wantedRunStates.resetSettings();
    this->functions_snapshot_.reset();
}

void CN105Climate::publishPacPassthroughState() {
    if (this->pac_passthrough_sensor_ != nullptr) {
        this->pac_passthrough_sensor_->publish_state(this->is_pac_passthrough());
    }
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
        if (this->is_pac_passthrough()) {
            ESP_LOGD(PAC_TAG, "SET 0x%02X from upstream: short payload (%d bytes)", type, len);
        } else {
            ESP_LOGD(PAC_TAG, "SET 0x%02X from upstream ignored (HA in control): short payload (%d bytes)", type, len);
        }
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
    if (this->is_pac_passthrough()) {
        ESP_LOGD(PAC_TAG, "SET 0x%02X from upstream: %s", type, desc.buf);
    } else {
        ESP_LOGD(PAC_TAG, "SET 0x%02X from upstream ignored (HA in control): %s", type, desc.buf);
    }
#endif
}

// Health check. Three consecutive forwards without a reply make the ESP reopen its heat pump session.
// The upstream controller is Mitsubishi's own (or licensed) interface to the unit, so it is never expected
// to send a request the unit does not support. Unanswered forwards therefore point to the heat pump link or
// session, not to the controller's requests, and a reconnect every 15 s (the minimum interval) caused by a
// controller that keeps polling an unsupported code is very unlikely. Do not add a per-code "unsupported"
// list here for that reason.
void CN105Climate::checkPacPassthroughHealth() {
    const uint32_t now_ms = CUSTOM_MILLIS;
    // Handshake already in flight: sendFirstConnectionPacket() has its own 10 s retry
    const bool handshake_in_flight = this->driver_state() == DriverState::CONNECTING;
    const bool should_reconnect = cn105_protocol::should_reconnect_during_passthrough(
        handshake_in_flight,
        this->pac_unanswered_forward_count_,
        PAC_MAX_UNANSWERED_FORWARDS,
        now_ms - this->lastReconnectTimeMs,
        PAC_RECONNECT_MIN_INTERVAL_MS);
    if (!should_reconnect) {
        return;
    }
    ESP_LOGW(PAC_TAG, "Heat pump session lost during PAC passthrough, reconnecting...");
    this->pac_unanswered_forward_count_ = 0;
    // PAC passthrough stays active; frames are dropped until 0x7A/0x7B arrives
    this->reconnectUART();
}

// Without this, remote_temperature_timeout: never would keep a dead Home Assistant's last value
// active, and the controller's temperature packets blocked, forever.
// Done once per outage, not on every loop, so that a source which does not depend on Home Assistant
// (a sensor on the ESP) takes over again with its next reading.
// `pac_passthrough_timeout: never` only disables the AUTOMATIC start of passthrough. Passthrough can still be
// active (forced by the switch), so the delay then falls back to the default timeout
// (cn105_protocol::ha_loss_drop_delay_ms()) instead of never dropping the value.
void CN105Climate::dropRemoteTemperatureOnHaLoss(uint32_t now_ms) {
    if (!cn105_protocol::should_drop_remote_temperature_on_ha_loss(
            this->ha_ok_, this->ha_loss_temp_dropped_, now_ms - this->ha_change_ms_, this->pac_passthrough_timeout_ms_)) {
        return;
    }
    this->ha_loss_temp_dropped_ = true;
    if (this->remoteTemperature_ > 0) {
        ESP_LOGW(PAC_TAG, "Home Assistant unavailable: dropping the remote temperature");
        this->set_remote_temperature(0);
    }
}

// While the upstream controller owns the bus the ESP stops polling, but the remote
// temperature from Home Assistant must still reach the heat pump. When it times out,
// the controller's last remote temperature (or "revert to internal sensor") is sent instead.
void CN105Climate::sendRemoteTemperatureDuringPassthrough() {
    if (!this->shouldSendExternalTemperature_) {
        return;
    }
    // Heat pump replies are matched to requests by order, so never interleave with a
    // request the controller is waiting on. The flag stays set and is retried next loop.
    if (!this->bus_gate_.is_idle(CUSTOM_MILLIS) || !this->isHeatpumpConnected()) {
        return;
    }
    this->shouldSendExternalTemperature_ = false;

    // No HA remote temperature (timed out or cleared): hand over to the controller's
    // temperature instead of the internal sensor, while it is recent.
    const float temperature = cn105_protocol::passthrough_remote_temperature(
        this->remoteTemperature_,
        this->pac_remote_temp_,
        this->pac_remote_temp_ms_,
        CUSTOM_MILLIS,
        PAC_REMOTE_TEMP_TIMEOUT_MS);
    if (temperature > 0 && temperature != this->remoteTemperature_) {
        // a set value that is not HA's can only be the controller's
        ESP_LOGI(PAC_TAG, "No remote temperature from Home Assistant: sending the controller's %.1f", temperature);
    } else if (temperature <= 0) {
        ESP_LOGD(PAC_TAG, "No recent controller remote temperature either, reverting to internal sensor");
    }
    this->sendRemoteTemperaturePacket(temperature);
}

bool CN105Climate::isBusQuietForPassthroughEntry() {
    cn105_protocol::PassthroughEntryBlockers blockers;
    blockers.cycle_running = this->loopCycle.isCycleRunning();
    blockers.functions_write_pending = this->isSetFunctions_;
    blockers.wanted_settings_pending = this->wantedSettings.hasChanged;
    blockers.wanted_run_states_pending = this->wantedRunStates.hasChanged;
    // A functions write or a power restore is in flight, or a cycle is held for one. The bus claim of
    // each step already covers this; checking it here keeps the entry safe if that sequencing changes.
    blockers.functions_write_in_flight = this->functions_write_in_flight_;
    blockers.functions_restore_pending = this->functions_restore_resume_code_ != 0;
    blockers.scheduler_held = this->scheduler_.is_held();
    // A reply to our last write (e.g. the remote temperature sent at the end of a cycle) may still
    // be on its way. Relaying it to the controller would shift every later reply by one.
    blockers.bus_busy = !this->bus_gate_.is_idle(CUSTOM_MILLIS);
    return cn105_protocol::is_quiet_for_passthrough_entry(blockers);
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
