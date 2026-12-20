#include "cn105.h"
#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif

using namespace esphome;

/**
 * This method is call by the esphome framework to initialize the component
 * We don't try to connect to the heater here because errors could not be logged fine because the
 * UART is used for communication with the heatpump
 * setupUART will handle the
*/
void CN105Climate::setup() {

    ESP_LOGD(TAG, "Component initialization: setup call");
    ESP_LOGI(TAG, "CN105 protocol profile: 0x%02X (%s)", this->profile_->id(), this->profile_->name());
    this->boot_ms_ = CUSTOM_MILLIS;
    this->current_temperature = NAN;
    this->target_temperature = NAN;
    this->target_temperature_low = NAN;
    this->target_temperature_high = NAN;
    this->fan_mode = climate::CLIMATE_FAN_OFF;
    this->swing_mode = climate::CLIMATE_SWING_OFF;
    this->parser_.reset();
    this->lastResponseMs = CUSTOM_MILLIS;

    // initialize diagnostic stats
    this->nbCompleteCycles_ = 0;
    this->nbCycles_ = 0;
    this->nbHeatpumpConnections_ = 0;

    // Register info requests here to ensure all dependencies (like hardware_settings) are ready
    this->registerInfoRequests();

    ESP_LOGI(TAG, "tx_pin: %d rx_pin: %d", this->tx_pin_, this->rx_pin_);
    //ESP_LOGI(TAG, "remote_temp_timeout is set to %lu", this->remote_temp_timeout_);
    log_info_uint32(TAG, "remote_temp_timeout is set to ", this->remote_temp_timeout_);
    //ESP_LOGI(TAG, "debounce_delay is set to %lu", this->debounce_delay_);
    log_info_uint32(TAG, "debounce_delay is set to ", this->debounce_delay_);

    // IMPORTANT: do not initiate the UART/CN105 connection in setup().
    // We start the sequence in loop() to avoid missing the first OTA logs.

    // Initialize the internal flag based on the static configuration provided by YAML/Python
    this->supports_dual_setpoint_ = cn105_traits_requires_two_point(this->traits_);
    ESP_LOGI(TAG, "Dual setpoint support configured: %s", this->supports_dual_setpoint_ ? "YES" : "NO");
    ESP_LOGI(TAG, "Horizontal vanes configured: %d", this->horizontal_vanes_);

    // Restore a previously-saved HEAT_COOL band (opt-in) before the first settings read,
    // so the profile reconciliation keeps HEAT_COOL instead of falling back to AUTO.
    this->restore_setpoint_state_();
}


/**
 * @brief Executes the main loop for the CN105Climate component.
 * This function is called repeatedly in the main program loop.
 */
