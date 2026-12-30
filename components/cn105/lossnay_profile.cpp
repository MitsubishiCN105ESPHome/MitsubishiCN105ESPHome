#include "lossnay_profile.h"
#include "cn105.h"

#ifdef USE_CONTROLLER_REGISTRY
#include "esphome/core/controller_registry.h"
#endif

#include <cmath>
#include <cstring>

using namespace esphome;
using namespace esphome::cn105;

namespace {

// The Lossnay sensors publish on change only: the unit is polled every few seconds.
void publish_sensor(sensor::Sensor* sensor, float value) {
    if (sensor == nullptr) return;
    if (sensor->has_state() && (sensor->state == value || (std::isnan(sensor->state) && std::isnan(value)))) return;
    sensor->publish_state(value);
}

void publish_text(text_sensor::TextSensor* sensor, const char* value) {
    if (sensor == nullptr || value == nullptr) return;
    if (sensor->has_state() && sensor->state == value) return;
    sensor->publish_state(value);
}

// Shows a text sensor as unknown, as a NAN reading does for a sensor.
void clear_text(text_sensor::TextSensor* sensor) {
    if (sensor == nullptr || !sensor->has_state()) return;
    sensor->set_has_state(false);
#ifdef USE_CONTROLLER_REGISTRY
    ControllerRegistry::notify_text_sensor_update(sensor);
#endif
}

}  // namespace

// Lossnay protocol reverse-engineering and captures: @lewinjh, original PR #721.
bool LossnayProfile::allow_operation(ProfileFeature feature) {
    if (feature == ProfileFeature::TEMPERATURE) {
        if (!target_warning_logged_) {
            ESP_LOGW("control", "Ignoring Lossnay target-temperature changes: no confirmed setpoint field");
            target_warning_logged_ = true;
        }
    } else {
        ESP_LOGW(TAG, "Ignoring unsupported Lossnay operation (%u)", static_cast<unsigned>(feature));
    }
    return false;
}

const char* LossnayProfile::mode_setting(const char* setting) const {
    const int index = cn105_protocol::lookup_index(LOSSNAY_MODE_MAP, 3, setting);
    if (index >= 0) return LOSSNAY_MODE_MAP[index];
    ESP_LOGW("control", "Ignoring unsupported Lossnay mode %s", setting);
    return nullptr;
}

const char* LossnayProfile::fan_setting(const char* setting) const {
    const int index = cn105_protocol::lookup_index(LOSSNAY_FAN_MAP, 4, setting);
    if (index >= 0) return LOSSNAY_FAN_MAP[index];
    ESP_LOGW("control", "Ignoring unsupported Lossnay fan mode %s", setting);
    return nullptr;
}

void LossnayProfile::decode_settings() {
    auto settings = LossnayProtocol::decode_settings(hp_.data, hp_.currentSettings);
    hp_.heatpumpUpdate(settings);
}

void LossnayProfile::decode_status() {
    heatpumpStatus status = hp_.currentStatus;
    hp_.nonResponseCounter = 0;
    status.operating = false;
    status.compressorFrequency = 0;
    status.inputPower = hp_.convert_input_power_to_W(float((hp_.data[5] << 8) | hp_.data[6]));
    status.kWh = hp_.convert_energy_usage_to_kWh(float((hp_.data[7] << 8) | hp_.data[8]));
    hp_.statusChanged(status);
}

bool LossnayProfile::decode_submode() {
    // data[7] is fixed 0x40; data[8] is actual mode; data[9]/[10] are the running fan speeds.
    this->publish_run_state(cn105_protocol::decode_lossnay_run_state(hp_.data));
    return protocol_.update_actual_action(hp_.data, hp_.currentSettings.power, hp_.mode, hp_.action);
}

