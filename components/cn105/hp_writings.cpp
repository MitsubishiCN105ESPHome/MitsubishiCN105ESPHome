#include "cn105.h"
// for std::max
#include <algorithm>

using namespace esphome;

uint8_t CN105Climate::checkSum(uint8_t bytes[], int len) {
    return cn105_protocol::checksum(bytes, len);
}


void CN105Climate::sendFirstConnectionPacket() {
    if (this->isUARTReady_()) {
        // marker to prevent to many reconnections
        this->lastReconnectTimeMs = CUSTOM_MILLIS;
        this->setHeatpumpConnected(false);
        uint8_t packet[CONNECT_LEN];
        memcpy(packet, CONNECT, CONNECT_LEN);
        packet[3] = this->profile_->id();
        packet[CONNECT_LEN - 1] = checkSum(packet, CONNECT_LEN - 1);

        ESP_LOGI(LOG_CONN_TAG, "Sending the connection packet in Standard mode (0x%02X), profile 0x%02X...", packet[1], packet[3]);
        this->hpPacketDebug(packet, CONNECT_LEN, LOG_CONN_TAG);

        // checkIsActive=false because it's the first packet and we don't have any reply yet
        this->writePacket(packet, CONNECT_LEN, false);

        this->lastSend = CUSTOM_MILLIS;
        this->lastConnectRqTimeMs = CUSTOM_MILLIS;
        this->nbHeatpumpConnections_++;

        // Arms the 0x7A reply timeout (reconnects if the heatpump stays silent) and
        // drops any stale installer handshake state from a previous attempt.
        this->handshake_.on_connect_sent();

    } else {
        ESP_LOGE(LOG_CONN_TAG, "UART doesn't seem to be connected...");
        this->setupUART();
        // this delay to prevent a logging flood should never happen
        CUSTOM_DELAY(750);
    }
}

void CN105Climate::sendInstallerConnectPacket() {
    uint8_t packet[INST_CONNECT_LEN];
    memcpy(packet, INST_CONNECT, INST_CONNECT_LEN);
    packet[3] = this->profile_->id();
    packet[INST_CONNECT_LEN - 1] = checkSum(packet, INST_CONNECT_LEN - 1);

    ESP_LOGI(LOG_CONN_TAG, "Standard session established, upgrading with installer handshake (0x%02X), profile 0x%02X...", packet[1], packet[3]);
    this->hpPacketDebug(packet, INST_CONNECT_LEN, LOG_CONN_TAG);

    this->writePacket(packet, INST_CONNECT_LEN, false);
    this->lastSend = CUSTOM_MILLIS;
}


// void CN105Climate::statusChanged() {
//     ESP_LOGD(TAG, "hpStatusChanged ->");
//     this->current_temperature = currentStatus.roomTemperature;

//     ESP_LOGD(TAG, "t°: %f", currentStatus.roomTemperature);
//     ESP_LOGD(TAG, "operating: %d", currentStatus.operating);
//     ESP_LOGD(TAG, "compressor freq: %f", currentStatus.compressorFrequency);

//     this->updateAction();
//     this->publish_state();
// }

void CN105Climate::prepareInfoPacket(uint8_t* packet, int length) {
    ESP_LOGV(TAG, "preparing info packet...");

    memset(packet, 0, length * sizeof(uint8_t));

    for (int i = 0; i < INFOHEADER_LEN && i < length; i++) {
        packet[i] = INFOHEADER[i];
    }
    if (length > 3) {
        packet[3] = this->profile_->id();
    }
}

void CN105Climate::prepareSetPacket(uint8_t* packet, int length) {
    ESP_LOGV(TAG, "preparing Set packet...");
    memset(packet, 0, length * sizeof(uint8_t));

    for (int i = 0; i < HEADER_LEN && i < length; i++) {
        packet[i] = HEADER[i];
    }
    if (length > 3) {
        packet[3] = this->profile_->id();
    }
}

bool CN105Climate::writePacket(uint8_t* packet, int length, bool checkIsActive) {

    if ((this->isUARTReady_()) &&
        (this->isHeatpumpConnectionActive() || (!checkIsActive))) {

        ESP_LOGD(TAG, "writing packet...");
        this->hpPacketDebug(packet, length, "WRITE");

        for (int i = 0; i < length; i++) {
            this->get_hw_serial_()->write_byte((uint8_t)packet[i]);
        }

        // Prevent sending wantedSettings too soon after writing for example the remote temperature update packet
        this->lastSend = CUSTOM_MILLIS;
        return true;
    }

    // Nothing is saved. disconnectUART() releases the bus claim and the reconnect starts a fresh
    // handshake. The caller keeps its own wanted state queued; it is re-sent from loop() once
    // the connection is fully established (isHeatpumpConnected()).
    ESP_LOGW(TAG, "could not write as asked, because UART is not connected: reconnecting");
    this->reconnectUART();
    return false;
}

const char* CN105Climate::getModeSetting() {
    if (this->wantedSettings.mode) {
        return this->wantedSettings.mode;
    } else {
        return this->currentSettings.mode;
    }
}

const char* CN105Climate::getPowerSetting() {
    if (this->wantedSettings.power) {
        return this->wantedSettings.power;
    } else {
        return this->currentSettings.power;
    }
}

