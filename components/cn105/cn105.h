#pragma once
#include "Globals.h"
#include "esphome_compat.h"
#include "cn105_protocol.h"
#include "protocol_profile.h"
#include "frame_parser.h"
#include "esphome/components/uart/uart.h"
#include "heatpumpFunctions.h"
#include "van_orientation_select.h"
#include "uptime_connection_sensor.h"
#include "compressor_frequency_sensor.h"
#include "target_humidity_sensor.h"
#include "input_power_sensor.h"
#include "kwh_sensor.h"
#include "runtime_hours_sensor.h"
#include "outside_air_temperature_sensor.h"
#include "auto_sub_mode_sensor.h"
#include "isee_sensor.h"
#include "stage_sensor.h"
#include "functions_sensor.h"
#include "functions_number.h"
#include "functions_button.h"
#include "sub_mode_sensor.h"
#include "error_code_sensor.h"
#include "remote_temp_source_info.h"
#include "hvac_option_switch.h"
#include "pac_force_switch.h"
#include "pac_response_cache.h"
#include "hardware_setting_select.h"
#include "localization.h"
#include "info_request.h"
#include "request_scheduler.h"
#include "connect_handshake.h"
#include "bus_gate.h"
#include "functions_restore.h"
#include "functions_sequence.h"
#include <esphome/components/sensor/sensor.h>
#include <esphome/components/button/button.h>
#include <esphome/components/binary_sensor/binary_sensor.h>
#include "esphome/core/preferences.h"
#include "cycle_management.h"
#include <vector>
#include <map>

#ifdef USE_ESP32
#include <mutex>
#endif

namespace esphome {
    namespace cn105 { class HeatPumpProfile; class LossnayProfile; }

    // Connection lifecycle FSM — replaces 6 scattered booleans
    enum class DriverState : uint8_t {
        BOOT,           // setup() done, loop() not yet called
        WAIT_WIFI,      // WiFi required but not yet connected
        WAIT_GRACE,     // WiFi OK, OTA grace delay in progress
        CONNECTING,     // UART configured, CONNECT sent, awaiting 0x7A/0x7B
        CONNECTED,      // Handshake succeeded, ready to poll
        DISCONNECTED,   // Response timeout, reconnection needed
    };

    const char* driver_state_to_str(DriverState s);

    void log_info_uint32(const char* tag, const char* msg, uint32_t value, const char* suffix = "");
    void log_debug_uint32(const char* tag, const char* msg, uint32_t value, const char* suffix = "");

    class CN105Climate : public climate::Climate, public Component, public esphome::uart::UARTDevice {

        //friend class VaneOrientationSelect;

    public:

        CN105Climate(uart::UARTComponent* hw_serial, bool lossnay = false);

        // Expose the existing polling-cycle state to ESPHome lambda conditions.
        bool isCycleRunning() { return this->loopCycle.isCycleRunning(); }

        enum class VaneType {
            STANDARD = 0,
            SPLIT_HORIZONTAL = 1,
            SPLIT_VERTICAL = 2
        };

        void set_vertical_vane_select(VaneOrientationSelect* vertical_vane_select);
        void set_horizontal_vane_select(VaneOrientationSelect* horizontal_vane_select, const std::vector<std::string>& options = {});
        void set_airflow_control_select(VaneOrientationSelect* airflow_control_select);
        void set_compressor_frequency_sensor(esphome::sensor::Sensor* compressor_frequency_sensor);
        void set_compressor_frequency_report_when_idle(bool value);
        void set_target_humidity_sensor(esphome::sensor::Sensor* target_humidity_sensor);
        void set_input_power_sensor(esphome::sensor::Sensor* input_power_sensor);
        void set_kwh_sensor(esphome::sensor::Sensor* kwh_sensor);
        void set_runtime_hours_sensor(esphome::sensor::Sensor* runtime_hours_sensor);
        void set_outside_air_temperature_sensor(esphome::sensor::Sensor* outside_air_temperature_sensor);
        void set_isee_sensor(esphome::binary_sensor::BinarySensor* iSee_sensor);
        void set_stage_sensor(esphome::text_sensor::TextSensor* Stage_sensor);
        void set_use_stage_for_operating_status(bool value);
        void set_use_fahrenheit_support_mode(FahrenheitMode mode);
        void set_msz_a24na_setpoint_table(bool value);
        void set_air_purifier_switch(HVACOptionSwitch* air_purifier_switch);
        void set_night_mode_switch(HVACOptionSwitch* night_mode_switch);
        void set_circulator_switch(HVACOptionSwitch* circulator_switch);

