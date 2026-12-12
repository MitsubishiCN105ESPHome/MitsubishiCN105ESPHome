#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <cstdio>

namespace esphome {

    class CN105Climate; // forward declaration

    struct InfoRequest {
        const char* id;
        const char* description;
        uint8_t code;                 // e.g. 0x02, 0x03, 0x06, 0x09, 0x42
        uint8_t maxFailures;          // disable after this many soft failures
        uint8_t failures;             // current failure count
        bool disabled;                // permanently disabled when not supported
        bool awaiting;                // awaiting a matching response
        uint32_t soft_timeout_ms;     // optional: skip forward on timeout without blocking cycle
        uint32_t interval_ms;         // Minimum time between requests for this specific code
        uint32_t last_request_time;   // Last time this request was sent (millis)
        std::string timeout_name;     // unique scheduler name for soft-timeout
        const char* log_tag;          // Custom log tag (optional), defaults to LOG_CYCLE_TAG logic

        // Optional condition to decide whether this request should be sent in this device/config
        std::function<bool(const CN105Climate&)> canSend;

        // Optional response handler invoked when the matching response (code) is received
        std::function<void(CN105Climate&)> onResponse;

        // Optional: called right after onResponse. Returning true takes the cycle over (e.g. to send the
        // functions power restore): the scheduler sends nothing more until the owner calls
        // RequestScheduler::resume_after(code), or until hold_timeout_ms has passed, whichever comes first.
        // A held cycle can therefore never stall.
        // Bus discipline (see bus_gate.h): the handler runs in the call that received the reply, so the
        // previous request is complete and the bus is free. Whatever it sends must claim the bus in that
        // same call (before returning true), and the owner resumes the cycle only when that packet's reply
        // or timeout has arrived: send -> wait for reply/timeout -> send next. Never leave the bus idle
        // between the handler and the claim.
        std::function<bool(CN105Climate&)> holdNext;

        // Optional: called when the request is given up on after a soft timeout (after failures and
        // disabled were updated). Same contract as holdNext: true holds the cycle for hold_timeout_ms at most.
        // @param disabled  the request has just been disabled (not supported): do not retry it
        std::function<bool(CN105Climate&, bool disabled)> onTimeout;

        // Longest a hold taken by holdNext/onTimeout may last
        uint32_t hold_timeout_ms = 3000;

        InfoRequest(
            const char* id,
            const char* description,
            uint8_t code,
            uint8_t maxFailures = 3,
            uint32_t soft_timeout_ms = 0,
            uint32_t interval_ms = 0,
            const char* log_tag = nullptr
        ) : id(id), description(description), code(code), maxFailures(maxFailures), failures(0), disabled(false), awaiting(false), soft_timeout_ms(soft_timeout_ms), interval_ms(interval_ms), last_request_time(0), timeout_name(""), log_tag(log_tag), canSend(nullptr), onResponse(nullptr), holdNext(nullptr) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "info_timeout_0x%02X", code);
            timeout_name = buf;
        }
    };
}