const char* CN105Climate::getVaneSetting() {
    if (this->wantedSettings.vane) {
        return this->wantedSettings.vane;
    } else {
        return this->currentSettings.vane;
    }
}

const char* CN105Climate::getWideVaneSetting() {
    return this->profile_->wide_vane_setting();
}

const char* CN105Climate::getFanSpeedSetting() {
    if (this->wantedSettings.fan) {
        return this->wantedSettings.fan;
    } else {
        return this->currentSettings.fan;
    }
}

float CN105Climate::getTemperatureSetting() {
    if (this->wantedSettings.temperature != -1.0) {
        return this->wantedSettings.temperature;
    } else {
        return this->currentSettings.temperature;
    }
}
const char* CN105Climate::getAirflowControlSetting() {
    if (this->wantedRunStates.airflow_control) {
        return this->wantedRunStates.airflow_control;
    } else {
        return this->currentRunStates.airflow_control;
    }
}
bool CN105Climate::getAirPurifierRunState() {
    if (this->wantedRunStates.air_purifier != this->currentRunStates.air_purifier) {
        return this->wantedRunStates.air_purifier;
    } else {
        return this->currentRunStates.air_purifier;
    }
}
bool CN105Climate::getNightModeRunState() {
    if (this->wantedRunStates.night_mode != this->currentRunStates.night_mode) {
        return this->wantedRunStates.night_mode;
    } else {
        return this->currentRunStates.night_mode;
    }
}
bool CN105Climate::getCirculatorRunState() {
    if (this->wantedRunStates.circulator != this->currentRunStates.circulator) {
        return this->wantedRunStates.circulator;
    } else {
        return this->currentRunStates.circulator;
    }
}


void CN105Climate::createPacket(uint8_t* packet) {
    prepareSetPacket(packet, PACKET_LEN);

    this->profile_->encode_control(packet);
    packet[21] = checkSum(packet, 21);
}

void CN105Climate::publishWantedSettingsStateToHA() {
    this->profile_->apply_wanted_settings();
    this->publish_state();
}

void CN105Climate::publishWantedRunStatesStateToHA() {
    this->profile_->apply_wanted_run_states();
}

void CN105Climate::sendWantedSettingsDelegate() {
    // Too old to still reflect what the user wants (link was down for a while): drop it.
    // The age is counted from the end of the debounce: checkPendingWantedSettings() only sends
    // after debounce_delay_, so a long debounce must not count as time spent queued.
    // The next poll resyncs the UI because currentSettings is reset on every new session.
    if (cn105_protocol::is_wanted_settings_expired(static_cast<uint32_t>(this->wantedSettings.lastChange),
                                                   CUSTOM_MILLIS, WANTED_SETTINGS_MAX_AGE_MS + this->debounce_delay_)) {
        ESP_LOGW(TAG, "Dropping wantedSettings queued for more than %u ms (+ %u ms debounce)",
                 (unsigned) WANTED_SETTINGS_MAX_AGE_MS, (unsigned) this->debounce_delay_);
        this->wantedSettings.resetSettings();
        this->bus_gate_.release();     // sendWantedSettings() claimed it before calling us
        this->publish_state();
        return;
    }

    this->lastSend = CUSTOM_MILLIS;
    // Any settings write (out of cycle, or the functions power recovery) may change the power: the
    // power saved from the last settings read is stale from now on.
    this->functions_snapshot_.discard();
    ESP_LOGI(TAG, "sending wantedSettings..");
    this->debugSettings("wantedSettings", wantedSettings);
    // and then we send the update packet
    uint8_t packet[PACKET_LEN] = {};
    this->createPacket(packet);

    if (!this->writePacket(packet, PACKET_LEN)) {
        // hasChanged stays true, hasBeenSent stays false: checkPendingWantedSettings() sends the
        // newest wanted state once the connection is back. Nothing was published optimistically.
        ESP_LOGW(TAG, "wantedSettings not sent, keeping them queued");
        return;
    }

    this->wantedSettings.hasBeenSent = true;
    this->hpPacketDebug(packet, 22, "WRITE_SETTINGS");

    this->publishWantedSettingsStateToHA();

    // as soon as the packet is sent, we reset the settings
    this->wantedSettings.resetSettings();

    // as we've just sent a packet to the heatpump, we let it time for process
    // this might not be necessary but, we give it a try because of issue #32
    // https://github.com/MitsubishiCN105ESPHome/MitsubishiCN105ESPHome/issues/32
    this->loopCycle.deferCycle();
}

/**
 * builds and send all an update packet to the heatpump
 *
 *
*/
void CN105Climate::sendWantedSettings() {
    if (this->isHeatpumpConnectionActive() && this->isUARTReady_()) {
        if (CUSTOM_MILLIS - this->lastSend > 300) {        // we don't want to send too many packets

            //this->cycleEnded();   // only if we let the cycle be interrupted to send wented settings

            if (!this->bus_gate_.begin(cn105::BusRequestKind::SET_SETTINGS, cn105::BusExpectedResponse::ACK, CUSTOM_MILLIS)) {
                ESP_LOGD(TAG, "will sendWantedSettings later because another request is waiting for its reply...");
                return;
            }

#ifdef USE_ESP32
            std::lock_guard<std::mutex> guard(wantedSettingsMutex);
            this->sendWantedSettingsDelegate();
#else
            this->emulateMutex("WRITE_SETTINGS", std::bind(&CN105Climate::sendWantedSettingsDelegate, this));

#endif

        } else {
            ESP_LOGD(TAG, "will sendWantedSettings later because we've sent one too recently...");
        }
    } else {
        this->reconnectIfConnectionLost();
    }
}