        void add_hardware_setting(HardwareSettingSelect* setting);
        void set_hardware_settings_interval(uint32_t interval_ms) { this->hardware_settings_interval_ms_ = interval_ms; }

        // Deprecated: kept for backward compatibility, will map to VaneType::SPLIT_HORIZONTAL
        void set_horizontal_vanes(int horizontal_vanes) {
            if (horizontal_vanes > 1) {
                this->vane_type_ = VaneType::SPLIT_HORIZONTAL;
            }
        }
        void set_vane_type(VaneType type) { this->vane_type_ = type; }
        // Number of manual fan speeds (supports.fan_speeds): 4 (default) or 3.
        void set_fan_speeds(int fan_speeds) { this->fan_speeds_ = fan_speeds; }

        void set_functions_sensor(esphome::text_sensor::TextSensor* Functions_sensor);
        void set_functions_get_button(FunctionsButton* Button);
        void set_functions_set_button(FunctionsButton* Button);
        void set_functions_set_code(FunctionsNumber* Number);
        void set_functions_set_value(FunctionsNumber* Number);
        void set_restore_state_after_functions(bool value) { this->functions_snapshot_.set_enabled(value); }

        void set_sub_mode_sensor(esphome::text_sensor::TextSensor* Sub_mode_sensor);
        void set_auto_sub_mode_sensor(esphome::text_sensor::TextSensor* Auto_sub_mode_sensor);
        void set_error_code_sensor(esphome::text_sensor::TextSensor* error_code_sensor);
        void set_remote_temp_source(esphome::sensor::Sensor* source);
        void set_remote_temp_source_info_sensor(esphome::text_sensor::TextSensor* info_sensor);
        void set_hp_uptime_connection_sensor(cn105::HpUpTimeConnectionSensor* hp_up_connection_sensor);

        void set_remote_temperature_control_sensor(esphome::binary_sensor::BinarySensor* sensor);
        void set_remote_temperature_margin(float margin);

        void set_pac_uart(uart::UARTComponent* pac_uart);
        void set_pac_passthrough_switch(PacForceSwitch* passthrough_switch);
        void set_pac_disconnect_switch(PacForceSwitch* disconnect_switch);
        void set_pac_passthrough_sensor(esphome::binary_sensor::BinarySensor* sensor);

        //sensor::Sensor* compressor_frequency_sensor;
        binary_sensor::BinarySensor* iSee_sensor_ = nullptr;
        binary_sensor::BinarySensor* remote_temp_sensor_ = nullptr;
        float remote_temp_margin_ = 0.4f;
        text_sensor::TextSensor* stage_sensor_{ nullptr }; // to save ref if needed
        bool use_stage_for_operating_status_{ false };
        FahrenheitSupport fahrenheitSupport_;
        text_sensor::TextSensor* Functions_sensor_ = nullptr;
        FunctionsButton* Functions_get_button_ = nullptr;
        FunctionsButton* Functions_set_button_ = nullptr;
        FunctionsNumber* Functions_set_code_ = nullptr;
        FunctionsNumber* Functions_set_value_ = nullptr;
        text_sensor::TextSensor* Sub_mode_sensor_ = nullptr;
        text_sensor::TextSensor* Auto_sub_mode_sensor_ = nullptr;
        text_sensor::TextSensor* error_code_sensor_{ nullptr };
        sensor::Sensor* remote_temp_source_{ nullptr };
        text_sensor::TextSensor* remote_temp_source_info_sensor_{ nullptr };
        HVACOptionSwitch* air_purifier_switch_ = nullptr;
        HVACOptionSwitch* night_mode_switch_ = nullptr;
        HVACOptionSwitch* circulator_switch_ = nullptr;
        std::vector<HardwareSettingSelect*> hardware_settings_;
        uint32_t hardware_settings_interval_ms_{ 86400000 };  // Default 24h
        bool compressor_frequency_report_when_idle_{ false };
        bool compressor_frequency_report_when_idle_warning_shown_{ false };
        PacForceSwitch* pac_passthrough_switch_ = nullptr;
        PacForceSwitch* pac_disconnect_switch_ = nullptr;
        binary_sensor::BinarySensor* pac_passthrough_sensor_ = nullptr;

