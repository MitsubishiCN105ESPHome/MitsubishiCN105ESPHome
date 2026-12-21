#include "cn105.h"
#ifdef USE_API
#include "esphome/components/api/api_server.h"
#endif
#ifdef USE_MQTT
#include "esphome/components/mqtt/mqtt_client.h"
#endif

using namespace esphome;

// Home Assistant availability: is there a Home Assistant to take commands from the ESP?
// Two signals are combined (see isHomeAssistantAvailable()):
//   1. the transport (API or MQTT) is connected, and
//   2. if a heartbeat source is configured, it has updated recently.
// The result is tracked on every loop pass, but only when something uses it (a heartbeat source, or the
// PAC passthrough), and every change is logged. See docs/pac-passthrough.md ("Home Assistant availability").
static const char* const HA_TAG = "HA";

void CN105Climate::set_ha_heartbeat_source(esphome::text_sensor::TextSensor* heartbeat_source) {
    this->ha_availability_tracked_ = true;
    // Only the arrival of an update matters, not its value.
    heartbeat_source->add_on_state_callback([this](const auto&) {
        this->ha_heartbeat();
    });
}

void CN105Climate::ha_heartbeat() {
    this->last_ha_heartbeat_ms_ = CUSTOM_MILLIS;
    this->ha_heartbeat_stale_ = false;
}

bool CN105Climate::isHomeAssistantAvailable(uint32_t now_ms) const {
    bool transport_connected = false;
#if defined(USE_API)
    // Only a client that subscribed to entity states counts. Home Assistant does, while a client that
    // is merely connected (or still in its handshake) does not. Log viewers are not excluded since
    // ESPHome 2026.4, which subscribes them to states too unless they run with --no-states.
    // Which method exists depends on the ESPHome version (see esphome_compat.h). Before 2025.12 there
    // is no state-subscription check, so any connected API client counts.
    transport_connected = api::global_api_server != nullptr &&
#if CN105_ESPHOME_API_HAS_STATE_SUBSCRIPTION_METHOD
                          api::global_api_server->is_connected_with_state_subscription();
#elif CN105_ESPHOME_API_HAS_IS_CONNECTED_BOOL
                          api::global_api_server->is_connected(true);
#else
                          api::global_api_server->is_connected();
#endif
#elif defined(USE_MQTT)
    transport_connected = mqtt::global_mqtt_client != nullptr &&
                          mqtt::global_mqtt_client->is_connected();
#endif
    return (transport_connected && !this->ha_heartbeat_stale_ &&
        cn105_protocol::is_ha_heartbeat_fresh(this->last_ha_heartbeat_ms_, now_ms, this->ha_heartbeat_timeout_ms_));
}

void CN105Climate::updateHaAvailability() {
    if (!this->ha_availability_tracked_) {
        return;
    }
    const uint32_t now_ms = CUSTOM_MILLIS;

    // The heartbeat age is `now - then` in 32 bits, which wraps after about 49.7 days: a heartbeat nobody
    // refreshed would look recent again. Evaluated on every pass, this notices the staleness long before
    // that and latches it, so only a new heartbeat revives it (see cn105_protocol::latch_stale()).
    this->ha_heartbeat_stale_ = cn105_protocol::latch_stale(
        this->ha_heartbeat_stale_,
        cn105_protocol::is_ha_heartbeat_fresh(this->last_ha_heartbeat_ms_, now_ms, this->ha_heartbeat_timeout_ms_));

    const bool home_assistant_available = this->isHomeAssistantAvailable(now_ms);
    if (home_assistant_available != this->ha_ok_) {
        ESP_LOGI(HA_TAG, "Home Assistant is now %s", home_assistant_available ? "available" : "unavailable");
        this->ha_ok_ = home_assistant_available;
        this->ha_change_ms_ = now_ms;
    }
}