void CN105Climate::loop() {
    // Bootstrap connection CN105 (UART + CONNECT) from loop()
    this->maybe_start_connection_();
    // Collect expired requests before processInputPac() can claim the bus over them,
    // otherwise the timeout is never counted.
    this->checkBusTimeout();
    // before updatePacPassthroughState(), which reads the result
    this->updateHaAvailability();
    // always drain the PAC UART, even before the HP is connected
    this->processInputPac();
    this->updatePacPassthroughState();

    // Inform user about report_when_idle property if not configured, but only if compressor frequency sensor is configured.
    // Wait for UART to be ready so log messages appear via OTA update.
    if (!this->compressor_frequency_report_when_idle_warning_shown_ &&
        (this->compressor_frequency_sensor_ != nullptr) &&
        (this->isUARTReady_())) {
        ESP_LOGW("Decoder",
            "Compressor frequency sensor configured in YAML without report_when_idle property. "
            "It is recommended to set true for multi-head systems sharing an outdoor unit, "
            "false for models with a noisy readings such as PAA/PUZ.");
        this->compressor_frequency_report_when_idle_warning_shown_ = true;
    }

    // As long as the connection is not successful, we do not launch ANY cycle/write (otherwise it short-circuits the delay).
    // We still continue to read/process the input in order to detect 0x7A/0x7B (connection success).
    // In PAC passthrough the upstream controller owns the bus: no polling, no writes.
    const bool can_talk_to_hp = this->isHeatpumpConnected() && !this->is_pac_passthrough();
    // Only one request may wait for a reply at a time. While one does, nothing new is sent and
    // the pending work is retried on a later pass.
    const bool bus_idle = this->bus_gate_.is_idle(CUSTOM_MILLIS);

    if (!this->processInput()) {                                            // if we don't get any input: no read op
        if (can_talk_to_hp) {
            if ((this->wantedSettings.hasChanged) && (!this->loopCycle.isCycleRunning()) && bus_idle) {
                this->checkPendingWantedSettings();
            } else if ((this->wantedRunStates.hasChanged) && (!this->loopCycle.isCycleRunning()) && bus_idle) {
                this->checkPendingWantedRunStates();
            } else if ((this->isSetFunctions_) && this->functions_write_retry_.may_start() &&
                       (!this->loopCycle.isCycleRunning()) && bus_idle) {
                this->isSetFunctions_ = false;
                if (!this->profile_->allow_operation(cn105::ProfileFeature::AUXILIARY_CONTROLS)) {
                    this->isGetFunctions_ = false;
                } else {
                    this->setFunctions();
                }
            } else {
                if (this->loopCycle.isCycleRunning()) {                         // if we are  running an update cycle
                    if (this->loopCycle.checkTimeout(this->update_interval_)) {
                        const InfoRequest* stalled = this->scheduler_.awaiting_request();
                        if (stalled != nullptr) {
                            ESP_LOGW(LOG_CYCLE_TAG, "No reply to %s (0x%02X) before the cycle timeout",
                                stalled->description, stalled->code);
                        }

                        // Invalidate the dead cycle's pending gap timer (after reading `stalled`)
                        this->scheduler_.reset_pending();
                        // ...and a restore check still in flight must not resume that dead cycle
                        this->functions_restore_resume_code_ = 0;

                        // A timed-out cycle never reaches terminateCycle(), the only other place the remote
                        // temperature is sent. Without this, a unit that keeps missing a request keeps the
                        // last remote temperature it received for as long as the cycles keep timing out.
                        if (this->shouldSendExternalTemperature_) {
                            this->set_timeout("remote_temp_after_timeout", RequestScheduler::RESPONSE_GAP_MS, [this]() {
                                // In passthrough the flag is left for sendRemoteTemperatureDuringPassthrough(),
                                // which knows to fall back to the controller's temperature.
                                if (this->isHeatpumpConnected() && this->shouldSendExternalTemperature_ &&
                                    !this->is_pac_passthrough()) {
                                    this->sendRemoteTemperature();
                                }
                            });
                        }
                    }
                } else { // we are not running a cycle
                    if (this->loopCycle.hasUpdateIntervalPassed(this->get_update_interval()) && bus_idle) {
                        // a read waits for a pending write: it would overwrite the values to be written
                        if (this->isGetFunctions_ && !this->isSetFunctions_) {
                            if (this->profile_->allow_operation(cn105::ProfileFeature::AUXILIARY_CONTROLS)) {
                                // Reactivate requests 0x20/0x22 and bypass interval timers.
                                // This must be done before starting a new cycle to prevent a race hazard of
                                // request 0x22 occurring before request 0x20.
                                // Reads given up on stay disabled until the user asks again.
                                this->functions_reads_.enable(this->scheduler_);
                            }
                            this->isGetFunctions_ = false;
                        }
                        this->buildAndSendRequestsInfoPackets();            // initiate an update cycle with this->cycleStarted();
                    }
                }
            }
        }
    }
}