        // The value of the code and value for the functions set.
        int functions_code_;
        int functions_value_;

        //select::Select* van_orientation;


        VaneOrientationSelect* vertical_vane_select_ =
            nullptr;  // Select to store manual position of vertical swing
        VaneOrientationSelect* horizontal_vane_select_ =
            nullptr;  // Select to store manual position of horizontal swing
        std::vector<std::string> horizontal_vane_options_strings_;  // Store strings for horizontal vane options
        VaneOrientationSelect* airflow_control_select_ =
            nullptr;
        sensor::Sensor* compressor_frequency_sensor_ =
            nullptr;  // Sensor to store compressor frequency
        sensor::Sensor* target_humidity_sensor_ =
            nullptr;  // Sensor to expose target humidity from 0x02 settings packet (byte 12)
        sensor::Sensor* input_power_sensor_ =
            nullptr;  // Sensor to store compressor frequency
        sensor::Sensor* kwh_sensor_ =
            nullptr;  // Sensor to store compressor frequency
        sensor::Sensor* runtime_hours_sensor_ =
            nullptr;  // Sensor to store compressor frequency
        sensor::Sensor* outside_air_temperature_sensor_ =
            nullptr;  // Outside air temperature

        // Lossnay only (see LossnayProfile)
        void set_supply_fan_speed_sensor(sensor::Sensor* sensor) { this->supply_fan_speed_sensor_ = sensor; }
        void set_exhaust_fan_speed_sensor(sensor::Sensor* sensor) { this->exhaust_fan_speed_sensor_ = sensor; }
        void set_return_air_temperature_sensor(sensor::Sensor* sensor) { this->return_air_temperature_sensor_ = sensor; }
        void set_running_mode_sensor(text_sensor::TextSensor* sensor) { this->running_mode_sensor_ = sensor; }
        sensor::Sensor* supply_fan_speed_sensor_{ nullptr };
        sensor::Sensor* exhaust_fan_speed_sensor_{ nullptr };
        sensor::Sensor* return_air_temperature_sensor_{ nullptr };
        text_sensor::TextSensor* running_mode_sensor_{ nullptr };

        // sensor to monitor heatpump connection time
        cn105::HpUpTimeConnectionSensor* hp_uptime_connection_sensor_ = nullptr;

        float convert_input_power_to_W(float raw_input_power);
        float convert_energy_usage_to_kWh(float raw_energy_usage);
        float get_compressor_frequency();
        float get_input_power();
        float get_kwh();
        float get_runtime_hours();
        bool is_operating();
        bool is_air_purifier();
        bool is_night_mode();
        bool is_circulator();

        // checks if the field has changed

        bool hasChanged(const char* before, const char* now, const char* field, bool checkNotNull = false);

        inline bool hasChanged(esphome::StringRef before, const char* now, const char* field, bool checkNotNull = false) {
            return hasChanged(std::string(before).c_str(), now, field, checkNotNull);
        }


        float get_setup_priority() const override {
            return setup_priority::AFTER_WIFI;  // Configurez ce composant après le WiFi
        }

        void generateExtraComponents();

        void setup() override;
        void loop() override;

        void set_baud_rate(int baud_rate);
        void set_tx_rx_pins(int tx_pin, int rx_pin);
        void set_uart_port(int uart_port) { this->uart_port_ = uart_port; }
        //void set_wifi_connected_state(bool state);
        void setupUART();
        void disconnectUART();
        void reconnectUART();
        void buildAndSendRequestsInfoPackets();
        void buildAndSendRequestPacket(int packetType);
        bool buildAndSendInfoPacket(uint8_t code);
        bool isHeatpumpConnectionActive();
        void reconnectIfConnectionLost();

        // FSM
        DriverState driver_state() const { return state_; }
        void transition_to_(DriverState next);
        // Compatibility accessors (replace former booleans)
        bool isUARTReady_() const { return state_ >= DriverState::CONNECTING; }
        bool isHeatpumpConnected() const { return state_ == DriverState::CONNECTED; }

        void sendWantedSettings();
        void sendWantedSettingsDelegate();
        // Use the temperature from an external sensor. Use
        // set_remote_temp(0) to switch back to the internal sensor.
        void set_remote_temperature(float);
        void sendRemoteTemperature();
        // Send packet only, without resetting watchdog
        bool sendRemoteTemperaturePacket(float temperature);
        void sendWantedRunStates();
        float getDeadbandAdjustedTemperature(float remoteTemperature);

