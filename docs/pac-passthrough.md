# PAC passthrough (dual UART)

The ESP can sit **between the heat pump and an existing CN105 controller** (for example a wired thermostat). Normally Home Assistant (through the ESP) controls the heat pump. If Home Assistant becomes unavailable, the ESP hands the bus to the original controller so the unit keeps working. When Home Assistant returns, the ESP takes control back and resynchronises.

> [!NOTE]
> In the code and in the YAML option names, **PAC** is the second UART and the **upstream controller** connected to it. The *heat pump* is on the normal `uart_id`.

- [How it works](#how-it-works)
- [Hardware](#hardware)
- [Controller baud rate](#controller-baud-rate)
- [Configuration](#configuration)
- [Running without Home Assistant or WiFi](#running-without-home-assistant-or-wifi)
- [Complete example](#complete-example)
- [Behavior in detail](#behavior-in-detail)
- [Entities](#entities)
- [Logging and troubleshooting](#logging-and-troubleshooting)
- [Limitations](#limitations)
- [Implementation notes](#implementation-notes)

## How it works

```
                 ┌──────────────────────────┐
 Upstream        │          ESP32           │        Heat pump
 controller ◄───►│ PAC_UART        HP_UART  │◄───►    (indoor unit)
 (CN105 master)  │                          │         CN105
                 └──────────────────────────┘
```

The ESP always owns the heat pump session. It runs in one of two modes:

| | Normal mode | Passthrough mode |
| --- | --- | --- |
| Who controls the heat pump | Home Assistant, through the ESP | The upstream controller |
| ESP polls the heat pump | Yes | No |
| Upstream controller sees | A virtual heat pump answered from the ESP's cache | The real heat pump, relayed frame by frame |
| Upstream SET commands | Acknowledged but **ignored** | Forwarded to the heat pump (function SETs are blocked by default, see `pac_block_functions_set`) |
| Commands from Home Assistant | Applied | Ignored |
| Remote temperature from Home Assistant | Sent to the heat pump | Still sent, and takes priority over the controller's own (see [Remote temperature](#remote-temperature)) |
| Home Assistant entities | Updated | Updated from the heat pump’s replies to the controller’s requests |

> [!NOTE]
> `pac_block_functions_set` only affects passthrough. In normal mode every SET, including function SETs, is acknowledged and ignored, and function GETs (`0x20`, `0x22`) are answered from the cache once the function settings have been read (see the cache table).

```mermaid
stateDiagram-v2
    [*] --> Normal
    Normal --> Passthrough: switch forced on OR HA unavailable for pac_passthrough_timeout
    Passthrough --> Normal: switch off AND HA available for 5 s
```

## Hardware

The PAC UART is a second, independent CN105 serial port. Wire it the same way as the heat pump side:

- CN105 is 5 V logic and ESP32 pins are 3.3 V, so the PAC side needs its own level shifter channels.
- TX and RX must be crossed: ESP TX goes to the controller's RX, and ESP RX goes to the controller's TX.
- The two UARTs must use **different pins**. Configuration validation rejects shared pins.
- Set `PAC_UART` to `baud_rate: 9600` (see [Controller baud rate](#controller-baud-rate)). The two ports do not need to match. The component sets 8 data bits, even parity and 1 stop bit on both automatically.

> [!IMPORTANT]
> This feature only changes the *data* path. Check the power arrangement for your controller and heat pump yourself; nothing in the firmware affects it.

The feature is **ESP32 only**. ESP8266 configurations fail validation if `uart_pac` is set.

> [!TIP]
> For a ready-made build with an M5Stack Atom Lite and a small interposer PCB, including Gerbers, a parts list and assembly steps, see [PAC passthrough hardware: Atom Lite interposer board](pac-passthrough-hardware-atom-lite.md).
> The same board can also be built without the controller side (U2, R2 and J3) for a lower-cost, single-port interface when you do not need passthrough.

## Controller baud rate

An unanswered controller can try more than one speed. This pattern was measured on one controller, the PAC-US445CN-1:

1. Three `CONNECT` attempts at 9600 baud, about 0.56 s apart.
2. A pause of about 1.65 s, then three attempts at 2400 baud, about 0.58 s apart.
3. Another pause, then back to step 1. A full cycle takes about 5.6 s and repeats until the controller gets a reply.

The ESP does not detect the controller's speed: `PAC_UART` listens only at its configured `baud_rate`. Set it to **9600**, and use **2400** if the controller does not connect at 9600, since other controllers may not try 9600. Before changing it, check that the heat pump session is up, because the ESP does not answer the controller until then (see [Before the heat pump session is up](#before-the-heat-pump-session-is-up)).

## Configuration

All options live under the `cn105` climate platform. Everything except `uart_pac` is optional. Every option except `ha_heartbeat_source` and `ha_heartbeat_timeout` **requires `uart_pac`**; the two heartbeat options work on their own too (see [Home Assistant availability](#home-assistant-availability)).

| Option | Type | Default | Description |
| --- | --- | --- | --- |
| `uart_pac` | UART id | none (feature off) | The UART connected to the upstream controller. Must differ from `uart_id` and must not share pins with it. |
| `pac_passthrough_timeout` | time | `60s` | How long Home Assistant must be unavailable before passthrough starts automatically. `never` disables automatic passthrough (the switch still works). It does not stop the remote temperature from being dropped when Home Assistant is lost in passthrough: that falls back to `60s` (see [Remote temperature](#remote-temperature)). |
| `ha_heartbeat_source` | text_sensor id | none | A `homeassistant` text sensor whose updates count as "Home Assistant is alive". Recommended: it is the stronger availability signal (see [Why a heartbeat is the stronger option](#why-a-heartbeat-is-the-stronger-option)). See [Home Assistant availability](#home-assistant-availability). |
| `ha_heartbeat_timeout` | time | `2min` when a source is set | Maximum time between heartbeat updates. Requires `ha_heartbeat_source`. |
| `pac_passthrough_switch` | switch | none | Forces passthrough on. Optimistic. Starts off at boot unless its `restore_mode` says otherwise (for example `RESTORE_DEFAULT_OFF` to keep the last state across reboots). |
| `pac_disconnect_switch` | switch | none | When on, the ESP ignores every frame from the upstream controller in both modes, so the controller sees a dead bus. Intended for debugging and temporary testing. Optimistic. Starts off at boot unless its `restore_mode` says otherwise (for example `RESTORE_DEFAULT_OFF`). |
| `pac_passthrough_sensor` | binary_sensor | none | Reports whether passthrough is currently active. |
| `pac_block_functions_set` | bool | `true` | In passthrough, acknowledge and drop function setting SETs (`0x1F`, `0x21`) from the controller instead of forwarding them. Set it to `false` to forward them. Function GETs (`0x20`, `0x22`) are always forwarded. Has no effect in normal mode, where all SETs are already ignored. |


### Validation rules

| Error | Cause |
| --- | --- |
| `'<option>' requires 'uart_pac'` | One of the PAC options (not the heartbeat options) is set without `uart_pac`. |
| `'ha_heartbeat_timeout' requires 'ha_heartbeat_source'` | A timeout with nothing to time. |
| `'uart_pac' must reference a different UART than 'uart_id'` | Both options point at the same UART. |
| `'uart_pac' shares pin(s) [...] with 'uart_id'` | The two UARTs overlap on a TX or RX pin. |
| `'uart_pac' requires either the 'api' or 'mqtt' component to be enabled.` | `uart_pac` is set without either `api` or `mqtt` |
| `'ha_heartbeat_source' requires either the 'api' or 'mqtt' component to be enabled.` | A heartbeat source is set without either `api` or `mqtt` |

## Running without Home Assistant or WiFi

The passthrough is a fallback, so the ESP must keep running when Home Assistant, the router or the network is down. By default ESPHome does the opposite: it reboots a device that has lost its connection.

| Component | Option | Default | Reboots when |
| --- | --- | --- | --- |
| `api` | `reboot_timeout` | `15min` | No API client has been connected for that long (Home Assistant down, or the network is). |
| `wifi` | `reboot_timeout` | `15min` | There has been no WiFi connection for that long. This also applies while the fallback access point is up, unless a client is connected to it. |
| `mqtt` | `reboot_timeout` | `15min` | The broker has not been reachable for that long. |

Each reboot interrupts the fallback. The ESP restarts, reconnects to the heat pump, and then waits `pac_passthrough_timeout` counted from boot (Home Assistant has not been available since boot) before it hands the bus back to the controller. Until then the controller talks to the virtual heat pump, so its changes are acknowledged and ignored.

Set `reboot_timeout: 0s` on `api` and `mqtt` (if you use it), and `reboot_timeout: 24h` on `wifi`:

```yaml
api:
  reboot_timeout: 0s

wifi:
  reboot_timeout: 24h

# only if you use MQTT
mqtt:
  reboot_timeout: 0s
```

> [!NOTE]
> `reboot_timeout` is ESPHome's safety net against a network stack that hangs and only recovers after a reboot, so with `0s` the ESP no longer recovers from that by itself. That is why `wifi` gets `24h` instead of `0s`: a lost WiFi connection is the case where that hang is most likely, and one reboot after a full day without WiFi costs the controller only a short interruption (see above), while a stuck stack would otherwise stay stuck. A Home Assistant outage alone does not need it, because the WiFi link is still up.

**WiFi at boot.** Also set `wifi_wait_timeout: 0s` on the `cn105` climate (the option is described in the [README](../README.md); the default is `120s`). The ESP then connects to the heat pump without waiting for WiFi, so the controller is served as soon as possible after a power cut that also took the router down.

## Complete example

### ESPHome

```yaml
uart:
  - id: HP_UART              # to the heat pump
    baud_rate: 2400
    tx_pin: GPIO21
    rx_pin: GPIO25
  - id: PAC_UART             # to the upstream controller
    baud_rate: 9600          # use 2400 if the controller does not connect at 9600
    tx_pin: GPIO19
    rx_pin: GPIO22

# Receives a value from Home Assistant that changes on a fixed schedule.
text_sensor:
  - platform: homeassistant
    id: ha_heartbeat_source
    entity_id: sensor.esphome_heartbeat
    internal: true

# Keep the ESP running while Home Assistant or the network is down (see above).
api:
  reboot_timeout: 0s

wifi:
  reboot_timeout: 24h

climate:
  - platform: cn105
    id: hp
    name: Climate Control
    uart_id: HP_UART
    uart_pac: PAC_UART
    pac_passthrough_timeout: 60s
    ha_heartbeat_source: ha_heartbeat_source
    ha_heartbeat_timeout: 2min
    # pac_block_functions_set: false   # optional, default true; false forwards the controller's function SETs
    wifi_wait_timeout: 0s            # recommended: do not wait for WiFi at boot (default 120s)
    pac_passthrough_switch:
      name: PAC Passthrough
      # restore_mode: RESTORE_DEFAULT_OFF   # optional, default ALWAYS_OFF
    pac_disconnect_switch:
      name: PAC Disconnect
      # restore_mode: RESTORE_DEFAULT_OFF   # optional, default ALWAYS_OFF
    pac_passthrough_sensor:
      name: PAC Passthrough Active
```

### Home Assistant heartbeat source

Home Assistant only pushes an entity's state to the ESP when it **changes**, so the heartbeat entity has to change on its own schedule. A trigger-based template sensor does that:

```yaml
# Home Assistant configuration.yaml
template:
  - trigger:
      - trigger: time_pattern
        seconds: "/30"
    sensor:
      - name: ESPHome heartbeat
        unique_id: esphome_heartbeat
        state: "{{ now().timestamp() | int }}"
```

If you would rather not write a template, any entity that ticks regularly works. The built-in Time & Date integration's `sensor.time` changes once a minute; in that case use `ha_heartbeat_timeout` of 3 minutes or more.

> [!WARNING]
> Do **not** use an ESP-side `template` text sensor as the source, and do not add filters or lambdas that re-publish or replace the value on a timer. Those make the ESP generate the very events the heartbeat is supposed to observe, so a dead Home Assistant would still look alive.

Choose `ha_heartbeat_timeout` as at least three times the entity's tick period, so one missed update does not flip the state.

## Behavior in detail

### Normal mode

The ESP polls the heat pump as usual. The upstream controller talks to a virtual heat pump:

| Controller sends | ESP does |
| --- | --- |
| `CONNECT` (`0x5A` or `0x5B`) | Replies locally `0x7A` or `0x7B`, respectively, once the ESP's heat pump session is fully established; before that it is not answered (see [Before the heat pump session is up](#before-the-heat-pump-session-is-up)). The `0x7B` response is cached from the heat pump and sent to the PAC. Never forwarded. |
| Info request (`0x42`) | Replies with the last cached heat pump response for that request code, **if it is at most 30 s old, or two poll intervals if that is longer** (function settings have no age limit). Otherwise stays silent, so the controller never receives stale data. |
| SET (`0x41`) | Replies with an acknowledgement and **ignores the change**. The decoded fields are written to the log at DEBUG level. |
| Anything else | Ignored. |

Frames with a bad checksum, or with the wrong header bytes, are dropped.

The cache holds one slot of up to 32 bytes each for each of the eight polled codes; other codes are never cached. It is filled by the ESP's own polling, so only codes the ESP actually polls can be answered:

| Code | Content | Answerable when |
| --- | --- | --- |
| `0x02` | Settings | Always |
| `0x03` | Room temperature | Always |
| `0x04` | Error info | Always |
| `0x06` | Status | Always |
| `0x09` | Standby / sub-modes | Always |
| `0x42` | HVAC options | Only if an air purifier, night mode or circulator entity is configured |
| `0x20`, `0x22` | Function settings | Once read: by `hardware_settings` polling (default every 24 h), the functions get button, or a controller read relayed during passthrough. No age limit, since function settings rarely change and the ESP re-reads them after its own changes. A part is dropped from the cache when a function SET for it is written, by the ESP or forwarded from the controller, until it is read again |

> [!NOTE]
> Changes made on the upstream controller in normal mode are **discarded**. The controller will read the previous values back from the cache and its display will revert. This is intentional: Home Assistant is the only controller until passthrough starts.

### Entering and leaving passthrough

The decision runs on every loop pass:

```
if switch_forced:                    passthrough
elif passthrough active:             stay until HA has been available for >= 5 s
else:                                enter when auto enabled AND HA unavailable for >= pac_passthrough_timeout
```

- **Automatic start:** `pac_passthrough_timeout` is measured from the moment Home Assistant became unavailable. If Home Assistant has never been available since boot, it is measured from boot.
- **Quiet moment:** the ESP only switches *into* passthrough when no poll cycle is running, no HA-originated change (including a hardware setting, or a functions write waiting to be retried) is waiting to be sent, no functions write or power restore (`restore_state_after_functions`) is in flight, and no request is waiting for a heat pump reply. If any of those is false, it waits and re-checks.
- **Return hold-off:** after Home Assistant comes back, passthrough continues for 5 more seconds. This stops a flapping connection from bouncing the bus between masters. Passthrough continues while HA is down.
- **Pending reply:** the ESP only switches *out of* passthrough when no forwarded controller request is waiting for the heat pump's reply, so that reply still reaches the controller and is not mistaken for one of the ESP's own. A forwarded controller request with no reply stops counting after 500 ms. So does one of the ESP's own requests (for example its remote temperature packet) while in passthrough, so that a controller retry is not refused as pipelined. Outside passthrough the ESP's own requests wait 2 s.
- **Switch:** turning the switch **off** releases the forced state, and the automatic rules decide what happens next. If Home Assistant has been available for at least 5 s, passthrough ends immediately. If Home Assistant is unavailable, or only just returned, passthrough continues under the rules above.

Total time before a Home Assistant failure hands over the bus:

| Failure | Time to passthrough |
| --- | --- |
| API connection lost | Time for the API to notice the loss + `pac_passthrough_timeout` |
| Heartbeat stops (connection still up) | `ha_heartbeat_timeout` + `pac_passthrough_timeout` |

**On entry** the ESP discards queued Home Assistant changes and the power it saved for `restore_state_after_functions`, and publishes the passthrough sensor. The remote temperature keep-alive keeps running, unless Home Assistant is unavailable, in which case the remote temperature is dropped (see [Remote temperature](#remote-temperature)).

**On exit** the ESP:

1. Discards anything queued during passthrough, and the power saved for `restore_state_after_functions`: the ESP reads the controller's `0x02` polls during passthrough, and the controller may have changed the power since, so restoring that old power would override it.
2. Clears its memory of the last user vane and temperature, so stale values are not re-sent in the next command.
3. Resets its view of the current settings, which forces a full resync on the next poll so Home Assistant sees whatever the controller changed.
4. Re-reads the function settings (`0x20`, `0x22`) if a controller function SET was forwarded during passthrough, **and** something uses them: `hardware_settings` are configured, or the functions were read earlier with the get button. Otherwise no functions read is started, because a functions read can switch some units off (see `restore_state_after_functions` in the README). Function reads that were given up earlier stay given up (the next function write from Home Assistant refreshes its own table first).
5. Publishes the passthrough sensor.

### Passthrough mode

- **Relay:** every `SET` and info request from the controller is written unchanged to the heat pump, except:
  - temperature packets while a remote temperature is active (see [Remote temperature](#remote-temperature));
  - function setting SETs (`0x1F`, `0x21`) when `pac_block_functions_set` is `true` (the default). These are acknowledged to the controller, logged at DEBUG, and not forwarded.

  The heat pump's `0x61` (acknowledgement) and `0x62` (data) replies are written back to the controller.
- **One request at a time:** the ESP tracks one outstanding request. A reply is only relayed if it arrives within 500 ms of the forwarded request **and answers it**: an info request (`0x42`) is answered only by a `0x62` data reply carrying the same code, and a SET (`0x41`) only by a `0x61` acknowledgement. Any other frame is neither relayed nor cached, and the request still counts as unanswered if no matching reply follows. Controllers must not pipeline requests. The timeout is shorter than the controller's own retry interval (about 650 ms), so a retry after a lost reply finds the bus free.
- **No polling:** the ESP stops its own poll cycle and does not apply Home Assistant commands. The one thing it still writes to the heat pump is the remote temperature (see [Remote temperature](#remote-temperature)).
- **`CONNECT` is still answered locally** and never forwarded, but only once the ESP's own heat pump session is fully established (see [Before the heat pump session is up](#before-the-heat-pump-session-is-up)). A `0x5A` gets a plain `0x7A`. A `0x5B` gets the heat pump's cached installer reply, and gets no answer at all if the heat pump did not accept installer mode for the ESP.
- **Commands from Home Assistant** to the climate entity are ignored with a warning, and the entity state is republished so the UI snaps back.
- **Entities update passively** as the controller polls the heat pump. Replies for codes `0x02`, `0x03`, `0x04`, `0x06`, `0x09` and `0x42` are decoded after being relayed. Function setting replies (`0x20`, `0x22`) are relayed but not decoded, so a controller reading them cannot disable the ESP's own `hardware_settings`. Sensors for codes the controller never requests stay stale.

### Before the heat pump session is up

Passthrough may start before the ESP has finished its own handshake with the heat pump, for example when Home Assistant is not reachable at boot, or while the ESP reconnects after a session loss. The upstream controller is then held off completely: **every frame it sends is dropped, `CONNECT` (`0x5A` and `0x5B`) included.** The gate opens only when the ESP's session is fully established, that is after the standard handshake **and** the installer handshake (or its timeout).

This is deliberate. Until the installer handshake has finished, the ESP does not know whether the unit accepts installer mode. A controller `CONNECT` answered earlier could only get a user-mode reply. The controller would then fail to open an installer session, and, if the heat pump answered its requests in the meantime, it could start working in user mode and never reconnect, even though the unit supports installer mode. Left unanswered, the controller retries its `CONNECT` and gets the final answer. The controller may log a few failed attempts when it starts together with the ESP.

The same gate applies to everything else the controller sends (info requests and SETs), in both modes, and to the first seconds after a session loss (see [Health check](#health-check)).

### Disconnect switch

`pac_disconnect_switch` isolates the upstream controller without touching its wiring. It is a debugging and temporary testing aid, not a switch for normal operation. It deliberately works while passthrough is active, so that you can force a reconnect sequence.

- While on, every frame from the controller is dropped before it is handled. There is no connect reply, no cached info reply, no SET acknowledgement and no forwarding. The controller typically shows a communication error.
- It applies in both modes. It does **not** change when passthrough starts or ends.
- In passthrough, turning it on leaves nobody commanding the heat pump. The ESP does not poll in passthrough, so Home Assistant entities stop updating and the unit keeps its last settings. An active remote temperature is still sent.
- Turning it off needs no resync. The controller reconnects on its next `CONNECT`.
- A heat pump reply to a request forwarded just before the switch was turned on is still relayed once.
- It is not meant to stay on. Do not leave it on, above all while Home Assistant is down: nothing will be controlling the unit.

### Health check

While in passthrough the ESP watches the heat pump session:

- A forwarded request with no matching reply within 500 ms counts as a failure (a reply of the wrong type, or with the wrong code, does not match).
- After 3 consecutive failures, or if the session is lost, the ESP reconnects to the heat pump (`Heat pump session lost during PAC passthrough, reconnecting...`).
- Reconnects are at least 15 s apart.
- The controller is the manufacturer's own (or licensed) interface to the heat pump, and the CN105 request and reply codes are well documented. It is not expected to poll a code the unit does not support, so repeated unanswered forwards normally point to the heat pump wiring or session, not to the controller. This check is a safety net. A controller that keeps polling an unsupported code, which would make the ESP reconnect every 15 s (the minimum interval), is very unlikely, so the ESP keeps no list of "unsupported" codes.
- Passthrough **stays active** during the reconnect. Controller frames are dropped until the heat pump answers the new `CONNECT`.

### Home Assistant availability

Home Assistant counts as **available** only when both of these are true:

1. **Transport:** at least one API client that has **subscribed to entity states** is connected. The ESP uses whichever check your ESPHome version offers: `is_connected(true)` on 2025.12 to 2026.2, and `is_connected_with_state_subscription()` on 2026.3 and later. Before 2025.12 there is no such check, so it falls back to `is_connected()`, which is true for any connected client. Home Assistant subscribes to states, so it counts. A client that is merely connected, or still in its handshake, does not (except on the fallback). If the API is not compiled in, `mqtt::global_mqtt_client->is_connected()` is used instead, which only means the broker is reachable. If both are compiled in, only the API is checked.
2. **Heartbeat:** the last heartbeat is younger than `ha_heartbeat_timeout`. If no timeout is configured, this check always passes. Once the heartbeat has been older than the timeout, it stays stale until the next heartbeat arrives, so it cannot look fresh again when the 32-bit millisecond clock wraps after about 49.7 days of uptime.

Home Assistant availability is tracked whenever `uart_pac` or `ha_heartbeat_source` is configured, and every change is logged at INFO (`Home Assistant is now available` / `unavailable`, tag `HA`). With only a heartbeat source and no `uart_pac`, that log is all it does.

At boot the heartbeat is treated as fresh, so for roughly the first `ha_heartbeat_timeout` after boot only the transport check applies. After that, a heartbeat must have arrived.

#### Why a heartbeat is the stronger option

The transport check is a good default and needs no configuration, but it only shows that a state-subscribed client is connected. A heartbeat shows that Home Assistant is actively pushing state. It is the signal to use when the passthrough fallback matters to you:

- **Log viewers count.** Since ESPHome 2026.4, `esphome logs` and the Device Builder log viewer subscribe to entity states by default, so they pass the transport check unless run with `--no-states`. With one open, Home Assistant looks available while it is down, and passthrough does not start.
- **MQTT only proves the broker is up.** Home Assistant can be down while the broker keeps running, so with MQTT and no heartbeat, passthrough never starts on its own.
- **Connected is not working.** Home Assistant can hold the API connection while it has stopped pushing state, for example a frozen instance. Only the heartbeat notices.
- **The cost is small.** It is one `homeassistant` text sensor that changes regularly (see `ha_heartbeat_source`). A missing heartbeat makes Home Assistant count as unavailable, so a heartbeat can only make the ESP hand the bus over sooner, never later.

Without a heartbeat source the transport check is the only signal, which is fine if you do not keep log viewers or other state-subscribing tools connected to the ESP.

### Remote temperature

Remote temperature works the same way in both modes. Values from Home Assistant are stored, the keep-alive repeats the last value, and `remote_temperature_timeout` clears it if Home Assistant stops updating it, which sends the heat pump back to its internal sensor. Passthrough does not pause any of this, and additionally drops the value when Home Assistant is lost (see below).

What passthrough changes is who else may talk to the heat pump, so the ESP keeps sending the remote temperature and gives it priority over the controller's:

| Situation | Temperature the heat pump uses |
| --- | --- |
| Normal mode, no remote temperature | The heat pump's internal sensor. The controller's temperature packets are acknowledged and ignored. |
| Normal mode, remote temperature active | The remote temperature. |
| Passthrough, remote temperature active | The remote temperature. The ESP keeps sending it and **acknowledges the controller's temperature packets without forwarding them**, so they cannot override it. |
| Passthrough, remote temperature timed out, dropped or never set | The controller's temperature if it sends one (its packets are forwarded as usual), otherwise the heat pump's internal sensor. |

- The remote temperature is **active** while the last value received is non-zero and has not timed out or been dropped.
- New values are sent immediately. Otherwise the keep-alive resends the last value every `remote_temperature_keepalive_interval` (default 20 s). With the keep-alive set to `0s`, only new values from Home Assistant are sent, as in normal mode.
- The ESP keeps the controller's last temperature during passthrough, even while its packets are not forwarded.
- When `remote_temperature_timeout` expires during passthrough, the ESP cancels the timeout and the keep-alive and sends a single remote temperature packet to the heat pump:
  - with the controller's last temperature, if it arrived within the last 25 s (the default keep-alive interval plus 5 s; this does not follow `remote_temperature_keepalive_interval`);
  - otherwise "revert to internal sensor".

  Nothing is re-armed until Home Assistant sends a new non-zero value. From that point the controller's temperature packets are forwarded again.
- **Home Assistant lost:** in passthrough, once Home Assistant has been unavailable for `pac_passthrough_timeout` (`60s` when that is `never`), the ESP drops the remote temperature, even if `remote_temperature_timeout` is `never`. The controller's temperature packets are then forwarded. Until one arrives, the heat pump uses its internal sensor.
  - When passthrough starts automatically, this happens immediately. When it is forced by the switch while Home Assistant is available, the value is kept until Home Assistant has been gone that long.
  - It happens once per outage. A source that does not depend on Home Assistant, such as a sensor on the ESP, becomes active again with its next reading.
  - A value from Home Assistant returns when Home Assistant next sends one. If you push values with an action, send the current value again after a restart or reconnect.
  - With `pac_passthrough_timeout: never`, passthrough never starts automatically, but it can still be forced by the switch. In that case the value is dropped once Home Assistant has been unavailable for `60s` (the default timeout), so a dead Home Assistant's last value cannot block the controller's temperature forever.
- A controller that never sends temperature packets is unaffected: the remote temperature simply keeps flowing.
- Nothing special happens when passthrough ends: the ESP does not send a "revert to internal sensor" packet. The stored value, or zero if it timed out or was dropped, is what the ESP will send next. If the heat pump was using the controller's temperature (forwarded, or sent by the ESP after a timeout) and Home Assistant sends no new value, the unit keeps it until its own internal timeout expires, after which it falls back to its internal sensor (reported to be about 30 minutes).
- **Old controller values are discarded.** The ESP forgets the controller's last temperature once it is more than 25 s old, so a long-dead value cannot look recent again when the 32-bit millisecond clock wraps after about 49.7 days of uptime.
- Remote temperature packets are only sent when no controller request is waiting for a reply, so replies cannot be mixed up. A packet that has to wait is sent a moment later.

## Entities

| Entity | Option | Notes |
| --- | --- | --- |
| Switch | `pac_passthrough_switch` | On forces passthrough regardless of Home Assistant. Starts off at boot unless `restore_mode` restores it. |
| Switch | `pac_disconnect_switch` | On drops all traffic from the upstream controller, in both normal and passthrough mode. For debugging and temporary testing only. Starts off at boot unless `restore_mode` restores it. |
| Binary sensor | `pac_passthrough_sensor` | On while passthrough is active. Starts off. |

## Logging and troubleshooting

Set `logger: level: DEBUG` to see the decoded controller commands and packet dumps. Relevant tags:

| Tag | Content |
| --- | --- |
| `PAC` | State changes, decoded upstream SET commands, dropped frames |
| `PAC_READ` / `PAC_WRITE` | Raw frames to and from the controller (DEBUG builds only) |
| `PAC_FWD` | Frames forwarded from the controller to the heat pump (passthrough, DEBUG builds only) |
| `PAC_RLY` | Heat pump replies relayed to the controller (passthrough, DEBUG builds only) |

Example of a decoded command in normal mode:

```
[D][PAC]: SET 0x01 from upstream ignored (HA in control): mode=HEAT temp=21.5C fan=AUTO
```

| Message or symptom | Meaning and fix |
| --- | --- |
| `Home Assistant is now unavailable` / `available` | Availability changed. The passthrough timer starts or resets here. |
| `Entering PAC passthrough` / `Leaving PAC passthrough` | Mode changes. |
| Controller never connects | Check TX/RX crossing, level shifting, baud rate (try 9600, then 2400, see [Controller baud rate](#controller-baud-rate)) and that the PAC pins are not shared with the heat pump UART. |
| `dropping invalid frame` | Bad checksum or wrong header, usually wiring noise or a wrong baud rate. |
| `no cached reply for 0x.., not answering` | The ESP has not polled that code (see the cache table). |
| `cache for 0x.. is stale, not answering` | The data is older than the limit (30 s, or two poll intervals if that is longer), for example because the heat pump stopped answering the ESP's polls. |
| `dropping upstream frame: heat pump session is down` | The controller spoke during passthrough while the ESP had no heat pump session. |
| `No heat pump reply to forwarded request (n/3)` | A request relayed from the controller got no heat pump reply within 500 ms. The count is of consecutive failures: any relayed reply resets it to 0, so an occasional lost frame never causes a reconnect. After 3 in a row the ESP logs `Heat pump session lost during PAC passthrough, reconnecting...` and reopens the heat pump session. Passthrough stays active during the reconnect, and upstream frames are dropped until the handshake completes. |
| `Heat pump session lost during PAC passthrough, reconnecting...` | Three forwarded requests in a row went unanswered, so the ESP reconnects. Reconnects are at least 15 s apart. If it repeats: check the heat pump UART wiring, then look at the logged request codes with `PAC_FWD` at DEBUG. A controller is not expected to poll a code the unit does not support, so check the wiring and the session first. Other codes being answered in between reset the count. |
| `Ignoring command: PAC passthrough is active` | Expected: Home Assistant cannot control the unit in passthrough. |
| `Upstream remote temperature ignored: ESP remote temperature .. is active` | Expected: a controller temperature packet was acknowledged but not forwarded because a remote temperature from Home Assistant is active. |
| `swallowing heat pump reply to ESP remote temperature packet` | Expected: the heat pump's acknowledgement of the ESP's own temperature packet was not relayed to the controller. |
| `dropping HP frame (cmd=0x.., code=0x..): no pending request matches it` | A heat pump frame arrived that no request was waiting for, or that does not match the forwarded request (wrong type, or for a data reply a different code than the one requested). It was neither relayed nor cached. An occasional line is harmless, for example a reply that arrived after the 500 ms timeout. Repeated lines for the same code mean the unit answers that request with another code: the request then times out and counts towards the three failures that trigger a reconnect. Trace it with `PAC_FWD` and `READ` at DEBUG. A data frame with no payload is dropped as `dropping HP data frame without a code`. |
| `Home Assistant unavailable: dropping the remote temperature` | Expected: the remote temperature was dropped during passthrough so that the controller's temperature, or the internal sensor, can take over (see [Remote temperature](#remote-temperature)). |
| `No remote temperature from Home Assistant: sending the controller's ..` | Expected: Home Assistant's remote temperature timed out or was cleared during passthrough, so the controller's last temperature was sent instead (see [Remote temperature](#remote-temperature)). |
| `No recent controller remote temperature either, reverting to internal sensor` | Expected: Home Assistant's remote temperature timed out or was cleared during passthrough and the controller has not sent one within the last 25 s, so the heat pump goes back to its internal sensor. |
| `Controller changed function settings: re-reading them` | Expected: passthrough ended after a controller function SET was forwarded, so the ESP reads the function settings again. |
| `Controller changed function settings: nothing uses them, not re-reading` | Expected: the same, but no `hardware_settings` are configured and the functions were never read, so there is no copy to refresh. |
| Never enters passthrough | Check that a pending change is not blocking the quiet-moment check, and that `pac_passthrough_timeout` is not `never`. |
| The controller gets no answer for a while after a reboot or a reconnect | Expected: it is held off until the heat pump session is fully established (see [Before the heat pump session is up](#before-the-heat-pump-session-is-up)). Look for `heat pump not connected, dropping upstream frame` at DEBUG. |
| Enters passthrough about a minute after boot | Home Assistant was not available. Check the API connection and the heartbeat entity. |
| Enters passthrough repeatedly | The heartbeat entity is not updating, or `ha_heartbeat_timeout` is shorter than three tick periods. |
| `Upstream functions SET 0x%02X ignored: in passthrough` | Expected when `pac_block_functions_set` is `true`. The SET was acknowledged to the controller and not forwarded. |
| `force disconnect is active, dropping upstream frame` | Expected while `pac_disconnect_switch` is on. Turn it off to let the controller talk again. |

> [!TIP]
> To trace a frame through passthrough, enable `PAC_READ`, `PAC_FWD`, `READ` and `PAC_RLY` at DEBUG. A `PAC_READ` with no `PAC_FWD` was dropped (a nearby `PAC` line gives the reason). A `PAC_FWD` with no `READ` got no heat pump reply. A `READ` with no `PAC_RLY` was not relayed, for example because it was swallowed as the ESP's own remote temperature ack.

## Limitations

- **Controller changes are ignored in normal mode.** The acknowledgement tells the controller its change succeeded, but it did not.
- **Not all info requests are answered** in normal mode (see the cache table).
- **Latency follows the controller’s poll rate.** A controller SET is acked with no state, so HA learns the new value when the controller next reads 0x02. Most wall controllers poll every few seconds.
- **The transport check cannot tell Home Assistant from other state-subscribing clients.** Only clients that subscribed to entity states count, which filters out plain API connections. Since ESPHome 2026.4, though, `esphome logs` (and the Device Builder log viewer) subscribes to states by default unless it runs with `--no-states`, so a log viewer still makes the API look available. With MQTT only the broker connection is checked, and before ESPHome 2025.12 any connected API client counts. Configure a heartbeat source if you need to detect "connected but Home Assistant is not really there" (see [Why a heartbeat is the stronger option](#why-a-heartbeat-is-the-stronger-option)).
- **Replies must match their request.** In passthrough, a heat pump reply is relayed only if it has the type of the forwarded request (`0x61` for a SET, `0x62` for an info request) and, for an info request, the same code. A unit that answers an info request with a different code gets that reply dropped, and the request counts as unanswered.
- **Controller temperatures are overridden, not merged.** While a remote temperature is active, the controller's own temperature packets are acknowledged and dropped. If the heat pump does not answer a remote temperature packet sent by the ESP, a controller acknowledgement arriving in the next 500 ms can be swallowed instead of relayed. This is rare and heals itself on the next request.
- **The forced passthrough and disconnect switches are not persisted.** Both are off after every reboot unless `restore_mode` is set.
- **A heartbeat source is only a freshness signal.** It proves Home Assistant is pushing state, not that your automations are working.
- **Baud rate and parity of `PAC_UART`** are not validated beyond what the component forces (8E1). Set `baud_rate` yourself (see [Controller baud rate](#controller-baud-rate)).
- **Forwarded function SETs change the unit's settings.** By default (`pac_block_functions_set: true`) a controller's function SETs are acknowledged and dropped. With `pac_block_functions_set: false`, they reach the heat pump. The session privilege is the ESP's own (see `installer_mode`), so a standard session may be ignored by the unit. The ESP's own copy of the function settings is not updated by forwarded SETs, so it re-reads them when passthrough ends (when something uses them, see above). Until then, the hardware setting entities in Home Assistant may show the old values.
- **`restore_state_after_functions` does not cover the controller.** The power is saved and restored only around the ESP's own functions reads and writes. Function GETs and SETs the controller makes in passthrough are relayed as they are: restoring the power after them is the controller's job, as it is when it talks to the unit directly.
- **The PAC cache only holds replies the ESP was waiting for.** A reply that arrives after its request timed out is neither used nor cached, so the controller is never answered from it. While the ESP writes the function settings itself (outside passthrough), the cached function replies are dropped before the write is sent and refilled by the read back, so the controller is never answered with the values from before the write.

## Implementation notes

| File | Role |
| --- | --- |
| `climate.py` | Options, validation, and PAC UART configuration |
| `ha_availability.cpp` | Home Assistant availability: the transport check (API or MQTT), the heartbeat callback and its stale latch, and the logged availability changes |
| `esphome_compat.h` | Compile-time shims for ESPHome API differences, including the API client state-subscription check used by the availability test |
| `pac_readings.cpp` | PAC frame handling, cache, passthrough state machine, health check (reconnects after repeated unanswered forwards), passthrough response snooping, function SET blocking, and a periodic sweep that latches stale timestamps (controller temperature, cache entries) before their 32-bit ages can wrap (the heartbeat is latched the same way in `ha_availability.cpp`) |
| `cn105_protocol.h` | Pure, unit-tested protocol logic: `build_frame()`, the heartbeat freshness check, the passthrough entry and exit decision, the PAC cache slot mapping and age limit, the stale-latch and age helpers (`latch_stale()`, `is_older_than()`), the remote temperature to send during passthrough, the reconnect decision, the upstream frame gate (`pac_frame_gate()`), the SET dispatch (`pac_passthrough_set_action()`), the entry check (`is_quiet_for_passthrough_entry()`) and the Home Assistant loss drop (`should_drop_remote_temperature_on_ha_loss()`) |
| `pac_response_cache.h` | The replies served to the controller in normal mode: slots, age limit and stale latch, and invalidation around function writes. Pure and unit-tested |
| `frame_parser.h` | Frame assembly, shared by the heat pump and PAC parsers |
| `bus_gate.h` | Tracks the one request waiting for a heat pump reply, so replies are matched to the right sender and lost forwards time out. Forwarded requests also record the reply type and, for info requests, the code they expect |
| `pac_force_switch.h` | The optimistic switch class behind both `pac_passthrough_switch` and `pac_disconnect_switch`; the climate's callback decides what each one forces |
| `hp_readings.cpp` | Routes heat pump `0x61` and `0x62` frames to the relay or the normal decoders, decodes snooped 0x62 replies |
| `hp_writings.cpp` | Builds the remote temperature packet; in passthrough it is written without the heat pump activity check |
| `climateControls.cpp` | Rejects climate commands while in passthrough |
| `componentEntries.cpp` | Drains the PAC UART and runs the state machine in `loop()`. Expired requests are collected before PAC frames are processed, so lost forwards are counted |