void CN105Climate::maybe_start_connection_() {
    switch (state_) {
        case DriverState::BOOT: {
#ifdef USE_WIFI
            if (this->wifi_wait_timeout_ms_ != 0 && wifi::global_wifi_component != nullptr && !wifi::global_wifi_component->is_connected()) {
                this->transition_to_(DriverState::WAIT_WIFI);
                ESP_LOGI(LOG_CONN_TAG, "Bootstrap: waiting for WiFi before UART init and CONNECT (max %" PRIu32 "ms)", this->wifi_wait_timeout_ms_);
                return;
            }
#endif
            // WiFi ready, wait is zero, or no WiFi — check grace delay
            this->transition_to_(DriverState::WAIT_GRACE);
            ESP_LOGI(LOG_CONN_TAG, "Bootstrap: grace delay %" PRIu32 "ms to let the OTA log stream attach", this->conn_bootstrap_delay_ms_);
            return;
        }

        case DriverState::WAIT_WIFI: {
#ifdef USE_WIFI
            if (wifi::global_wifi_component != nullptr && !wifi::global_wifi_component->is_connected()) {
                if (CUSTOM_MILLIS - this->boot_ms_ < this->wifi_wait_timeout_ms_) {
                    return;  // still waiting
                }
                ESP_LOGW(LOG_CONN_TAG, "Bootstrap: WiFi still down after %" PRIu32 "ms, starting CN105 anyway (grace delay skipped)", this->wifi_wait_timeout_ms_);
                this->setupUART();
                this->sendFirstConnectionPacket();
                return;
            }
#endif
            this->transition_to_(DriverState::WAIT_GRACE);
            ESP_LOGI(LOG_CONN_TAG, "Bootstrap: WiFi connected, grace delay %" PRIu32 "ms", this->conn_bootstrap_delay_ms_);
            return;
        }

        case DriverState::WAIT_GRACE: {
            const uint32_t elapsed = CUSTOM_MILLIS - this->boot_ms_;
            if (elapsed < this->conn_bootstrap_delay_ms_) {
                return;  // grace delay not elapsed yet
            }
            ESP_LOGI(LOG_CONN_TAG, "Bootstrap: UART init and sending CONNECT (loop)");
            this->setupUART();
            this->sendFirstConnectionPacket();
            // setupUART() transitions to CONNECTING if UART config is valid
            return;
        }

        case DriverState::CONNECTING:
        case DriverState::CONNECTED:
        case DriverState::DISCONNECTED:
            // Nothing to do — connection already started or managed elsewhere
            return;
    }
}

uint32_t CN105Climate::get_update_interval() const { return this->update_interval_; }
void CN105Climate::set_update_interval(uint32_t update_interval) {
    //ESP_LOGD(TAG, "Setting update interval to %lu", update_interval);
    log_debug_uint32(TAG, "Setting update interval to ", update_interval);

    this->update_interval_ = update_interval;
    this->autoUpdate = (update_interval != 0);
}

// Called every loop pass. A request that got no reply within its timeout is lost: late replies are
// not handled, so all that is left is to react to the loss.
void CN105Climate::checkBusTimeout() {
    const std::optional<cn105::BusRequestKind> expired_kind = this->bus_gate_.expire(CUSTOM_MILLIS);
    if (!expired_kind.has_value()) {
        return;
    }
    switch (*expired_kind) {
    case cn105::BusRequestKind::FUNCTIONS_SAVE_POWER:
        // the settings read before a write got no reply: the power could not be saved, nothing was written
        ESP_LOGW(TAG, "No settings reply before setFunctions: aborted");
        this->functions_snapshot_.discard();
        this->failFunctionsWrite();
        break;
    case cn105::BusRequestKind::SET_FUNCTIONS_PART1:
    case cn105::BusRequestKind::SET_FUNCTIONS_PART2:
        // step 3 got no ack: the unit may have acted on the packet. Go on to step 4 (read the table back);
        // it claims the bus in this same call, then the power is restored and the attempt counted as failed.
        ESP_LOGW(TAG, "No ack for setFunctions part (kind %u)", static_cast<unsigned>(*expired_kind));
        this->onFunctionsWriteNotAcked();
        break;
    case cn105::BusRequestKind::FUNCTIONS_READ_PART1:
    case cn105::BusRequestKind::FUNCTIONS_READ_PART2:
        // step 2 or 4 got no reply: abort the sequence. The power still goes back (the access may have
        // switched the unit off) and the attempt counts as failed.
        ESP_LOGW(TAG, "No reply to the functions table read of setFunctions: aborted, restoring the power");
        this->abortFunctionsWrite();
        break;
    case cn105::BusRequestKind::FUNCTIONS_RESTORE_POWER:
        ESP_LOGW(TAG, "No ack for the functions power restore, the unit may be left off");
        this->finishFunctionsRestore();
        break;
    case cn105::BusRequestKind::PASSTHROUGH_FORWARD:
        this->pac_unanswered_forward_count_++;
        ESP_LOGW(TAG, "No heat pump reply to forwarded request (%u/%u)",
            this->pac_unanswered_forward_count_, PAC_MAX_UNANSWERED_FORWARDS);
        break;
    default:
        ESP_LOGW(TAG, "No heat pump reply to request (kind %u)", static_cast<unsigned>(*expired_kind));
        break;
    }
}