        void set_remote_temp_timeout(uint32_t timeout);
        void set_remote_temp_legacy_offset(int offset) { this->remote_temp_legacy_offset_ = offset; }

        // Configure the interval for remote temperature keep-alive (in milliseconds)
        // Set to 0 to disable keep-alive
        void set_remote_temp_keepalive_interval(uint32_t interval_ms);

        void set_debounce_delay(uint32_t delay);

        // this is the ping or heartbeat of the setRemotetemperature for timeout management
        void pingExternalTemperature();

        // Start/stop the remote temperature keep-alive timer
        // Keep-alive periodically re-sends the remote temperature to prevent PAC fallback to internal sensor
        void startRemoteTempKeepAlive();
        void stopRemoteTempKeepAlive();

        uint32_t get_update_interval() const;
        void set_update_interval(uint32_t update_interval);

        climate::ClimateTraits traits() override;

        // Get a mutable reference to the traits that we support.
        climate::ClimateTraits& config_traits();

        void control(const esphome::climate::ClimateCall& call) override;
        void controlMode();
        void controlTemperature();
        float calculateTemperatureSetting(float setting);
        float getTargetTemperatureInCurrentMode();
        float getTargetTemperature();
        float getTargetTemperatureLow();
        float getTargetTemperatureHigh();
        float getCurrentTemperature();
        void setTargetTemperature(float temperature);
        void setTargetTemperatureLow(float temperature);
        void setTargetTemperatureHigh(float temperature);
        void setCurrentTemperature(float temperature);

        void controlFan();
        void controlSwing();
        // Bootstrap CN105 connection in loop() (avoids losing the very first OTA logs)
        void maybe_start_connection_();

        // Configurable grace period before sending CONNECT (to let the OTA stream attach)
        void set_connection_bootstrap_delay(uint32_t delay_ms) { this->conn_bootstrap_delay_ms_ = delay_ms; }
        void set_wifi_wait_timeout(uint32_t timeout_ms) { this->wifi_wait_timeout_ms_ = timeout_ms; }

        // Installer mode: uses an extended CONNECT handshake (0x5B) after the standard one (0x5A)
        void set_installer_mode(bool mode) {
            this->handshake_.set_installer_mode(mode && this->profile_->supports(cn105::ProfileFeature::INSTALLER_MODE));
        }

        // Auto-baud: alternate 2400/9600 until the heat pump answers, starting at the UART's baud_rate
        void set_auto_baud(bool auto_baud) { this->handshake_.set_auto_baud(auto_baud); }

        // Unité de puissance brute envoyée par la PAC: false = Watts (défaut), true = BTU/s
        void set_power_unit_is_btu(bool v) { this->power_unit_is_btu_ = v; }

        // Opt-in (supports.restore_setpoints): persist HEAT_COOL band across reboots
        void set_restore_setpoints(bool v) { this->restore_setpoints_ = v; }

        // Configure the climate object with traits that we support.


        /// le bouton de setup de l'UART
        bool uart_setup_switch;

        // Legacy booleans replaced by DriverState FSM (see state_)
        // bool isUARTConnected_  → isUARTReady_()
        // bool isHeatpumpConnected_ → isHeatpumpConnected()
        bool shouldSendExternalTemperature_ = false;
        float remoteTemperature_ = 0;

        unsigned long nbCompleteCycles_ = 0;
        unsigned long nbCycles_ = 0;
        unsigned int nbHeatpumpConnections_ = 0;


        void sendFirstConnectionPacket();
        void sendInstallerConnectPacket();
        void terminateCycle();
        //bool can_proceed() override;


        void functionsArrived();
        bool setFunctions();
        bool isGetFunctions_ = false;
        bool isSetFunctions_ = false;

        // helpers
        const char* getIfNotNull(const char* what, const char* defaultValue);

#ifdef TEST_MODE
        void testMutex();
        void testCase1();
        void logDelegate();

#ifdef USE_ESP32
        std::mutex esp32Mutex;
#else
        void testEmulateMutex(const char* retryName, std::function<void()>&& f);
        bool esp8266Mutex = false;
#endif
#endif