void CN105Climate::buildAndSendRequestPacket(int packetType) {
    // Legacy path kept temporarily if some callsites still pass packetType indices.
    // Map legacy indices to real codes and delegate to buildAndSendInfoPacket.
    uint8_t code = 0x02; // default to settings
    switch (packetType) {
    case 0: code = 0x02; break; // RQST_PKT_SETTINGS
    case 1: code = 0x03; break; // RQST_PKT_ROOM_TEMP
    case 2: code = 0x04; break; // RQST_PKT_UNKNOWN
    case 3: code = 0x05; break; // RQST_PKT_TIMERS
    case 4: code = 0x06; break; // RQST_PKT_STATUS
    case 5: code = 0x09; break; // RQST_PKT_STANDBY
    case 6: code = 0x42; break; // RQST_PKT_HVAC_OPTIONS
    default: code = 0x02; break;
    }
    this->buildAndSendInfoPacket(code);
}

bool CN105Climate::buildAndSendInfoPacket(uint8_t code) {
    // A soft-timeout can fire after a reconnect and continue a dead cycle: never poll
    // before the handshake has completed.
    if (!this->isHeatpumpConnected()) {
        return false;
    }
    if (!this->bus_gate_.begin(cn105::BusRequestKind::INFO_REQUEST, cn105::BusExpectedResponse::DATA,
                               CUSTOM_MILLIS, cn105::BusGate::kReplyTimeoutMs, code)) {
        ESP_LOGW(TAG, "Not sending info request 0x%02X: another request is waiting for its reply", code);
        return false;
    }
    // 0x02 starts a new settings read: the power saved from the previous one is stale until its reply.
    cn105::before_info_request(this->functions_snapshot_, code);
    uint8_t packet[PACKET_LEN] = {};
    createInfoPacket(packet, code);
    // false -> lambda ends the cycle
    return this->writePacket(packet, PACKET_LEN);
}

void CN105Climate::buildAndSendRequestsInfoPackets() {
    if (this->isHeatpumpConnected()) {
        ESP_LOGV(LOG_UPD_INT_TAG, "triggering infopacket because of update interval tick");
        ESP_LOGV("CONTROL_WANTED_SETTINGS", "hasChanged is %s", wantedSettings.hasChanged ? "true" : "false");
        this->loopCycle.cycleStarted();
        this->functions_write_retry_.cycle_started();   // a failed write may be retried after this cycle
        this->nbCycles_++;
        // Envoie la première requête activable (la liste est enregistrée une fois au constructeur)
        this->scheduler_.send_next_after(0x00); // 0x00 -> start, pick first eligible
    } else {
        this->reconnectIfConnectionLost();
    }
}

void CN105Climate::createInfoPacket(uint8_t* packet, uint8_t code) {
    ESP_LOGD(TAG, "creating Info packet");
    prepareInfoPacket(packet, PACKET_LEN);

    // directly set requested info code (0x02, 0x03, 0x06, 0x09, 0x42, ...)
    packet[5] = code;

    // add the checksum
    uint8_t chkSum = checkSum(packet, 21);
    packet[21] = chkSum;
}


