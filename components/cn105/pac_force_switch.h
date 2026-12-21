#pragma once

#include "esphome/components/switch/switch.h"
#include "esphome/core/component.h"
#include <functional>

namespace esphome {

    // Optimistic switch that hands its state to a callback. The climate uses two instances of it:
    // "force passthrough" and "force disconnect" (see CN105Climate::set_pac_passthrough_switch and
    // set_pac_disconnect_switch). The class does not know which one it is: the callback decides.
    class PacForceSwitch : public switch_::Switch, public Component {
    public:
        using CallbackFunction = std::function<void(bool state)>;

        void setCallbackFunction(CallbackFunction&& callback) {
            this->callBackFunction = std::move(callback);
        }

        // Apply restore_mode (ALWAYS_OFF by default). A restored "on" goes through write_state(), so
        // the callback sets its forced flag before the first loop. What that flag causes (for passthrough:
        // entering it) still waits for the conditions the climate checks, e.g. a quiet bus.
        // "Off" is already the flag's default, so it is only published.
        void setup() override {
            if (this->get_initial_state_with_restore_mode().value_or(false)) {
                this->turn_on();
            } else {
                this->publish_state(false);
            }
        }

    protected:
        void write_state(bool state) override {
            if (callBackFunction) {
                callBackFunction(state);
            }
            // optimistic: no readback exists for this
            this->publish_state(state);
        }

    private:
        CallbackFunction callBackFunction;
    };

}