        void set_pac_passthrough_timeout(uint32_t timeout_ms) { this->pac_passthrough_timeout_ms_ = timeout_ms; }
        void set_pac_block_functions_set(bool block) { this->pac_block_functions_set_ = block; }
        bool is_pac_passthrough() const { return this->pac_passthrough_active_; }

        void set_ha_heartbeat_source(esphome::text_sensor::TextSensor* heartbeat_source);
        void set_ha_heartbeat_timeout(uint32_t timeout_ms) { this->ha_heartbeat_timeout_ms_ = timeout_ms; }
        // stamps the heartbeat; called by the source callback
        void ha_heartbeat();

    protected:
        // HeatPump object using the underlying Arduino library.
        // same as PolingComponent
        uint32_t update_interval_;

        climate::ClimateTraits traits_;

        //Accessor method for the HardwareSerial pointer
        uart::UARTComponent* get_hw_serial_() {
            return this->parent_;
        }

        //Accessor method for the PAC UART pointer
        uart::UARTComponent* get_pac_uart_() {
            return this->pac_uart_;
        }

        bool processInput(void);
        void processDataPacket();
        void getErrorInfoFromResponsePacket();
        void getDataFromResponsePacket();
        void getPowerFromResponsePacket(); //NET added
        void getSettingsFromResponsePacket();
        void getRoomTemperatureFromResponsePacket();
        void getOperatingAndCompressorFreqFromResponsePacket();
        void getHVACOptionsFromResponsePacket();

        void updateSuccess();
        void processCommand();

        uint8_t checkSum(uint8_t bytes[], int len);

        bool processInputPac(void);
        void processPacFrame();
        void updatePacPassthroughState();
        // Latches the staleness of the PAC timestamps before their 32-bit age wraps (see latch_stale())
        void sweepStalePacTimestamps(uint32_t now_ms);
        void enterPacPassthrough();
        void dropRemoteTemperatureOnHaLoss(uint32_t now_ms);
        void exitPacPassthrough();
        void dropPendingHaCommands();
        void cacheInfoResponse();
        void sendPacFrame(uint8_t cmd, const uint8_t* payload, uint8_t len);
        void replyPacConnect();
        void replyPacInstallerConnect();
        void cacheInstallerConnectReply();
        void replyCachedInfo(uint8_t code);
        void invalidatePacCacheEntry(uint8_t code);
        void replyPacSetAck();
        bool forwardPacFrameToHp();
        bool relayHpFrameToPac();
        void snoopPassthroughReply();
        void logPacSet(const uint8_t* payload, int len);
        void publishPacPassthroughState();
        void checkPacPassthroughHealth();
        void sendRemoteTemperatureDuringPassthrough();
        bool isBusQuietForPassthroughEntry();

        bool isHomeAssistantAvailable(uint32_t now_ms) const;
        // Tracks Home Assistant availability on every loop pass (when something uses it) and logs changes
        void updateHaAvailability();

        const char* getModeSetting();
        const char* getPowerSetting();
        const char* getVaneSetting();
        const char* getWideVaneSetting();
        const char* getAirflowControlSetting();
        const char* getFanSpeedSetting();
        float getTemperatureSetting();
        bool getAirPurifierRunState();
        bool getNightModeRunState();
        bool getCirculatorRunState();

        void setModeSetting(const char* setting);
        void setPowerSetting(const char* setting);
        void setVaneSetting(const char* setting);
        void setWideVaneSetting(const char* setting);
        void setAirflowControlSetting(const char* setting);
        void setFanSpeed(const char* setting);

        void setHeatpumpConnected(bool state);

    private:
        friend struct cn105::CommonProtocol;
        friend class cn105::HeatPumpProfile;
        friend class cn105::LossnayProfile;
        std::unique_ptr<cn105::Cn105ProtocolProfile> profile_;
        void force_low_level_uart_reinit();
        void onHandshakeEvent(cn105::HandshakeEvent event);

        int uart_port_ = -1;
        const char* lookupByteMapValue(const char* valuesMap[], const uint8_t byteMap[], int len, uint8_t byteValue, const char* debugInfo = "", const char* defaultValue = nullptr);
        int lookupByteMapValue(const int valuesMap[], const uint8_t byteMap[], int len, uint8_t byteValue, const char* debugInfo = "");
        int lookupByteMapIndex(const char* valuesMap[], int len, const char* lookupValue, const char* debugInfo = "");
        int lookupByteMapIndex(const int valuesMap[], int len, int lookupValue, const char* debugInfo = "");