bool CN105Climate::sendRemoteTemperaturePacket(float temperature) {
    if (!this->profile_->allow_operation(cn105::ProfileFeature::REMOTE_TEMPERATURE)) return false;

    // Build and send the remote temperature packet (0x07) without affecting watchdog/keep-alive timers

    // Debounce logic: avoid flooding the bus with identical temperature values
    // Only skip if: same temperature AND sent recently (within half of keep-alive interval, min 5s)
    uint32_t now = CUSTOM_MILLIS;
    uint32_t min_interval = this->remote_temp_keepalive_interval_ms_ > 0
        ? std::max(this->remote_temp_keepalive_interval_ms_ / 2, (uint32_t)5000)
        : 5000;  // Default 5s if keep-alive disabled

    bool temp_changed = (temperature != this->last_remote_temp_sent_);
    uint32_t elapsed = now - this->last_remote_temp_send_ms_;

    if (!temp_changed && elapsed < min_interval) {
        // Debounce: skip this send
        this->remote_temp_debounce_skip_count_++;

        // Detect conflicting heartbeat pattern: multiple rapid calls with same value
        // After 3 consecutive skips, warn the user (only once)
        // Only show warning if keep-alive is enabled - if disabled, manual heartbeat is intentional
        if (this->remote_temp_debounce_skip_count_ >= 3 &&
            !this->remote_temp_heartbeat_warning_shown_ &&
            this->remote_temp_keepalive_interval_ms_ > 0) {
            this->remote_temp_heartbeat_warning_shown_ = true;
            ESP_LOGW(LOG_REMOTE_TEMP,
                "Detected repeated remote temperature calls with unchanged value (%.1f). "
                "If you have a manual heartbeat/interval in YAML, consider removing it - "
                "the built-in keep-alive (every %lu ms) handles this automatically. "
                "See 'remote_temperature_keepalive_interval' option in documentation.",
                temperature, (unsigned long)this->remote_temp_keepalive_interval_ms_);
        }

        ESP_LOGD(LOG_REMOTE_TEMP, "Debounce: skipping remote temp send (same value %.1f, %lu ms since last send, min interval %lu ms, skip #%d)",
            temperature, (unsigned long)elapsed, (unsigned long)min_interval, this->remote_temp_debounce_skip_count_);
        return false;
    }

    if (!this->bus_gate_.begin(cn105::BusRequestKind::SET_REMOTE_TEMPERATURE, cn105::BusExpectedResponse::ACK, now,
            cn105::BusGate::own_request_timeout_ms(this->is_pac_passthrough()))) {
        ESP_LOGW(LOG_REMOTE_TEMP, "Not sending remote temperature: another request is waiting for its reply");
        shouldSendExternalTemperature_ = true;
        return false;
    }

    // Reset debounce skip counter on successful send
    this->remote_temp_debounce_skip_count_ = 0;

    uint8_t packet[PACKET_LEN] = {};

    prepareSetPacket(packet, PACKET_LEN);

    this->profile_->encode_remote_temperature(packet, temperature);
    // add the checksum
    uint8_t chkSum = checkSum(packet, 21);
    packet[21] = chkSum;

    ESP_LOGD(LOG_REMOTE_TEMP, "Sending remote temperature packet... -> %.1f%s",
        temperature, temp_changed ? " (changed)" : " (keep-alive)");
    // In passthrough the heat pump is only addressed every keep-alive interval, which can
    // exceed isHeatpumpConnectionActive()'s window, and that check would trigger a reconnect.
    if (!writePacket(packet, PACKET_LEN, !this->is_pac_passthrough())) {
        ESP_LOGW(LOG_REMOTE_TEMP, "Not sending remote temperature, keeping them queued");
        this->shouldSendExternalTemperature_ = true;
        return false;
    }

    // Update debounce tracking
    this->last_remote_temp_send_ms_ = now;
    this->last_remote_temp_sent_ = temperature;
    return true;
}

void CN105Climate::sendRemoteTemperature() {
    // The flag stays set while another request is waiting, so the send is retried.
    if (!this->bus_gate_.is_idle(CUSTOM_MILLIS)) {
        return;
    }
    this->shouldSendExternalTemperature_ = false;

    // Send the packet
    this->sendRemoteTemperaturePacket(this->remoteTemperature_);
}

void CN105Climate::sendWantedRunStates() {
    if (!this->profile_->allow_operation(cn105::ProfileFeature::AUXILIARY_CONTROLS)) {
        this->wantedRunStates.resetSettings();
        return;
    }

    if (!this->bus_gate_.begin(cn105::BusRequestKind::SET_RUN_STATES, cn105::BusExpectedResponse::ACK, CUSTOM_MILLIS)) {
        ESP_LOGD(LOG_SET_RUN_STATE, "Will send run states later: another request is waiting for its reply");
        return;
    }

    uint8_t packet[PACKET_LEN] = {};

    prepareSetPacket(packet, PACKET_LEN);

    this->profile_->encode_run_states(packet);
    // Add the checksum
    uint8_t chkSum = checkSum(packet, 21);
    packet[21] = chkSum;
    ESP_LOGD(LOG_SET_RUN_STATE, "Sending set run state package (0x08)");
    if (!writePacket(packet, PACKET_LEN)) {
        ESP_LOGW(LOG_SET_RUN_STATE, "Run states not sent, keeping them queued");
        // hasChanged stays true -> retried by loop()
        return;
    }

    this->publishWantedRunStatesStateToHA();
    this->wantedRunStates.resetSettings();
    this->loopCycle.deferCycle();
}

void CN105Climate::handleHeatpumpAck() {
    const std::optional<cn105::BusRequestKind> completed_kind = this->bus_gate_.complete(cn105::BusResponse::ACK, CUSTOM_MILLIS);
    if (!completed_kind.has_value()) {
        ESP_LOGD(LOG_ACK, "Ignoring ack: no request is waiting for it");
        return;
    }
    switch (*completed_kind) {
    case cn105::BusRequestKind::SET_FUNCTIONS_PART1:
        this->sendSecondFunctionsPacket();
        break;
    case cn105::BusRequestKind::SET_FUNCTIONS_PART2:
        // step 3 done: step 4 reads the table back. It claims the bus in this same call.
        this->functions_write_stage_ = FunctionsWriteStage::READ_AFTER;
        this->sendFunctionsReadPart1();
        break;
    case cn105::BusRequestKind::FUNCTIONS_RESTORE_POWER:
        ESP_LOGD(TAG, "functions power restored");
        this->finishFunctionsRestore();
        break;
    default:
        this->updateSuccess();
        break;
    }
}

