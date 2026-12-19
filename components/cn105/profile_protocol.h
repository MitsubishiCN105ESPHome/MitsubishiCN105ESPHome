#pragma once
#include "cn105_protocol.h"
#include "cn105_types.h"
#include <cstdio>

namespace esphome::cn105 {

// Payload fields shared by the heat-pump and Lossnay dialects.
struct CommonProtocol {
    static heatpumpStatus decode_room_status(const uint8_t* data, const heatpumpStatus& previous) {
        heatpumpStatus status = previous;
        status.outsideAirTemperature = data[5] > 1 ? (data[5] - 128) / 2.0f : NAN;
        if (data[6] != 0) {
            status.roomTemperature = (static_cast<int>(data[6]) - 128) / 2.0f;
        } else {
            const auto room = cn105_protocol::lookup_value_opt(ROOM_TEMP_MAP, ROOM_TEMP, 32, data[3]);
            if (room) status.roomTemperature = static_cast<float>(*room);
        }
        status.runtimeHours = static_cast<float>((data[11] << 16) | (data[12] << 8) | data[13]) / 60;
        return status;
    }

    template<typename Sensor>
    static void publish_if_present(Sensor* sensor, float value) {
        if (sensor != nullptr) sensor->publish_state(value);
    }

    template<typename Target>
    static bool apply_status(Target& target, const heatpumpStatus& status) {
        if (status == target.currentStatus) return false;

        target.currentStatus.operating = status.operating;
        target.currentStatus.compressorFrequency = status.compressorFrequency;
        target.currentStatus.inputPower = status.inputPower;
        target.currentStatus.kWh = status.kWh;
        target.currentStatus.runtimeHours = status.runtimeHours;
        target.currentStatus.roomTemperature = status.roomTemperature;
        target.currentStatus.outsideAirTemperature = status.outsideAirTemperature;
        target.setCurrentTemperature(target.currentStatus.roomTemperature);

        target.updateAction();
        target.publish_state();

        publish_if_present(target.compressor_frequency_sensor_, target.currentStatus.compressorFrequency);
        publish_if_present(target.input_power_sensor_, target.currentStatus.inputPower);
        publish_if_present(target.kwh_sensor_, target.currentStatus.kWh);
        publish_if_present(target.runtime_hours_sensor_, target.currentStatus.runtimeHours);
        // Outside air temperature is a raw sensor reading and must not be
        // mapped through the indoor thermostat Fahrenheit lookup table (#724).
        publish_if_present(target.outside_air_temperature_sensor_, target.currentStatus.outsideAirTemperature);
        return true;
    }

    // Error from a 0x04 payload. data[4] and data[5] hold Mitsubishi's 4-digit check code
    // as hex digits: 0x25 0x02 is check code 2502.
    static std::string decode_error(const uint8_t* data) {
        // Bit 7 announces error-reporting availability, rather than an error.
        const uint8_t code = data[4] & 0x7F;
        const uint8_t sub = data[5];
        if (code == 0 && sub == 0) return "No Error";
        char buffer[8];
        std::snprintf(buffer, sizeof(buffer), "%02X%02X", code, sub);
        return buffer;
    }

    // Two-character check code (P5, E6) that data[6] of a 0x04 payload may hold, as described
    // in muart-group's notes on 0x04 (not yet validated on a unit with a fault): the upper
    // 3 bits pick from "AbEFJLPU", the lower 5 bits from "0123456789ABCDEFOHJLPU".
    // Writes the two characters and a terminator to out; false for 0x00 (no code) or a
    // lower index past the alphabet.
    static bool decode_two_char_code(uint8_t value, char out[3]) {
        static constexpr char FIRST[] = "AbEFJLPU";
        static constexpr char SECOND[] = "0123456789ABCDEFOHJLPU";
        const uint8_t second = value & 0x1F;
        if (value == 0 || second >= sizeof(SECOND) - 1) return false;
        out[0] = FIRST[value >> 5];
        out[1] = SECOND[second];
        out[2] = '\0';
        return true;
    }
};

}  // namespace esphome::cn105