        // Returns true when the bytes were written. On false the link has been reset
        // (reconnectUART) and the bus claim released; the CALLER keeps its own intent queued,
        // except for steps of a functions sequence (power restore included) which are never queued:
        // a read or write is tried again as a whole (a limited number of times).
        bool writePacket(uint8_t* packet, int length, bool checkIsActive = true);
        void prepareInfoPacket(uint8_t* packet, int length);
        void prepareSetPacket(uint8_t* packet, int length);

        void publishStateToHA(heatpumpSettings& settings);
        void publishWantedSettingsStateToHA();
        void publishWantedRunStatesStateToHA();

        void heatpumpUpdate(heatpumpSettings& settings);

        void statusChanged(heatpumpStatus status);

        void checkPendingWantedSettings();
        void checkPendingWantedRunStates();


        //void statusChanged();
        void updateAction();

        void hpPacketDebug(const uint8_t* packet, unsigned int length, const char* packetDirection, const char* log_prefix = "");

        void debugSettings(const char* settingName, heatpumpSettings& settings);
        void debugSettings(const char* settingName, wantedHeatpumpSettings& settings);
        void debugStatus(const char* statusName, heatpumpStatus status);
        void debugSettingsAndStatus(const char* settingName, heatpumpSettings settings, heatpumpStatus status);
        void debugClimate(const char* settingName);

#ifndef USE_ESP32
        void emulateMutex(const char* retryName, std::function<void()>&& f);
#endif

        void controlDelegate(const esphome::climate::ClimateCall& call);
        // Refactor helpers for controlDelegate
        bool processModeChange(const esphome::climate::ClimateCall& call);
        bool processTemperatureChange(const esphome::climate::ClimateCall& call);
        bool processFanChange(const esphome::climate::ClimateCall& call);
        bool processSwingChange(const esphome::climate::ClimateCall& call);
        void finalizeControlIfUpdated(bool updated);
        void createPacket(uint8_t* packet);
        void createInfoPacket(uint8_t* packet, uint8_t code);
        heatpumpSettings currentSettings{};
        wantedHeatpumpSettings wantedSettings{};
        heatpumpRunStates currentRunStates{};
        wantedHeatpumpRunStates wantedRunStates{};
        cycleManagement loopCycle{};

        // Orchestrateur des requêtes INFO
        RequestScheduler scheduler_;
        // CONNECT handshake (0x5A, optional installer 0x5B): flags, timers, decisions
        cn105::ConnectHandshake handshake_;
        void registerInfoRequests();
        void registerHardwareSettingsRequests();

#ifdef USE_ESP32
        std::mutex wantedSettingsMutex;
#else
        volatile bool wantedSettingsMutex = false;
#endif

        unsigned long lastResponseMs;

        uint32_t remote_temp_timeout_;
        int remote_temp_legacy_offset_ = 17;  // legacy remote temperature byte: round(2*T) - offset
        uint32_t remote_temp_keepalive_interval_ms_ = DEFAULT_REMOTE_TEMP_KEEPALIVE_INTERVAL_MS;
        bool remote_temp_keepalive_active_ = false;
        uint32_t last_remote_temp_send_ms_ = 0;      // Timestamp of last remote temp packet sent
        float last_remote_temp_sent_ = 0;            // Last remote temp value actually sent (for change detection)
        uint8_t remote_temp_debounce_skip_count_ = 0;   // Counter for consecutive debounce skips
        bool remote_temp_heartbeat_warning_shown_ = false;  // Avoid spamming the warning
        uint32_t debounce_delay_;

        int baud_ = 0;
        int tx_pin_ = -1;
        int rx_pin_ = -1;

        uart::UARTComponent* pac_uart_ = nullptr;

        //HardwareSerial* _HardSerial{ nullptr };
        unsigned long lastSend;
        unsigned long lastConnectRqTimeMs;
        unsigned long lastReconnectTimeMs;

        cn105_protocol::FrameParser parser_;     // UART frame assembler (Phase 3A)
        uint8_t* data;

        // All fields are default-initialized via heatpumpStatus struct defaults (NAN, false, etc.)
        heatpumpStatus currentStatus{};
        heatpumpFunctions functions;