void CN105Climate::sendFunctionsSettingsSavePower() {
    // Claim the bus now and hold it through the gap, so no poll or settings write can start in it.
    if (!cn105::begin_claim(this->bus_gate_, cn105::functions_claim::save_power(), CUSTOM_MILLIS)) {
        ESP_LOGE(TAG, "BUG: setFunctions aborted, the bus is claimed by another request (see bus_gate.h)");
        this->failFunctionsWrite();
        return;
    }
    static const char* const kFunctionsSaveTimer = "functions_save";
    this->set_timeout(kFunctionsSaveTimer, RequestScheduler::RESPONSE_GAP_MS, [this]() {
        // A reconnect during the gap released the claim (disconnectUART). Nothing was written to the
        // unit yet: abort, the write is tried again once the link is back.
        if (!this->isHeatpumpConnected() ||
            this->bus_gate_.outstanding_kind() != cn105::BusRequestKind::FUNCTIONS_SAVE_POWER) {
            ESP_LOGW(TAG, "setFunctions aborted: link was reset before the power could be saved");
            this->failFunctionsWrite();
            return;
        }
        ESP_LOGD(TAG, "sending a setFunctions settings read (power to save)");
        uint8_t packet[PACKET_LEN] = {};
        this->createInfoPacket(packet, cn105::kFunctionsSettingsCode);
        // like any 0x02: the previous save is stale until this one's reply
        this->functions_snapshot_.discard();
        if (!this->writePacket(packet, PACKET_LEN)) {
            this->failFunctionsWrite();
        }
    });
}

void CN105Climate::sendFirstFunctionsPacket() {
    // No power guard here: it was made before step 2 (the first packet of the access), and the save stays
    // valid until the sequence ends because nothing else can write in between.
    // Claim the bus now and hold it through the gap, so no poll or settings write can start in it.
    if (!this->bus_gate_.begin(cn105::BusRequestKind::SET_FUNCTIONS_PART1, cn105::BusExpectedResponse::ACK, CUSTOM_MILLIS)) {
        ESP_LOGE(TAG, "BUG: setFunctions part 1 not sent, the bus is claimed by another request (see bus_gate.h)");
        this->abortFunctionsWrite();
        return;
    }
    static const char* const kFunctionsPart1Timer = "functions_part1";
    this->set_timeout(kFunctionsPart1Timer, RequestScheduler::RESPONSE_GAP_MS, [this]() {
        // A reconnect during the gap released the claim (disconnectUART): the session the saved
        // power belonged to is gone, and part 1 must not reach a unit in a new session.
        if (!this->isHeatpumpConnected() ||
            this->bus_gate_.outstanding_kind() != cn105::BusRequestKind::SET_FUNCTIONS_PART1) {
            ESP_LOGW(TAG, "setFunctions part 1 dropped: link was reset after the power was saved");
            this->abortFunctionsWrite();
            return;
        }
        ESP_LOGD(TAG, "sending a setFunctions packet part 1");
        if (!writePacket(this->functions_first_packet_, PACKET_LEN)) {
            this->abortFunctionsWrite();
        }
    });
}

void CN105Climate::sendSecondFunctionsPacket() {
    // No power check here: it was made before part 1, and a write must not be left half done.
    // Claim the bus now and hold it through the gap, so no poll or settings write can start in it.
    if (!this->bus_gate_.begin(cn105::BusRequestKind::SET_FUNCTIONS_PART2, cn105::BusExpectedResponse::ACK, CUSTOM_MILLIS)) {
        ESP_LOGE(TAG, "BUG: setFunctions part 2 not sent, the bus is claimed by another request (see bus_gate.h)");
        this->abortFunctionsWrite();
        return;
    }
    static const char* const kFunctionsPart2Timer = "functions_part2";
    this->set_timeout(kFunctionsPart2Timer, RequestScheduler::RESPONSE_GAP_MS, [this]() {
        // A reconnect during the gap released the claim (disconnectUART): the session this
        // part 1 belonged to is gone, and part 2 must not reach a unit that never saw part 1.
        if (!this->isHeatpumpConnected() ||
            this->bus_gate_.outstanding_kind() != cn105::BusRequestKind::SET_FUNCTIONS_PART2) {
            ESP_LOGW(TAG, "setFunctions part 2 dropped: link was reset after part 1");
            this->abortFunctionsWrite();
            return;
        }
        ESP_LOGD(TAG, "sending a setFunctions packet part 2");
        if (!this->writePacket(this->functions_second_packet_, PACKET_LEN)) {
            // Part 1 was already acknowledged: the unit may hold a half-applied write. Try the write again.
            this->abortFunctionsWrite();
        }
    });
}