void LossnayProfile::publish_run_state(const cn105_protocol::LossnayRunState& state) {
    publish_sensor(hp_.supply_fan_speed_sensor_, state.supply_fan);
    publish_sensor(hp_.exhaust_fan_speed_sensor_, state.exhaust_fan);
    const bool power_on = hp_.currentSettings.power != nullptr && std::strcmp(hp_.currentSettings.power, "ON") == 0;
    publish_text(hp_.running_mode_sensor_, cn105_protocol::lossnay_running_mode(power_on, state));
}

void LossnayProfile::on_room_status(const uint8_t* data) {
    publish_sensor(hp_.return_air_temperature_sensor_, cn105_protocol::decode_lossnay_air_temperature(data[6]));
}

void LossnayProfile::on_disconnect() {
    // The ESP may stay powered while the unit is not (e.g. fed from USB, or the unit's mains
    // switched off), so show the unit's readings as unknown instead of keeping the last ones.
    for (auto* sensor : {hp_.supply_fan_speed_sensor_, hp_.exhaust_fan_speed_sensor_,
                         hp_.return_air_temperature_sensor_, hp_.outside_air_temperature_sensor_}) {
        publish_sensor(sensor, NAN);
    }
    clear_text(hp_.running_mode_sensor_);
    clear_text(hp_.error_code_sensor_);
    // Status sensors publish only when the status changes: forget it so the first reply
    // after reconnecting publishes again.
    hp_.currentStatus = heatpumpStatus{};
}

bool LossnayProfile::decode_functions(uint8_t code, const uint8_t* data, size_t length) {
    return LossnayProtocol::decode_functions(hp_.functions, code, data, length);
}

void LossnayProfile::encode_control(uint8_t* packet) {
    LossnayProtocol::encode_control(packet, hp_.wantedSettings);
}

void LossnayProfile::reconcile_power_mode(heatpumpSettings& settings, bool update_current) {
    hp_.mode = protocol_.reconcile_power_mode(settings, hp_.currentSettings, hp_.mode, update_current);
}

void LossnayProfile::apply_received_settings(heatpumpSettings& settings) {
    if (hp_.wantedSettings.mode == nullptr && hp_.wantedSettings.power == nullptr) {
        this->reconcile_power_mode(settings, true);
    }
    this->update_action();
    if (hp_.wantedSettings.fan == nullptr) this->reconcile_fan(settings, true);
    hp_.currentSettings.iSee = false;
    hp_.currentSettings.connected = true;
}

void LossnayProfile::apply_wanted_settings() {
    if (hp_.wantedSettings.mode != nullptr || hp_.wantedSettings.power != nullptr) {
        this->reconcile_power_mode(hp_.wantedSettings, false);
        this->update_action();
    }
    if (hp_.wantedSettings.fan != nullptr) this->reconcile_fan(hp_.wantedSettings, false);
}

void LossnayProfile::control_mode() {
    if (!protocol_.command_mode(hp_.mode, hp_.wantedSettings)) {
        ESP_LOGW("control", "Ignoring unsupported Lossnay climate mode");
    }
}

bool LossnayProfile::process_temperature_change(const climate::ClimateCall& call) {
    if (call.get_target_temperature().has_value() || call.get_target_temperature_low().has_value() ||
        call.get_target_temperature_high().has_value()) {
        this->allow_operation(ProfileFeature::TEMPERATURE);
    }
    return false;
}

void LossnayProfile::update_action() {
    hp_.action = protocol_.action(hp_.currentSettings.power, hp_.mode);
}

void LossnayProfile::control_fan() {
    const char* setting = LossnayProtocol::fan_setting(hp_.fan_mode.value());
    if (setting != nullptr) hp_.setFanSpeed(setting);
    else ESP_LOGW("control", "Ignoring unsupported Lossnay fan mode");
}

void LossnayProfile::reconcile_fan(heatpumpSettings& settings, bool update_current) {
    if (!hp_.hasChanged(hp_.currentSettings.fan, settings.fan, "fan")) return;
    const auto mode = LossnayProtocol::fan_mode(settings.fan);
    if (!mode) return;
    if (update_current) hp_.currentSettings.fan = settings.fan;
    hp_.fan_mode = *mode;
}