        bool use_msz_a24na_setpoint_table_ = false;
        bool autoUpdate;
        bool firstRun;
        int infoMode;
        bool externalUpdate;

        // counter for status request for checking heatpump is still connected
        // is the counter > MAX_NON_RESPONSE_REQ then we conclude uart is not connected anymore
        int nonResponseCounter = 0;

        int powerRequestWithoutResponses = 0;

        bool isReading = false;
        bool isWriting = false;

        // foundStart, bytesRead, dataLength, command → moved into parser_ (Phase 3A)

        // Connection lifecycle FSM
        DriverState state_ = DriverState::BOOT;
        uint32_t boot_ms_ = 0;
        uint32_t conn_bootstrap_delay_ms_{ 10000 };  // par défaut 10s
        // Longest wait for WiFi before connecting to the heat pump anyway (0 = bypass WiFi wait, skip to grace delay).
        // Counted from boot. If WiFi comes up in time, the grace delay above (also counted from boot)
        // still applies; if the timeout expires with WiFi still down, the grace delay is skipped.
        uint32_t wifi_wait_timeout_ms_{ 120000 };

        bool power_unit_is_btu_{ false };  // true = la PAC envoie en BTU/s (conversion ×3600/1055.056 ≈ ×3.412)
        bool supports_dual_setpoint_ = false;
        int horizontal_vanes_{ 1 }; // Kept for legacy logging if needed, or can be removed if unused.
        VaneType vane_type_{ VaneType::STANDARD };
        int fan_speeds_{ 4 };

        // --- HEAT_COOL setpoint persistence (opt-in via supports.restore_setpoints) ---
        // The dual-setpoint band is synthetic (the heat pump only stores a single setpoint),
        // so it is lost on reboot. When enabled, we persist {mode, low, high} to flash and
        // re-seed it in setup() before the first settings read.
        bool restore_setpoints_ = false;
        void restore_setpoint_state_();
        void save_setpoint_state_();

        // Records the one request that is waiting for a heat pump reply. Every sender claims it
        // before writing and every reply is matched against it (see bus_gate.h).
        // WRITES ARE SEQUENTIAL: claim -> write -> wait for reply or timeout -> next packet, in the cycle or,
        // when no cycle runs, in loop(). A handler that writes next claims the bus in the same call that
        // handled the previous reply/timeout, so that claim cannot fail (no queue, no retry). Read the
        // BUS DISCIPLINE section of bus_gate.h before adding a sender or changing a sequence.
        cn105::BusGate bus_gate_;
        uint8_t functions_first_packet_[PACKET_LEN] = {};
        uint8_t functions_second_packet_[PACKET_LEN] = {};
        void handleHeatpumpAck();
        void sendFirstFunctionsPacket();
        void sendSecondFunctionsPacket();
        void sendFunctionsSettingsSavePower();
        void checkBusTimeout();