// Steps 2 and 4 of a write: read the unit's functions table (0x20 -> 0x22) into the in-memory copy.
// Like every step, each packet claims the bus in the call that handled the previous reply or timeout,
// and holds it through the idle gap, so nothing else can write in the sequence.
void CN105Climate::sendFunctionsReadPart1() {
    // canSend guard: 0x20 of step 2 is the first packet of the access, so the immediately previous
    // settings read must have succeeded. Step 4 is inside the access and is not checked again.
    if (this->functions_write_stage_ == FunctionsWriteStage::READ_BEFORE &&
        !cn105::can_send_functions_packet(this->functions_snapshot_)) {
        ESP_LOGW(TAG, "setFunctions aborted: failed to save power state");
        this->abortFunctionsWrite();
        return;
    }
    if (!cn105::begin_claim(this->bus_gate_, cn105::functions_claim::read_part1(), CUSTOM_MILLIS)) {
        ESP_LOGE(TAG, "BUG: setFunctions table read (0x20) not sent, the bus is claimed by another request (see bus_gate.h)");
        this->abortFunctionsWrite();
        return;
    }
    static const char* const kFunctionsReadPart1Timer = "functions_read1";
    this->set_timeout(kFunctionsReadPart1Timer, RequestScheduler::RESPONSE_GAP_MS, [this]() {
        // A reconnect during the gap released the claim (disconnectUART): the session is gone.
        if (!this->isHeatpumpConnected() ||
            this->bus_gate_.outstanding_kind() != cn105::BusRequestKind::FUNCTIONS_READ_PART1) {
            ESP_LOGW(TAG, "setFunctions table read (0x20) dropped: link was reset");
            this->abortFunctionsWrite();
            return;
        }
        ESP_LOGD(TAG, "sending a setFunctions table read (0x20)");
        uint8_t packet[PACKET_LEN] = {};
        this->createInfoPacket(packet, FUNCTIONS_GET_PART1);
        if (!this->writePacket(packet, PACKET_LEN)) {
            this->abortFunctionsWrite();
        }
    });
}

void CN105Climate::sendFunctionsReadPart2() {
    if (!cn105::begin_claim(this->bus_gate_, cn105::functions_claim::read_part2(), CUSTOM_MILLIS)) {
        ESP_LOGE(TAG, "BUG: setFunctions table read (0x22) not sent, the bus is claimed by another request (see bus_gate.h)");
        this->abortFunctionsWrite();
        return;
    }
    static const char* const kFunctionsReadPart2Timer = "functions_read2";
    this->set_timeout(kFunctionsReadPart2Timer, RequestScheduler::RESPONSE_GAP_MS, [this]() {
        if (!this->isHeatpumpConnected() ||
            this->bus_gate_.outstanding_kind() != cn105::BusRequestKind::FUNCTIONS_READ_PART2) {
            ESP_LOGW(TAG, "setFunctions table read (0x22) dropped: link was reset");
            this->abortFunctionsWrite();
            return;
        }
        ESP_LOGD(TAG, "sending a setFunctions table read (0x22)");
        uint8_t packet[PACKET_LEN] = {};
        this->createInfoPacket(packet, FUNCTIONS_GET_PART2);
        if (!this->writePacket(packet, PACKET_LEN)) {
            this->abortFunctionsWrite();
        }
    });
}

// A table read inside a write was answered (the bus claim for it is already completed).
void CN105Climate::onFunctionsReadReply(uint8_t code) {
    this->hpPacketDebug(this->parser_.raw(), this->parser_.frame_size(),
                        code == FUNCTIONS_GET_PART1 ? "RX 0x20" : "RX 0x22");
    // Refreshes the in-memory table (this->functions) with what the unit holds. A payload the profile
    // declines (all zeros, too short) is a failed step: there is no table to write on top of.
    if (!this->profile_->decode_functions(code, this->data, this->parser_.data_length())) {
        ESP_LOGW(LOG_FUNCTIONS_TAG, "setFunctions aborted: the unit's functions table (0x%02X) was declined", code);
        this->abortFunctionsWrite();
        return;
    }
    if (code == FUNCTIONS_GET_PART1) {
        this->sendFunctionsReadPart2();
    } else if (this->functions_write_stage_ == FunctionsWriteStage::READ_BEFORE) {
        this->writeFunctionsTable();               // step 2 done -> step 3
    } else if (this->functions_write_stage_ == FunctionsWriteStage::READ_AFTER) {
        this->completeFunctionsReadBack();         // step 4 done -> step 5
    }
}

// Step 3: the table was just refreshed from the unit. Put ONLY the codes the user changed on top of it
// and write it back (0x1F -> 0x21).
void CN105Climate::writeFunctionsTable() {
    this->functions_write_stage_ = FunctionsWriteStage::WRITE;
    if (!this->functions_edits_.apply(this->functions)) {
        // An edit the table rejects (code or value out of range, or a code this unit's table does not
        // hold) can never be written: writing the rest would report a success that did not happen, and
        // another attempt would fail the same way. Give up now (the power still goes back).
        ESP_LOGW(LOG_FUNCTIONS_TAG, "setFunctions aborted: a changed code or value is invalid or not in the unit's table");
        this->giveUpFunctionsWrite();
        this->beginFunctionsRestore(0);
        return;
    }
    prepareSetPacket(this->functions_first_packet_, PACKET_LEN);
    prepareSetPacket(this->functions_second_packet_, PACKET_LEN);
    if (!this->profile_->encode_functions(this->functions_first_packet_, this->functions_second_packet_, this->functions)) {
        ESP_LOGW(LOG_FUNCTIONS_TAG, "setFunctions aborted: the functions table could not be encoded");
        this->abortFunctionsWrite();
        return;
    }
    this->functions_first_packet_[21] = checkSum(this->functions_first_packet_, 21);
    this->functions_second_packet_[21] = checkSum(this->functions_second_packet_, 21);
    // The unit is about to change. The step 2 replies refilled the PAC cache with the values from before the
    // write: stop answering the controller's function GETs from it until step 4's replies refill it.
    // (If step 4 fails they stay unanswered, rather than stale, until the next successful read.)
    this->invalidatePacCacheEntry(FUNCTIONS_GET_PART1);
    this->invalidatePacCacheEntry(FUNCTIONS_GET_PART2);
    this->sendFirstFunctionsPacket();
}

// Step 3 got no ack (part 1 or part 2): the unit may hold half of the write. Go on to step 4 so the
// in-memory copy shows what it really holds. The attempt is counted as failed once step 4 is over.
// Called from checkBusTimeout, which already freed the bus: step 4 claims it in this same call.
void CN105Climate::onFunctionsWriteNotAcked() {
    ESP_LOGW(TAG, "No ack for setFunctions: reading the table back");
    this->functions_write_part_failed_ = true;
    this->functions_write_stage_ = FunctionsWriteStage::READ_AFTER;
    this->sendFunctionsReadPart1();
}

// Step 4 done: the in-memory copy holds what the unit holds. Then step 5, the power restore.
// The entities and the functions text sensor are updated only when the write succeeded: a failed attempt
// keeps "Operation pending, please wait." while it is retried, and "Operation failed." once given up.
void CN105Climate::completeFunctionsReadBack() {
    if (this->functions_write_part_failed_) {
        // Step 3 got no ack: counted only now, after the read back
        ESP_LOGW(TAG, "setFunctions: step 3 got no ack, table read back");
        this->failFunctionsWrite();
    } else {
        ESP_LOGD(TAG, "setFunctions complete");
        // The unit acknowledged the write: does the table read back hold what was written?
        this->functions_edits_.check_read_back(
            this->functions, [](int code, int written, int read_back) {
                ESP_LOGW(LOG_FUNCTIONS_TAG, "setFunctions: code %d reads back as %d, but %d was written",
                         code, read_back, written);
            });
        this->functions_write_retry_.succeeded();
        this->functions_edits_.write_done();
        this->endFunctionsWriteAttempt();
        // the read back replaces "Operation pending, please wait." and shows what the unit holds
        this->functionsArrived();
    }
    // Step 5: no check afterwards, and nothing is retried. Claims the bus in this same call.
    this->beginFunctionsRestore(0);
}

void CN105Climate::endFunctionsWriteAttempt() {
    this->functions_write_in_flight_ = false;
    this->functions_write_stage_ = FunctionsWriteStage::NONE;
    this->functions_write_part_failed_ = false;
}

// A failure in a write sequence (lost reply or ack, reset link, busy bus, table declined): the unit may
// have been switched off by the access, so the power goes back on.
void CN105Climate::abortFunctionsWrite() {
    this->failFunctionsWrite();
    this->beginFunctionsRestore(0);
}

void CN105Climate::requestFunctionsWrite() {
    this->functions_write_retry_.requested();
    this->isSetFunctions_ = true;
}

void CN105Climate::failFunctionsWrite() {
    if (!this->functions_write_in_flight_) {
        return;  // this attempt was already counted
    }
    this->endFunctionsWriteAttempt();
    if (this->functions_write_retry_.failed()) {
        ESP_LOGW(TAG, "setFunctions failed, trying again after the next cycle");
        this->isSetFunctions_ = true;   // retried from loop()
        return;
    }
    ESP_LOGE(TAG, "setFunctions failed %u times, giving up", FUNCTIONS_MAX_ATTEMPTS);
    this->isSetFunctions_ = false;
    this->functions_edits_.clear();     // what the unit really holds is shown by the next publish of the table
    // Shows "Operation failed." until the table is published again: by the next successful write
    // (its step 4) or the next read. Nothing schedules a read for it.
    this->publishFunctionsFailed();
}

// A failure that trying again cannot change (an edit for a code the unit's table does not hold): no more
// attempts. Ends like the last failed attempt does, with "Operation failed.". The caller restores the power.
void CN105Climate::giveUpFunctionsWrite() {
    if (!this->functions_write_in_flight_) {
        return;  // this attempt was already counted
    }
    this->endFunctionsWriteAttempt();
    ESP_LOGE(TAG, "setFunctions given up: trying again would fail the same way");
    this->functions_write_retry_.give_up();
    this->isSetFunctions_ = false;
    this->functions_edits_.clear();
    this->publishFunctionsFailed();
}

void CN105Climate::publishFunctionsFailed() {
    if (this->Functions_sensor_ != nullptr) {
        this->Functions_sensor_->publish_state("Operation failed.");
    }
}