        // Put the unit's power back after a functions read/write (it can power the unit off).
        // Everything below does nothing unless restore_state_after_functions is on.
        // Decisions live in cn105::FunctionsSnapshot (functions_restore.h); the bus layout of the
        // read and write sequences lives in functions_sequence.h.
        //   read:  0x02 (save) -> 0x20 -> 0x22 -> power-on write -> rest of the cycle
        //   write: 0x02 (save) -> 0x20 -> 0x22 (refresh) -> 0x1F -> 0x21 (changed codes only)
        //          -> 0x20 -> 0x22 (read back) -> power-on write
        // Any failure in between restores the power too. Nothing is checked afterwards: the sequence is
        // kept tight so that a power change made meanwhile (IR remote) is never overridden.
        // A failed save aborts the sequence.
        cn105::FunctionsSnapshot functions_snapshot_;
        cn105::FunctionsReadSupport functions_reads_;
        cn105::FunctionsWriteRetry functions_write_retry_;
        // Function values the user changed that the unit does not hold yet: put back over every read reply
        cn105::FunctionsEdits functions_edits_;
        // The request that holds the cycle for the restore in flight: its ack resumes the cycle after it.
        // 0 when no cycle is waiting (a write).
        uint8_t functions_restore_resume_code_ = 0;
        // Send the saved power right away.
        // @return true when a power-on write was started (its ack calls finishFunctionsRestore());
        //         false when there is nothing to restore (nothing saved, was off, option off)
        bool beginFunctionsRestore(uint8_t resumeCode);
        bool startFunctionsPowerRestore(const char* power, uint8_t resumeCode);
        // The functions sensor said "Operation pending, please wait." and the operation was given up:
        // show "Operation failed." instead. It stays until the table is published again: by the next
        // successful write (its step 4) or any later read.
        void publishFunctionsFailed();
        // A new functions write from the user (set button, hardware setting)
        void requestFunctionsWrite();
        // An attempt at a write failed: ask for another one, or give the write up. Counts an attempt once,
        // however many handlers notice the failure (a failed write, a bus timeout, a link reset).
        void failFunctionsWrite();
        // A write attempt has started and has not ended yet (completed or failed)
        bool functions_write_in_flight_ = false;
        // Where the write sequence is. READ_BEFORE = step 2, WRITE = step 3, READ_AFTER = step 4.
        enum class FunctionsWriteStage : uint8_t { NONE, READ_BEFORE, WRITE, READ_AFTER };
        FunctionsWriteStage functions_write_stage_ = FunctionsWriteStage::NONE;
        // Step 3 got no ack: step 4 still runs, then the attempt is counted as failed
        bool functions_write_part_failed_ = false;
        // Steps 2 and 4: read the unit's table (0x20 -> 0x22) into the in-memory copy.
        // Each one claims the bus in the call that handled the previous reply or timeout.
        void sendFunctionsReadPart1();
        void sendFunctionsReadPart2();
        void onFunctionsReadReply(uint8_t code);
        // Step 3: put the user's edits on the refreshed table, encode it and send 0x1F
        void writeFunctionsTable();
        // Step 3 got no ack: go on to step 4
        void onFunctionsWriteNotAcked();
        // Step 4 done: publish the table if the write succeeded (it replaces "Operation pending"; a failed
        // attempt leaves the text alone), end the attempt, then step 5
        void completeFunctionsReadBack();
        // The attempt is over (completed or counted as failed): forget where it was
        void endFunctionsWriteAttempt();
        void finishFunctionsRestore();
        // A failure in a write sequence: restore the power, and count the failed attempt
        void abortFunctionsWrite();
        // A failure that a retry cannot change: no more attempts (the caller restores the power)
        void giveUpFunctionsWrite();
        // Write a settings packet that sets the power and nothing else, right now (not queued)
        void writeFunctionsPowerRestore(const char* power);
        void onFunctionsSavePowerReply();

        cn105_protocol::FrameParser pac_parser_;

        // The replies served to the upstream controller in normal mode (see pac_response_cache.h)
        cn105_protocol::PacResponseCache pac_cache_;

        bool pac_passthrough_active_ = false;
        bool pac_passthrough_forced_ = false;
        bool pac_disconnect_forced_ = false;
        uint32_t pac_passthrough_timeout_ms_ = cn105_protocol::kPacDefaultPassthroughTimeoutMs;
        bool pac_block_functions_set_ = true;
        // set when something needs to know whether Home Assistant is available (heartbeat source, PAC UART)
        bool ha_availability_tracked_ = false;
        bool ha_ok_ = false;
        // the remote temperature was already dropped for the current Home Assistant outage
        bool ha_loss_temp_dropped_ = false;
        uint32_t ha_change_ms_ = 0;
        // a controller function SET reached the heat pump; re-read functions on exit
        bool pac_functions_changed_ = false;
        uint8_t pac_unanswered_forward_count_ = 0;
        static constexpr uint8_t INSTALLER_CONNECT_REPLY_MAX_LEN = 32;
        uint8_t installer_connect_reply_[INSTALLER_CONNECT_REPLY_MAX_LEN] = {};
        uint8_t installer_connect_reply_len_ = 0;
        // last remote temperature (0x41/0x07) from the controller, 0 = internal sensor
        float pac_remote_temp_ = 0;
        uint32_t pac_remote_temp_ms_ = 0;
        static constexpr uint8_t PAC_MAX_UNANSWERED_FORWARDS = 3;

        // UINT32_MAX = heartbeat not required
        uint32_t ha_heartbeat_timeout_ms_ = UINT32_MAX;
        // UINT32_MAX ensures heartbeat isn't timed out on startup
        uint32_t last_ha_heartbeat_ms_ = UINT32_MAX;
        // latched once the heartbeat is older than ha_heartbeat_timeout_ms_; cleared by the next heartbeat
        bool ha_heartbeat_stale_ = false;
    };
}