// Send the saved power now. Restoring means: turn the unit on only if it was on before the functions
// packets. The access is assumed to have switched it off, so there is no check first: a power-on write
// for a unit that is already on does nothing. A unit that was off is left off.
// Called after the last functions packet is answered and after any failure of the sequence.
// Does nothing unless restore_state_after_functions is on (nothing was saved).
// The write is forced right away, like the functions packets themselves: it is not queued in
// wantedSettings, so a refused claim or a link reset simply means there is nothing to send later.
//
// Bus discipline (see bus_gate.h): this is always called from the handler of the previous packet's
// reply, soft timeout or bus timeout (last functions packet answered, a lost reply or ack, a failed
// step, a settings reply that still says OFF), and the claim below is made in that same call. The previous
// request is complete or lost by then, no reply to it can still be on its way (the timeout is long enough),
// and nothing else can write in between: loop() starts nothing while a cycle runs, and the cycle is held
// while this restore is in flight. That hold is bounded (FUNCTIONS_HOLD_TIMEOUT_MS, longer than the bus
// reply timeout): the normal end is the restore's ack, or the bus timeout if the ack is lost; the hold
// timeout is only a last resort, and by then the restore's claim has expired. So the claim cannot fail,
// and there is nothing to queue.
bool CN105Climate::beginFunctionsRestore(uint8_t resumeCode) {
    // Consumes the power saved from the settings read: the access is over, the next one needs a fresh read.
    const auto restore = this->functions_snapshot_.take_restore(
        cn105::changes_power(this->wantedSettings), CUSTOM_MILLIS);
    if (!restore.restore) {
        return false;  // option off, nothing saved, unit was off, or the user changed power
    }
    ESP_LOGW(LOG_FUNCTIONS_TAG, "Functions access done, switching the unit back on");
    return this->startFunctionsPowerRestore(restore.power, resumeCode);
}

bool CN105Climate::startFunctionsPowerRestore(const char* power, uint8_t resumeCode) {
    // Claim the bus now and hold it through the gap, so no poll or settings write can start in it.
    if (!cn105::begin_claim(this->bus_gate_, cn105::functions_claim::restore_power(), CUSTOM_MILLIS)) {
        // Cannot happen with the sequencing above: another request outstanding here is a bug in the sequence.
        ESP_LOGE(LOG_FUNCTIONS_TAG, "BUG: power restore not sent, the bus is claimed by another request (see bus_gate.h). Unit may be left powered off");
        return false;
    }
    this->functions_restore_resume_code_ = resumeCode;

    static const char* const kFunctionsRestoreTimer = "functions_restore";
    this->set_timeout(kFunctionsRestoreTimer, RequestScheduler::RESPONSE_GAP_MS, [this, power]() {
        if (!this->isHeatpumpConnected() ||
            this->bus_gate_.outstanding_kind() != cn105::BusRequestKind::FUNCTIONS_RESTORE_POWER) {
            // link was reset: the session the power was saved in is gone, nothing is sent in the next one
            ESP_LOGW(LOG_FUNCTIONS_TAG, "Power restore dropped: link was reset");
            this->functions_restore_resume_code_ = 0;
            return;
        }
        this->writeFunctionsPowerRestore(power);
    });
    return true;
}

// Write a settings packet that sets the power and nothing else. It is built from a local copy of
// the wanted settings holding only the power, and wantedSettings is put back as it was: nothing is queued.
void CN105Climate::writeFunctionsPowerRestore(const char* power) {
    uint8_t packet[PACKET_LEN] = {};
    {
#ifdef USE_ESP32
        std::lock_guard<std::mutex> guard(this->wantedSettingsMutex);
#endif
        const auto previous = this->wantedSettings;
        this->wantedSettings.resetSettings();
        // resetSettings() keeps the last user vane so that later SET packets re-send it. Here it would
        // make this packet set the vane too, overriding a change made with the IR remote since.
        // `previous` below puts it back for the packets that do want it.
        this->wantedSettings.clearLastUserSettings();
        this->wantedSettings.power = power;
        this->createPacket(packet);
        this->wantedSettings = previous;
    }
    ESP_LOGI(LOG_FUNCTIONS_TAG, "sending the functions power restore (power=%s)", power);
    this->hpPacketDebug(packet, PACKET_LEN, "WRITE_POWER_RESTORE");
    if (!this->writePacket(packet, PACKET_LEN)) {
        // the link was reset (reconnectUART released the claim): the power is not queued for later
        ESP_LOGW(LOG_FUNCTIONS_TAG, "Power restore not written, link is being reset");
        return;
    }
    // as with any settings write, give the unit time to process it (issue #32)
    this->loopCycle.deferCycle();
}

// The power restore is over (acked or lost): give the bus back to what was waiting for it.
void CN105Climate::finishFunctionsRestore() {
    const uint8_t resume_code = this->functions_restore_resume_code_;
    this->functions_restore_resume_code_ = 0;
    // carry on with the rest of the cycle if it is still held (resume_after() ignores it when the hold
    // already timed out or the link was reset). A write holds no cycle.
    if (resume_code != 0 && this->loopCycle.isCycleRunning() && this->isHeatpumpConnected()) {
        this->scheduler_.resume_after(resume_code);
    }
}

// 0x02 at the start of a write: the power saved is the one this reply reports. Without a known
// power nothing can be restored, so the write is aborted and tried again.
void CN105Climate::onFunctionsSavePowerReply() {
    // decoding the reply saves the power it reported (getSettingsFromResponsePacket)
    this->getSettingsFromResponsePacket();
    if (!this->functions_snapshot_.valid()) {
        ESP_LOGW(TAG, "setFunctions aborted: the power could not be saved");
        this->failFunctionsWrite();
        return;
    }
    this->sendFunctionsReadPart1();   // step 2, guarded by the save just made
}
