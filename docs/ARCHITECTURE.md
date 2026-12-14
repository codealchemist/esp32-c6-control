# ESP32-C6 Remote Control Panel — Architecture Plan

## 1. Goal

A battery/wall-powered ESP32-C6 device with a 172×320 px display acts as a
physical remote control for a local backend ("the server"), communicating
over a local **MQTT broker** rather than HTTP. The device:

- Authenticates to the MQTT broker (connection-level credentials/TLS — see
  §8).
- Presents a configurable menu of **tasks** (direct actions, e.g. "Lights
  On") and **folders** (nested menus, e.g. "Messages") as a two-icon-visible
  horizontal carousel.
- Sends the selected task as an **MQTT publish**, optionally with a
  parameter (volume, brightness, …) that can be dialed in with a rotary
  encoder before sending.
- Receives push messages from the server (text + optional icon) via an
  **MQTT subscription**, queues them, and displays them in a scrollable
  text view.
- Is driven by a single physical button (short press = Back, long press =
  Home) plus a **KY-040** rotary encoder whose rotation is the main
  navigation/adjustment control and whose integrated push-button is
  select/confirm (§2, §6.2).
- Is fully described by a JSON document: menu tree, tasks, default params,
  whether a param is encoder-adjustable, icons, and list bindings. A default
  config is flashed with the firmware; the server can push a replacement at
  runtime.
- On first boot (or after a factory reset) has no Wi-Fi or MQTT broker
  details yet, and acquires them via a **BLE provisioning** flow (§11).

## 2. Hardware

The panel runs on the **Waveshare ESP32-C6-Touch-LCD-1.47**. Full specs,
dimension drawings and the 18650 cell are in
[`hardware/case/SPECS.md`](../hardware/case/SPECS.md); every pin is in
[`poc/src/pins.h`](../poc/src/pins.h).

| Item    | What it is | Notes |
| ------- | ---------- | ----- |
| MCU     | ESP32-C6FH8: RISC-V, Wi-Fi 6, Bluetooth 5 LE, 8 MB flash, no PSRAM | LVGL draws from internal RAM |
| Display | 1.47" IPS, 172 × 320, **JD9853** on SPI (SCLK 1, MOSI 2, CS 14, DC 15, RST 22, backlight 23) | Used in landscape (320 × 172) |
| Touch   | **AXS5106L** capacitive, I2C (SDA 18, SCL 19, RST 20, INT 21) | Shares the bus with the onboard QMI8658A IMU |
| Input   | BOOT button (GPIO8) as Back/Home, a **KY-040** rotary encoder with push (CLK 3, DT 7, SW 4) and a shortcut button (GPIO17) | Wiring: [`WIRING_ROTARY_ENCODER.md`](WIRING_ROTARY_ENCODER.md). GPIO3/4 are the microSD's lines, so no card with the encoder fitted |
| Storage | Onboard flash, LittleFS partition | microSD unused |
| Power   | USB-C, or one 18650 on `VBAT` (ETA6098 charger, 2 A) | Battery level on GPIO0 through a 1:3 divider. The [case](../hardware/case/README.md) holds the cell |

### The board without touch

The firmware also builds for the **Waveshare ESP32-C6-LCD-1.47**, the same
size board without touch: `pio run -e esp32-c6-lcd` (the default target is
the touch board). `-DBOARD_C6_LCD` switches `pins.h`, the display and touch:

| | ESP32-C6-Touch-LCD-1.47 | ESP32-C6-LCD-1.47 |
|---|---|---|
| Display | JD9853: SCLK 1, MOSI 2, CS 14, DC 15, RST 22, backlight 23 | ST7789: SCLK 7, MOSI 6, CS 14, DC 15, RST 21, backlight 22 |
| Touch and IMU | AXS5106L and QMI8658A on I2C 18/19 | none: the menu is driven by the encoder and BOOT |
| BOOT button | GPIO8 | GPIO9 (GPIO8 is an RGB LED, kept off) |
| microSD | GPIO1-4 | GPIO4-7 |
| Battery | charger and level on GPIO0 | none (shows "none") |
| Encoder, shortcut | CLK 3, DT 7, SW 4; shortcut 17 | **not confirmed**: CLK 18, DT 19, SW 20; shortcut 17 |

Waveshare doesn't publish this board's header pinout, so its encoder pins
are free GPIOs to check against the header's silkscreen. Some of these
boards carry the ESP32-C6FH8 (8 MB) instead of the FH4 (4 MB) Waveshare
lists. To tell the boards apart: the touch board answers on I2C at 0x63
and 0x6B (`[I2C]` lines at boot if touch fails); this one has nothing on
I2C and pull-ups on GPIO4-7.

These are isolated behind a HAL layer (§6.1) specifically so a wrong
assumption is a one-file fix, not a rearchitecture.

## 3. Technology stack

| Layer          | Choice                                                                                                                        | Why                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| -------------- | ----------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Build system   | **PlatformIO**, Arduino framework for ESP32 (`espressif32` platform)                                                          | Fastest path to a working display + network stack on C6; ESP-IDF-native is more work for no benefit here since we're not fighting RTOS internals directly                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| UI framework   | **LVGL v9**                                                                                                                   | Only realistic choice for icon carousel + lists + scrolling text + rotary-encoder input groups on a device this small. LVGL's `indev` model natively supports encoder-as-navigation, which maps directly onto our nav/param/scroll modes                                                                                                                                                                                                                                                                                                                                                                                                  |
| Display driver | **LovyanGFX** (preferred over TFT_eSPI for cleaner multi-panel config and rotation handling) as the LVGL flush backend        | Swappable at the HAL boundary if the panel controller assumption is wrong                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| Networking     | Arduino `WiFi.h` for Wi-Fi; **ESP-IDF's `esp_mqtt_client`** (the `mqtt` component) for a single bidirectional MQTT connection | Replaces both the outbound REST client and the inbound async HTTP server with one connection: built-in TLS (mqtts), QoS 0/1/2, automatic reconnect with backoff, and Last Will and Testament (LWT) for online/offline presence — more robust and lower-overhead than polling/REST for this push-and-command pattern. Available from Arduino sketches on PlatformIO's `espressif32` platform because arduino-esp32 bundles the full ESP-IDF component tree. (Pure-Arduino fallback: `PubSubClient` — simpler API, but blocking, small fixed message buffer, and clunkier TLS setup; not recommended if "robust and performant" is the bar) |
| Config format  | JSON via **ArduinoJson v7**                                                                                                   | Streaming-friendly, low RAM overhead, well-suited to the fixed config tree                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| Storage        | **LittleFS** for config/assets/icons, **NVS (Preferences)** for secrets (auth token, Wi-Fi creds)                             | Standard split: bulk/replaceable data in FS, small sensitive data in NVS                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| Icons          | LVGL C-array images baked in for defaults (sourced from Icons8, converted at build time — §12); **PNG** files on LittleFS, decoded via LVGL's built-in PNG decoder (`LV_USE_LODEPNG`), for server-pushed icons             | Baking defaults avoids a runtime image decoder for the common case. Pushed icons are PNG specifically because that's the format Icons8's free downloads come in (§12.2) — the backend can attach any Icons8 PNG straight to a message/config push without running its own image-conversion pipeline, which only the firmware build needs (§12)                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| Provisioning   | ESP-IDF's `wifi_provisioning` component (built on `protocomm`) over **BLE**                                                   | Standard, battle-tested first-time-setup path for ESP32 devices; carries Wi-Fi credentials over its built-in endpoint and MQTT broker config over a custom endpoint we register alongside it (§11). Chosen over a SoftAP+HTTP captive portal specifically to avoid ever running an HTTP server on-device, matching the MQTT-only stance on steady-state networking                                                                                                                                                                                                                                                                        |

Display and input hardware are now both confirmed — nothing left in this
table is still an open assumption.

## 4. High-level module map

```
┌─────────────────────────────────────────────────────────────┐
│                            app/                              │
│   AppController — top-level state machine, owns everything   │
└───────┬───────────────┬───────────────┬───────────────┬─────┘
        │               │               │               │
   ┌────▼────┐    ┌─────▼─────┐   ┌─────▼─────┐   ┌─────▼─────┐
   │  ui/    │    │  input/   │   │   net/    │   │  config/  │
   │ LVGL    │    │ buttons + │   │ MQTT      │   │ load/     │
   │ screens │    │ encoder,  │   │ pub/sub,  │   │ validate/ │
   │         │    │ mode FSM  │   │ Wi-Fi     │   │ apply     │
   └────┬────┘    └─────┬─────┘   └─────┬─────┘   └─────┬─────┘
        │               │               │               │
        └───────────────┴───────┬───────┴───────────────┘
                                 │
                          ┌──────▼──────┐
                          │  util/      │
                          │ event_bus,  │
                          │ logger      │
                          └─────────────┘
                    (storage/ and hal/ underlie all of the above)
```

Modules talk to each other through a small **event bus** (pub/sub over a
FreeRTOS queue), not direct calls, so e.g. `net/` doesn't need to know about
`ui/` — it publishes `MessageReceivedEvent` and `ui/` (or `app/`) subscribes.
This keeps the UI, input, and network free-running tasks loosely coupled,
which matters because LVGL, the MQTT client's own task, and Wi-Fi all want
their own timing. Note this internal event bus is distinct from MQTT itself:
MQTT is the transport between device and server; the event bus is purely
in-process, decoupling `net/` from `ui/`/`app/`.

A fifth module, `provisioning/`, isn't in the steady-state diagram above
because it's only alive before the device has credentials (or during a
deliberate re-provisioning): `AppController` checks a "provisioned?" flag
at boot and either starts `net/`+`config/` normally, or hands off to
`provisioning/` (with `ui/` showing a QR-code screen) until it succeeds,
then reboots into the normal path. See §11.

## 5. Config document (the single source of truth)

### 5.1 Shape

`data/default_config.json` ships with the `menu` tree fully populated (that
part is genuinely a sane default) but with `mqtt.brokerHost`/`username`/
`topics` either absent or placeholder values — those are per-installation
and get filled in by the provisioning flow (§11), not baked into firmware.
The example below shows a _populated_ `mqtt` block as it would look after
provisioning, i.e. the shape of `/config/active.json` at runtime, not of
the burned-in default.

```jsonc
{
  "configVersion": 1,
  "mqtt": {
    "brokerHost": "192.168.1.50",
    "brokerPort": 8883,
    "useTls": true,
    "clientId": "esp32-panel-01",
    "username": "esp32-panel-01",
    "topics": {
      "commands": "devices/esp32-panel-01/cmd",
      "commandResults": "devices/esp32-panel-01/cmd/result",
      "messages": "devices/esp32-panel-01/messages",
      "config": "devices/esp32-panel-01/config",
      "status": "devices/esp32-panel-01/status"
    }
  },
  "menu": [
    {
      "id": "lights-on",
      "type": "task",
      "label": "Lights On",
      "icon": "icon_light_on",
      "task": {
        "payload": { "taskId": "lights-on", "state": "on" },
        "qos": 1,
        "params": []
      }
    },
    {
      "id": "player-volume",
      "type": "task",
      "label": "Volume",
      "icon": "icon_volume",
      "task": {
        "payload": { "taskId": "player-volume" },
        "qos": 1,
        "expectsResult": true,
        "params": [
          {
            "key": "level",
            "type": "int",
            "min": 0,
            "max": 100,
            "step": 1,
            "default": 40,
            "encoderAdjustable": true
          }
        ]
      }
    },
    {
      "id": "messages",
      "type": "folder",
      "label": "Messages",
      "icon": "icon_mail",
      "binding": "message_inbox",
      "children": []
    },
    {
      "id": "scenes",
      "type": "folder",
      "label": "Scenes",
      "icon": "icon_folder",
      "children": [
        {
          "id": "scene-movie",
          "type": "task",
          "label": "Movie",
          "icon": "icon_movie",
          "task": {
            "payload": { "taskId": "scene-movie", "name": "movie" },
            "qos": 1
          }
        }
      ]
    },
    {
      "id": "settings",
      "type": "folder",
      "label": "Settings",
      "icon": "icon_settings",
      "children": [
        {
          "id": "reprovision",
          "type": "action",
          "label": "Reset Wi-Fi/MQTT",
          "icon": "icon_reset",
          "action": "reprovision"
        },
        {
          "id": "restore-config",
          "type": "action",
          "label": "Restore config",
          "icon": "icon_restore",
          "action": "restoreDefaultConfig"
        },
        {
          "id": "about",
          "type": "action",
          "label": "About",
          "icon": "icon_info",
          "action": "showAbout"
        }
      ]
    }
  ]
}
```

**Topic directions** (aligned with the nodrige Core, which is the server
end of every topic — revised from the original draft, which had `commands`
and `messages` the other way round):

| Topic            | Direction       | Carries                                                                 |
| ---------------- | --------------- | ----------------------------------------------------------------------- |
| `messages`       | device → server | Every device-originated event as a CoreEvent `{componentId, eventType, value, metadata}`: telemetry, and **task invocations** (`eventType: "task"`, §6.3) |
| `commands`       | server → device | Every server-originated command `{action, value, correlationId, ...}`: e.g. `echo`, and **task replies** (`action: "task_result"`, §6.3) |
| `commandResults` | device → server | Outcomes of what the server sent the device, e.g. config push results `{type: "config", status, errors}` (§5.3) |
| `config`         | server → device | Retained config documents (§5.3)                                        |
| `status`         | device → server | Presence: retained `{"state":"online", ip, fw, configVersion}` on every connect; last will `{"state":"offline"}` (retained). Read by the Core's device registry and the web console |

Each direction is one topic per device rather than one per task, which keeps
broker-side authorization simple (§8): a device may publish only to
`messages`, `commandResults` and `status`, and subscribe only to `commands`
and `config`.

QoS per topic (confirmed):

| Topic            | QoS | Why                                                                 |
| ----------------- | --- | -------------------------------------------------------------------- |
| `messages`         | 1   | Carries task invocations: a dropped "lights on" is bad UX (§5.2)     |
| `commands`         | 1   | Carries task replies — a result worth publishing is worth delivering |
| `config`           | 1   | A dropped config push shouldn't silently fail to land                |
| `commandResults`   | 1   | A config outcome the server never sees leaves it guessing            |
| `status`           | 1, retained | Presence must be there for whoever subscribes later (the web console); the broker's last will replaces it with `offline` |

The MQTT **password** (or TLS client cert/key, if using mutual TLS) is
provisioned to NVS separately, never stored in the JSON config alongside
`username`/`clientId` — same rationale as the old auth-token handling.

### 5.2 Node types

- **`task`** — leaf. Has a `payload` object (merged with any live param
  values and a generated `requestId` before publish), an optional MQTT
  `qos` (defaults to 1 — "at least once" — appropriate for commands where a
  dropped "lights on" is bad UX), and an optional `expectsResult` (defaults
  to `false`). The task's `params` array is the **sole source of truth for
  what inputs it accepts and how they're edited** — see §5.2.1. A param
  with `encoderAdjustable: true` gets an on-device edit step before the
  task is sent; `encoderAdjustable: false` (or omitted) means the param is
  always sent at its `default` and is only ever changed by pushing a new
  config (§5.3), never edited in the field. `expectsResult` is per-task
  because whether waiting for a correlated confirmation makes sense is a
  business decision, not a protocol one: `true` means the device
  correlates a reply on `cmd/result` by `requestId` and can act on its
  contents (§6.3); `false` (the default) means fire-and-forget — the
  device shows a local "sent" acknowledgment immediately and never waits
  or times out.
- **Offline.** Once paired, the panel always boots to the menu: one
  foreground Wi-Fi attempt (8 s) and up to 4 s for the broker, then Wi-Fi
  and MQTT keep reconnecting in the background. The home header shows
  Online / No Core / No MQTT / No Wi-Fi. While the broker is unreachable, `task` and
  `switch` tiles are dimmed and a tap just shows the red cross (nothing is
  queued, §6.3); local actions, folders and the phone volume keep working.
  Everything lights up again on reconnect, with no reboot.
- **Brightness.** The screen's awake brightness, 5-100 %, set on the
  panel's page in the console. The Core sends `{"action":"brightness",
  "value":60}` on `cmd` when it's changed and when the panel comes online;
  the panel keeps it in NVS. Dimming still dims to the dim level.
- **Alias.** The name a panel has in the web console is shown on it too,
  to tell panels apart: the home header reads "uv" instead of "Online"
  (green Wi-Fi), or "uv - No MQTT". The Core sends it as
  `{"action":"alias","value":"uv"}` on `cmd` when the panel comes online
  (or is first heard from after a Core restart) and whenever it's renamed;
  `""` clears it. The panel keeps it in NVS, so it shows offline too, and
  lists it first on the boot info screen.
- **Broker discovery.** The broker address saved at provisioning is an IP,
  which changes when the router gives the Core's machine a new one. When the
  panel can't reach its saved broker for 20 s with Wi-Fi up, it searches in
  the background (again every 60 s while still offline):
  1. **Ask:** broadcasts `{ "nodrige": "where", "v": 1, "id": "<device id>" }`
     on UDP 47883 (twice, 1.5 s each). The Core answers
     `{ "nodrige": "here", "v": 1, "mqtt": { "port": 1883, "tls": false } }`
     from its own address, which becomes the candidate.
  2. **Scan:** if nobody answers, a non-blocking TCP connect to the broker's
     port on every address of the subnet (a /24 at most), 6 at a time with a
     700 ms timeout, about 30 s in all. Every address that accepts is a
     candidate. This needs nothing from the Core, so it also works when the
     Core can't send the answer (macOS Local Network privacy).
  3. **Try:** the panel starts a fresh MQTT client at each candidate until one
     accepts its login (10 s each), saves that address in NVS for the next
     boot, and goes back to the saved address if none does.

  No re-provisioning. Shell: `broker`, `broker find`,
  `broker try <host> [port] [scan]`. The search trusts whoever answers or
  listens on the port, and the panel sends its login to each candidate
  (see §8); MQTT over TLS with a pinned Core certificate is the fix for that.
  Code: `poc/src/net.cpp` (`discoveryPoll`).
- **Core presence.** The broker and the Core are separate processes (on the
  Pi, separate services), so the broker answering doesn't mean the Core is
  up. The Core publishes retained `core/status` `{"state":"online"}` when it
  connects, `{"state":"offline"}` on a clean stop, and sets the same as its
  last will. Panels subscribe to it (the broker lets devices read just that
  topic besides their own). Unknown until it arrives, or with an older Core:
  then the panel treats the Core as up.
- **Connection screen.** 20 s into an outage (the broker link lost, or the
  Core saying it's offline), the menu or the dashboard gives way to
  "Searching for nodrige" (or "Waiting for the Core"): a spinner and a
  line each for Wi-Fi (the panel's IP), the server (saved address not
  answering / asking the network / scanning n% / logging in at / not found,
  again in n s) and the Core (asking / answered from / no answer / online /
  not running). When everything is back it shows "Connected" for 1.5 s and
  returns. Any button or a tap closes it to use the panel offline; it then
  stays away for the rest of that outage. Dashboard pages whose data failed
  to load are read again 10 s after the link is back, not at the next
  refresh. Weather pages without data show a spinner ("Loading weather...")
  while the read is on its way (up to 20 s), while the Core is still
  starting (the panel asks once its `core/status` says online), and through
  the first 9 failed reads (~90 s: a Core that just started may need that
  for its location and forecast); only then the Core's reason, or "No
  weather data". A failed refresh keeps the last weather on screen. Code: `poc/src/menu.cpp` (`connectionScreen`), `netSearchStatus()`
  / `netOutageSince()` in `net.cpp`.
- **Weather (`"weather"` action).** A page set like Device details: Now
  (conditions, temperature, feels-like, humidity, wind, rain), UV (now and
  today's max, coloured on the WHO scale, with a tip), 3 days (icon, high/low,
  rain %) and Alerts (SMN alerts for the home's location; tap for the
  instructions). Data comes from the Core's `weather` extension: Open-Meteo
  for the forecast (every 15 min) and SMN Argentina's CAP feed for alerts
  (every 5 min, filtered by the alert polygon). Location: the Tuya home's, or
  `WEATHER_ADDRESS` in the Core's `.env` (geocoded once via Nominatim).
  Tasks: `weather` (snapshot) and `weather-alert` (one alert's text); the
  Core pushes `{ action: "weather_alert", alerts, new }` when alerts change:
  new ones pop up (waking the screen) and the home header shows a ⚠ badge
  with the count, coloured by the worst level. Text sent to the panel is
  ASCII (its fonts have no accented letters).
- **Shortcut button (`"shortcut"` field).** Marks a task or switch as one
  the physical shortcut button may run; other types are rejected, since a
  press can't choose a value (Volume, for example, is not a fit).
  - `"shortcut": true` on a switch: each press toggles it, like a tap.
  - `"shortcut": true` on a task: each press runs it.
  - `"shortcut": { "off": { "tuyaScene": "Turn Off" } }` on a task: presses
    alternate. While the task's scene is active (as the panel knows it: its
    last run, or the Core's `scene_state`, asked at boot and when a scenes
    page opens) the press runs the task with `off` merged into the payload;
    otherwise it runs the task normally.

  The press works from any menu page and also on a dimmed or off screen
  (it wakes it *and* runs); a pill at the bottom shows progress and the
  result.
- **Confirmation (`"confirm"` field).** On a task, switch or action, the
  panel asks before running it, however it's run (tap, knob or shortcut
  button): a Cancel / confirm screen, where Cancel, BOOT or 10 s idle cancels.
  - `"confirm": true` asks "*label*?" with an OK button.
  - `"confirm": { "text": "Skip and remove the song\nfrom its playlist?", "yes": "Drop" }`
    sets the question (up to 80 characters, `\n` breaks the line) and the
    button (up to 12).

  Folders and players can't have it. Spotify's Skip & drop uses it in the
  default config.
- **Task feedback on the tile.** Every `task` runs from its menu tile: any
  adjustable params open their editor first, then the grid returns and a
  small spinner at the tile's top-right shows the reply is pending; it turns
  into a green check or red cross for 3 s (no reply in 5 s = cross).
  Fire-and-forget tasks show the check once sent. Message text goes to the
  log, not the screen.
- **Active scene.** Tasks whose payload names a `tuyaScene` get a lit tile
  while that scene is active. Tuya has no notion of a current scene, so the
  Core learns one: 10 s after a scene runs (cancelled if another scene runs
  first) it stores the states of the scene's lights as its fingerprint. When
  a page with scene tiles opens, the panel asks (a `scene-state` task) and
  the Core answers `{ action: "scene_state", active: [<lowercase names>] }`
  on the commands topic: the scene that ran in the last 30 s, otherwise the
  scenes whose fingerprints match the lights now. A successful scene run
  lights its tile immediately; nothing re-checks until the page is opened
  again (no polling, no pushes).
- **`switch`** — leaf with two states, on and off, shown as a toggle on its
  menu item (icon lit when on; a `spotify-like` switch, the Spotify
  "Liked" card, is just its heart: intense red when liked, dark grey when not).
  Each tap flips it and publishes a task
  exactly like `task` does (§6.3), with `switch.payload` plus
  `state: "on" | "off"` plus that state's own optional object, so each state
  can carry different data:

  ```json
  { "id": "lights", "type": "switch", "label": "Lights", "icon": "icon_light_on",
    "switch": { "payload": { "taskId": "lights" }, "qos": 1, "expectsResult": true,
                "default": false,
                "on":  { "tuyaScene": "Turn On" },
                "off": { "tuyaScene": "Turn Off" } } }
  ```

  The state is kept in NVS across reboots, starting at `default`, and shown
  immediately on tap. With `expectsResult`, an error reply or no reply within
  5s flips it back and says why. To catch changes made elsewhere (the Smart
  Life app, a wall switch), the panel asks the Core for the real state
  (`switch-state` task with the `on` object's `tuyaScene`; the Core reports
  "on" if any light that scene acts on is on) at boot and on screen wake, at
  most once per the "Switch sync" setting (default 10 min; Never = boot only).
  A reading that lands within 15 s of a tap is ignored (Tuya reports a
  light's new state a few seconds late, so it would undo the tap); when the
  Core can't read any of the scene's lights it answers with an error, and
  the panel keeps what it shows rather than taking it as "off".
- **`player`** — a media player that takes a whole page, for the Core's
  `spotify-player` task: `{ "id": "spotify-player", "type": "player",
  "label": "Player", "player": { "taskId": "spotify-player", "qos": 1 } }`.
  Paging puts it on a page of its own (other items still go two to a page).
  It uses the whole screen, with no header and no back button (swipe
  right or down, BOOT or a long push go back): the like heart top-right
  (intense red when the song is in Liked Songs, dark grey otherwise; a tap likes
  or unlikes it, as does the knob's push; it stays in step with any
  `spotify-like` switch in the menu, such as the Spotify "Liked" card, both
  ways), the song from the left edge to the heart (scrolling when long),
  artist and device on one line (scrolling when long), a progress bar with elapsed and total time, and previous /
  play-pause / next buttons. The knob's turn is the volume (5 % a detent,
  sent coalesced as an exact level), its push likes or unlikes the song
  (play / pause is its button), and a long
  push goes on to the next page. When Spotify can't set the device's volume
  (a phone), the knob sends the phone's volume keys over the panel's
  Bluetooth HID link instead, one phone step a detent (the level shown is
  an estimate: phones don't report it). It sends the task with `payload.cmd`
  (`state`, `toggle`, `next`, `prev`, `volume` with `payload.volume`,
  `like` with `payload.state`) and reads the reply's player state
  (including `liked`); with list navigation it keeps a page of its own
  unless `"listView": "row"` makes it a row that opens it (see List
  navigation);
  while the page is open it asks for the state every 5 s and when the song
  should have ended, and moves the progress bar locally in between. A press
  changes the play button at once, then the reply confirms it. No `shortcut`
  or `confirm`.
- **`level`** — a page with one slider bound to a Core task, for values the
  knob should set: `{ "id": "brightness", "type": "level", "label":
  "Brightness", "level": { "taskId": "lights-brightness", "min": 1, "max":
  100, "step": 5, "unit": "%" } }` (`min` 0, `max` 100, `step` 5 and no
  unit by default). Opening it sends the task without a `level` to read the
  current value; the slider stays locked until that answer arrives, so
  nothing is set from a guess. Dragging sends the new `level` on release; each
  knob detent moves it by `step`, and it's sent once the knob rests for
  400 ms (one request per move, since the Core may be calling a slow cloud
  API). Replies carry `level` and a `message`, shown under the slider ("5
  lights at 40%", "No lights on"). It's a knob page (see Knob pages below).
  Its tile dims while the Core is unreachable. No `shortcut` or
  `confirm`. The default menu's **Brightness**, right after Lights, sets the
  brightness of the lights that are on.
- **Knob pages.** Volume, the timeout settings (Screen dimming, Screen off,
  Switch sync) and `level` items open a page the knob controls. Two options
  on their menu item set how it behaves:
  - `"stayOpen"` (default `true`): the page has no idle timeout and stays
    until closed with the back arrow, BOOT, a knob push, a swipe right or the
    shortcut button. `false` closes it after 15 s without input.
  - `"knobWakesScreen"` (default `true`): a knob turn on a dimmed or off
    screen wakes it, and that turn does nothing else. `false` lets knob turns
    act while the screen stays dark (and doesn't restart its idle timer);
    touch, BOOT, a push and the shortcut button still wake it.

  `{ "id": "volume", "type": "action", "action": "volume", "label": "Volume",
  "knobWakesScreen": false }`. The screen dims and turns off on its own
  schedule meanwhile either way. Any other item with these options is
  rejected. Code: `KnobPage` in `poc/src/menu.cpp`.
- **`folder`** — has `children`, another array of nodes, rendered as its own
  carousel level when entered. Supports arbitrary nesting depth.
- **`folder` with `binding`** — instead of static `children`, the folder's
  content is supplied by a runtime data source. `"message_inbox"` is the
  built-in binding for the received-messages list; this is the extension
  point if other dynamic lists are needed later (e.g. "recent tasks").
- **`action`** — leaf that triggers a local firmware behavior instead of
  publishing to MQTT, identified by a fixed `action` field. Used for
  on-device system functions exposed through the same menu system rather
  than a separate settings UI: `"reprovision"` (re-enter BLE provisioning,
  §11.4), `"restoreDefaultConfig"` (copy `default_config.json` back over
  `active.json`, §5.3 point 4), and `"showAbout"` (a static text screen —
  reuses `MessageScreen`'s rendering, not a new screen type — showing the
  Icons8 attribution required by the free license tier, §12.1), and
  `"volume"` (a slider with a Phone | Computer toggle: for the phone it sends
  volume up/down key presses to the user's phone, paired to the panel as a
  Bluetooth LE HID media remote — the C6 has no Bluetooth Classic, so HID over
  GATT rather than AVRCP, and the phone never reports its level, so that
  value is an estimate; for the computer it sends the Core's `player-volume`
  task, which sets and reports the real 0-100 output level of the machine
  the Core runs on. It's a knob page; see Knob pages below.
  `"phoneVolume"` is accepted as an older name), and
  `"screenDim"` (how long without input before the backlight dims — Never,
  10 s … 10 min, default 30 s; an on-device setting kept in NVS, not in the
  config; a touch on a dimmed screen wakes it and still acts, since the
  screen can be seen; a knob or button input that wakes it does nothing else),
  `"shortcut"` (picks the menu item the physical shortcut button runs, from
  the items the config marks with a `shortcut` field — see below; kept in
  NVS by node id, so it survives config pushes as long as that id stays in
  the menu), and
  `"screenOff"` (same idea one step further: after Never / 30 s … 30 min,
  default 5 min, the backlight goes to 0 and the panel sleeps; any touch,
  button or encoder input turns it back on and is otherwise ignored), and
  `"screenBrightness"` (the awake brightness, 5-100 % in steps of 5, a knob
  page applied as it moves; kept in NVS and reported to the Core as an
  event `{ "componentId": "device", "eventType": "brightness", "value" }`,
  so the console shows it and the Core's `brightness` command when the
  panel comes online doesn't undo it).
  `"navigation"` (Settings > Navigation: shows the layout in use, Tiles or
  List, and a tap switches to the other; kept in NVS, and until it's
  picked the config's `navigation` applies), and
  `"startView"` (Settings > Start view: picks what the panel opens at boot,
  from "Config: …" (the config's top-level `"startView"`, the default),
  "Menu", or any folder, player, level, or weather or dashboard action in
  the menu; kept in NVS by node id).
- **Start view.** Outside dashboard mode the panel opens its start view at
  boot, over the menu, so back lands on the menu. It is Settings > Start
  view's pick, else the config's top-level `"startView"` (a menu item's id,
  which the validator checks is a folder, player, level, or the `weather`
  or `dashboard` action), else the menu. Dashboard mode ignores it: the
  panel boots into the dashboard. Full-screen pages (player, level,
  weather, dashboard) run the shortcut button in place, with its pill on
  top and a failed switch's notice redrawing the page after, so the start
  view stays up; only an explicit back leaves it.
- **List navigation.** A menu level can show as a scrolling list, one row
  per item, instead of two tiles per page: always for a folder whose items
  are all local actions (Settings), and for every level with the config's
  top-level `"navigation": "list"` (default `"tiles"`) or the panel's
  Settings > Navigation. The list uses the whole screen: the header (the
  connection state and alert badge on home, "< Folder" elsewhere) is its
  first row and scrolls away with the rest. Rows show the icon, the label,
  and on the right a switch's toggle, a setting's current value
  (brightness, timeouts, the shortcut's item, navigation), a task's status
  badge, or a chevron. Same input as tiles: the knob moves the highlight
  (left past the first row backs out of a folder), its push or a tap opens;
  back, BOOT, a swipe right or down close. Any item's `"listView"` picks
  how it shows in a list: `"card"` keeps it a tile, two to a page as in
  tiles navigation (a player alone, its whole page), `"row"` makes it a
  row. Players default to card, everything else to row; runs of rows share
  a list page. Pages swipe like tiles, with dots in the header row.
  Handled by
  `app/system_actions.cpp/.h` (POC: `menu.cpp`, `phone_hid.cpp`).

- **Device details.** Tapping the home header (where it says Online) opens
  three swipeable pages: Connection (Wi-Fi, IP, signal, MQTT, Core), Device
  (chip, free RAM, uptime, battery, firmware) and Restart, whose button
  asks first and then restarts the panel. They close after 30 s idle.
- **Diagnostics over MQTT** (`poc/src/diag.cpp`), for the web console. All
  arrive as commands on `cmd`:
  - `telemetry`: the panel publishes `devices/<id>/telemetry` every 30 s while
    online, and every 2 s for `seconds` (default 120, at most 600) after this
    command. It holds uptime, CPU load, memory, Wi-Fi, battery and chip
    temperature.
  - `log_stream` `{ seconds, backlog }`: streams the serial log to
    `devices/<id>/log` for `seconds` (0 stops), starting with what's still in
    the ring buffer. The console's Logs page renews it every minute.
  - `reboot`: restarts the panel (the console's Restart button).
  - `shell` `{ line }`: runs `help`, `stats`, `tasks`, `wifi`,
    `keys <chars>` (the serial console's key commands, except the
    provisioning ones), `broker` (see Broker discovery) or `reboot`. Output
    comes back through the log stream.

#### 5.2.1 Parameter types

`ui/` never hardcodes per-task input handling — it renders and drives every
param purely from its `type`, which is what keeps `ParamEditScreen` a
single generic screen instead of one screen per task. The device has
exactly two physical controls: a **KY-040 rotary encoder** (rotate + its
own push-button) and **one dedicated button** (short press / long press).
Every type below is built from just those, following one consistent rule
carried over from §1/§2: **button short-press = cancel, button long-press =
Home** (jumps to the root menu, abandoning any in-progress edit) —
`string` entry is the sole, deliberate exception, noted below.

| `type`    | Schema fields                                   | Widget                                          | Encoder rotate                                      | Encoder push                                                          | Button                                    |
| --------- | ------------------------------------------------ | ------------------------------------------------ | ---------------------------------------------------- | ------------------------------------------------------------------------ | ------------------------------------------- |
| `int`     | `min`, `max`, `step`, `default`                   | Numeric stepper                                   | Value ± `step` (accelerates on fast rotation — larger steps the faster the encoder turns, so a 0–100 range doesn't take 100 detents) | Confirm + send                                                        | Short = cancel, Long = Home                 |
| `float`   | `min`, `max`, `step`, `decimals`, `default`       | Numeric stepper with fixed decimals               | Same, accelerated                                    | Confirm + send                                                        | Short = cancel, Long = Home                 |
| `options` | `choices: [{ value, label }]`, `default`, `wrap`  | Single-line picker showing the current choice     | Next/previous choice (wraps if `wrap:true`)          | Confirm + send                                                        | Short = cancel, Long = Home                 |
| `bool`    | `default`, `onLabel`/`offLabel` (optional)        | Switch                                             | Flip true/false                                      | Confirm + send                                                        | Short = cancel, Long = Home                 |
| `date`    | `min`, `max` (optional), `format` (e.g. `YYYY-MM-DD`) | Segmented fields (year / month / day), one highlighted at a time | ± 1 on the highlighted field, clamped/rolled over per field (month 1–12, day per days-in-month) | Short = move to next field (wraps year→month→day→year); Long = confirm whole date + send | Short = cancel, Long = Home                 |
| `time`    | `format` (`HH:mm` or `HH:mm:ss`), `step` (minute granularity), `default` | Segmented fields (hour / minute[/second])          | ± `step` on the highlighted field                    | Short = move to next field (wraps); Long = confirm + send             | Short = cancel, Long = Home                 |
| `string`  | `maxLength`, `charset` (`alnum` / `numeric` / `custom:<chars>`), `default` | Character-wheel text entry, always appending at the end (no arbitrary caret positioning — hardware doesn't support it) | Cycle the **next** character through `charset`       | Short = accept the current character and advance (extends the string); Long = commit the whole string + send | **Short = delete last character (backspace); Long = cancel whole edit** |

`string` is the one mode where the button's meaning is deliberately
overridden from the short=cancel/long=Home rule above, because free-text
entry genuinely needs a delete affordance and there's no other control
left to assign it to. The tradeoff: **Home isn't directly reachable while
in `PARAM_EDIT_TEXT`** — a long button-press there cancels the edit back to
`NAVIGATE` first, and Home is a second long-press from there. This was
judged an acceptable, rare-case cost for keeping the rest of the input
scheme uniform. `string` is also deliberately the most awkward of these —
a character-wheel with no keyboard is inherently slow — so **prefer
`options` over `string` wherever the set of valid values is enumerable**
(scene names, presets, input sources, …); `string` should be reserved for
genuinely free-form values (e.g. a custom label), not the default choice
for text-shaped data.

If a task has more than one `encoderAdjustable` param, `ParamEditScreen`
presents them one at a time in the order they appear in the `params` array;
confirming the last one sends the task with all collected values. A cancel
(button short-press, or long-press within `PARAM_EDIT_TEXT`) at *any* step
discards the entire sequence back to `NAVIGATE` — partial edits are never
partially sent (no task fires with only some of its params filled in).

Example param objects, one per type:

```jsonc
{ "key": "level", "type": "int", "min": 0, "max": 100, "step": 1, "default": 40, "encoderAdjustable": true }

{ "key": "targetTemp", "type": "float", "min": 16.0, "max": 28.0, "step": 0.5, "decimals": 1, "default": 21.0, "encoderAdjustable": true }

{ "key": "mode", "type": "options", "default": "eco", "wrap": true, "encoderAdjustable": true,
  "choices": [
    { "value": "off", "label": "Off" },
    { "value": "eco", "label": "Eco" },
    { "value": "boost", "label": "Boost" }
  ] }

{ "key": "enabled", "type": "bool", "default": true, "onLabel": "On", "offLabel": "Off", "encoderAdjustable": true }

{ "key": "startDate", "type": "date", "format": "YYYY-MM-DD", "default": "2026-08-11", "encoderAdjustable": true }

{ "key": "alarmTime", "type": "time", "format": "HH:mm", "step": 5, "default": "07:30", "encoderAdjustable": true }

{ "key": "label", "type": "string", "maxLength": 16, "charset": "alnum", "default": "", "encoderAdjustable": true }
```

### 5.2.2 Dashboard

An optional `dashboard` section lists pages the panel shows one after
another, each for its `seconds` (3-3600, default 15; one page just stays up):

```json
"dashboard": {
  "enabled": true,
  "refreshMinutes": 10,
  "hideHeader": true,
  "autoRotate": true,
  "pages": [
    { "show": "weather", "page": "overview", "seconds": 20 },
    { "show": "weather", "page": "uv", "seconds": 10 },
    { "show": "item", "item": "spotify-player", "seconds": 15 },
    { "show": "device", "page": "connection", "seconds": 10 }
  ]
}
```

- **Pages** (up to 12): weather `overview`, `now`, `today`, `uv`, `sun`,
  `days` or `alerts`; an `item` that is a `player` or a `level` in this
  config's menu (shown read-only); device details `connection` or `device`.
  The **Overview** is only shown here: now (icon, temperature, condition),
  today's max / min and rain on the left, the UV now (large, in its colour)
  and today's max on the right.
- **Data** is re-read when a page comes up if it's older than
  `refreshMinutes` (1-120, default 10), and on that schedule while a single
  page stays up. New weather alerts pop up at once (see `popup` below); any input closes
  the popup (OK, a tap or swipe anywhere, the knob, BOOT) and does nothing
  else, so BOOT doesn't also turn the page.
- **Alert pages.** While weather alerts are active, each gets a page after
  the config's pages: an icon for the event (storm, wind, rain, snow, fog,
  heat, cold; a warning sign otherwise) in a tile of the alert's colour, the
  event in large type, when it starts or ends, and its headline. They're in
  the rotation like the others (BOOT, the knob, swipes, and `autoRotate`,
  for the default `seconds`) and leave it when the alert ends. Pushing the
  knob (or tapping) opens the alert's details.
- **Alert strip.** While an alert is active, every page has a strip along
  the bottom in the worst alert's colour (on an alert's page, its own).
- **How alerts show** (the config's top-level `"weather"`):
  - `"alerts": false` turns them off: the Core doesn't send them to the
    panel (no pushes, no alerts in its weather answers), and the panel
    ignores any that arrive anyway. The Weather screen's Alerts page says
    they're off.
  - `"popup"`: a new alert takes the whole screen until any input. Default
    on in dashboard mode and off otherwise, where alerts show quietly: a
    warning badge with the count in the home header, a warning sign on the
    Weather screen's pages, and the details on its Alerts page.
- **Two ways in.** **Dashboard mode**, `"enabled": true`: the config is a
  dashboard. The panel boots into it, and after 30 s without input on the
  menu it's back on the dashboard. Without `enabled`, a `"dashboard"` action
  item opens the pages from the menu, which suits touch and knob panels.
- **Buttons.** In the dashboard, **BOOT** shows the next page and **holding
  BOOT** opens the menu (dashboard mode) or closes it (menu item); back and a
  swipe down close it too, and the knob or a swipe left / right steps pages
  (pushing the knob on the player plays / pauses). On the menu of a
  dashboard-mode panel, BOOT goes straight back to the dashboard.
- **`autoRotate`** (default true): each page for its `seconds`. `false`
  leaves page changes to BOOT, the knob and swipes.
- **`hideHeader`** (default false): no title bar (back button, title, page
  dots). Each page's content is centred on the full 172 px height instead;
  an alert strip stays at the bottom.
- The screen stays on while the dashboard runs (the dim / off timeouts
  resume when it closes).

The firmware and the Core both check the section; a config without one has
no dashboard (the action then says so).

### 5.3 Config lifecycle

1. **Build time**: `data/default_config.json` is part of the LittleFS image
   (`data/` → `pio run -t uploadfs`), so it ships burned-in with every
   firmware flash.
2. **Boot**: `config_manager` reads `/config/active.json` from LittleFS; if
   absent (first boot) or invalid, it copies `default_config.json` into that
   slot and loads it.
3. **Runtime update**: the server publishes a new config document to the
   device's subscribed `mqtt.topics.config` topic (retained, so a device
   that reconnects after being offline immediately receives the latest
   config on subscribe, not just future pushes). `config_manager`:
   - Validates JSON syntax and required fields (`configVersion`, `menu`
     array shape) before touching anything on disk.
   - Writes to `/config/staged.json` first, validates it loads cleanly into
     the menu model, then atomically renames it over `/config/active.json`.
   - **Reboots** to apply it (confirmed: always a full reboot, no live
     UI/menu reinitialization — simplest and safest, and a config push is
     not a latency-sensitive path).
4. **Recovery**: "Restore Default Config" is a menu entry (an `action` node,
   §5.2) that copies `default_config.json` back over `active.json` and
   reboots — reachable through Settings whenever the menu itself is still
   navigable. For the case where a bad config makes the menu unusable, the
   hardware factory-reset combo (§11.4) is the fallback, and also restores
   the default config as part of a full reset.
5. **Icons referenced by ID** (`"icon_light_on"`) resolve first against the
   baked-in LVGL image table (built from Icons8 source art at compile
   time — see §12), then against `/assets/icons/<id>.png` on LittleFS
   (PNG, decoded via LVGL's PNG decoder — §3) for ones delivered at
   runtime (e.g. alongside a message).

## 6. Runtime behavior

### 6.1 Screens (`ui/screens/`)

- **IconCarouselScreen** — renders exactly 2 icons at a time from the
  current menu level, with the selected one highlighted; encoder rotation
  shifts the visible window and selection (§6.2).
- **ListScreen** — used for `folder` nodes with many children beyond icon
  count, and for the message inbox; simple vertically scrollable list.
- **MessageScreen** — full-screen text view for a single message; long text
  scrolls, driven by the encoder.
- **ParamEditScreen** — a single generic screen shown for any
  `encoderAdjustable` param; it picks its layout and behavior from the
  param's `type` (§5.2.1) rather than being one screen per task. Steps
  through a task's params one at a time when there's more than one.

### 6.2 Input mode state machine (`input/input_manager`)

Rather than hardcode "what does turning the encoder do" per screen, input
dispatch is mediated by an explicit mode enum, set by `app/AppController`
whenever it changes screen. Every mode is built from exactly two physical
controls — the KY-040's rotate + push, and one button with short/long
press — confirmed in §1/§2:

```
NAVIGATE             — encoder rotate moves icon selection left/right, encoder push activates,
                        button short = Back (up a level), button long = Home (jump to root)
LIST_BROWSE           — encoder rotate moves selection up/down, encoder push opens/selects,
                        button short = Back (exit list), button long = Home
PARAM_EDIT_VALUE     — int / float / options / bool. Encoder rotate changes the value (± step,
                        accelerated for int/float, next/prev choice, or flip); encoder push
                        confirms + sends. Button short = cancel, button long = Home.
PARAM_EDIT_SEGMENTED — date / time. Encoder rotate changes the highlighted field's value;
                        encoder push short = move to next field (wraps), encoder push long =
                        confirm whole value + send. Button short = cancel, button long = Home.
PARAM_EDIT_TEXT      — string. Encoder rotate cycles the next character through the param's
                        charset; encoder push short = accept it and advance (extends the
                        string), encoder push long = commit the string + send. Button short =
                        delete the last character; button long = cancel the whole edit
                        (Home is not directly reachable from this mode — see §5.2.1).
TEXT_SCROLL          — encoder rotate scrolls message text, button short = Back (to the
                        Messages list), button long = Home
```

The three `PARAM_EDIT_*` modes are what §5.2.1's per-type table actually
drives: `ParamEditScreen` picks one based on the current param's `type`
when it's entered, and `AppController` sets `input_manager`'s mode to
match — `input_manager` itself has no per-task or per-param knowledge, just
these mode definitions. Note that in every mode except `PARAM_EDIT_TEXT`,
the button's meaning is the same fixed rule (short = cancel/Back, long =
Home) — only `PARAM_EDIT_TEXT` overrides it, and only because free-text
entry needs a delete affordance the hardware has no other control for.

A **factory-reset combo** — encoder push-button and the dedicated button
held down together for several seconds — is recognized globally,
independent of the current mode, and is handled separately from this table
(§11.4); it's a deliberate two-control gesture specifically so it can't be
triggered by an ordinary single long-press in any mode above.

`input_manager` owns the button/encoder ISRs (debounced, with quadrature
decoding for the KY-040) and just emits mode-appropriate semantic events
(`EncoderDelta(n)`, `EncoderPressShort`, `EncoderPressLong`,
`ButtonPressShort`, `ButtonPressLong`, `ResetComboDetected`) onto the event
bus; it doesn't know what screen is active. `AppController` is the only
thing that maps semantic events to actions, which keeps `input/` reusable
and testable in isolation.

#### 6.2.1 Timing constants

The short-vs-long and debounce thresholds this all depends on are starting
defaults, not measured values — real hardware feel (mechanical contact
bounce, how deliberate a "long press" needs to feel in the hand) can only
be tuned by testing. They're centralized in one header,
`input/input_timing.h`, specifically so retuning after that testing is a
one-file change instead of a hunt through `input_manager`/`button_driver`/
`encoder_driver`:

```cpp
// input/input_timing.h — starting defaults; expect to retune after
// hands-on testing on real hardware. Change here only.
namespace input_timing {

// Button (dedicated Back/Home) and encoder push-button short-vs-long
// press thresholds — kept as separate constants so they can diverge later
// even though they start equal (they're different physical switches).
constexpr uint32_t kButtonLongPressMs = 600;
constexpr uint32_t kEncoderLongPressMs = 600;

// Mechanical contact debounce, both controls are ordinary tactile switches.
constexpr uint32_t kButtonDebounceMs = 30;
constexpr uint32_t kEncoderDebounceMs = 30;

// Factory-reset combo (§11.4): encoder push-button + dedicated button held
// together. Deliberately well above kButtonLongPressMs/kEncoderLongPressMs
// so it can't trigger from an ordinary long-press in either control alone.
constexpr uint32_t kFactoryResetHoldMs = 5000;

} // namespace input_timing
```

### 6.3 Task execution flow

```
Encoder pushed on a task icon
  → if task has encoderAdjustable params: enter the matching PARAM_EDIT_*
    mode (§5.2.1/§6.2) for the first param, wait for confirm; repeat for
    each remaining param in order; a cancel at any step discards the whole
    sequence back to NAVIGATE with nothing sent
  → else: send immediately
AppController → net/task_publisher.send(task, paramValues)
  → builds { ...task.payload, ...paramValues, requestId } JSON
  → wraps it as a CoreEvent on mqtt.topics.messages:
      { componentId: <node id>, eventType: "task", value: <requestId>,
        metadata: { taskId, expectsResult, payload: <the JSON above> } }
    (value = requestId so every invocation is a state *change* for the
    server's State Engine — a repeated "lights on" would otherwise be
    dropped as a heartbeat)
  → net/mqtt_client.publish(messagesTopic, event, qos)
  → if MQTT not currently connected: drop it and show a UI error
    immediately (confirmed — no local command queue/replay: sending a
    stale "lights on" minutes later on reconnect would be worse than
    telling the user it didn't send)
  → if task.expectsResult is false (the default): show a lightweight
    "sent" acknowledgment right away and return to NAVIGATE — no waiting,
    no correlation, no timeout logic engaged
  → if task.expectsResult is true: wait for a correlated reply (below)
Backend executes the task and, only for expectsResult tasks, sends a reply
  command on mqtt.topics.commands:
      { action: "task_result", correlationId: <requestId>,
        result: { status: "ok" | "error", message, ...task-specific } }
  — its contents are task-specific and the UI can act on them (e.g. show a
  returned value/message), not just render a generic success/fail icon
net/mqtt_client's subscription callback matches correlationId → publishes
  TaskResultEvent (success/failure/custom payload), or a short client-side
  timeout (e.g. 5s with no result) publishes a TaskResultEvent(timeout)
ui shows a transient toast/status then returns to NAVIGATE
```

### 6.4 Inbound message flow

**As built (pull model):** the Core keeps the messages (its own notices,
e.g. the Pi reconnecting its Wi-Fi; nodrige `src/messages`) and sends
`{ componentId: "device", action: "messages", value: "<newest id>" }` when
the panel comes online and when a message arrives. The panel keeps the
newest id it has opened in NVS (`msgseen`) and shows the difference as a
blue count on the Messages tile. Opening the inbox asks the `messages` task
(newest 8: `{ last, items: [{ id, lv, ti, ago }] }`), marks them read, and
lists them (unread with a dot, warnings with a warning sign); picking one
asks the `message` task `{ id }` for its text. Nothing is stored on the
panel, so messages from while it was offline show once it's back. The
design below (pushed messages kept on the panel) was the original plan.

```
Server sends a command on the device's mqtt.topics.commands topic:
    { action: "message", text, icon?, id?, timestamp? }
  (revised: `messages` is the device → server direction, §5.1)
  → net/mqtt_client's subscription callback fires with the raw payload
  → parses { text, icon?, id?, timestamp? }
  → storage/fs_store persists to a small on-disk queue (bounded, e.g. last 50)
  → publishes MessageReceivedEvent
app/message_center updates the "message_inbox" binding
ui, if currently on the Messages folder/list, refreshes live; otherwise
  shows a small unread-count badge on the Messages icon
```

## 7. Proposed folder structure

```
/
├── docs/
│   └── ARCHITECTURE.md            ← this document
├── platformio.ini
├── data/                          ← LittleFS image contents
│   ├── config/
│   │   └── default_config.json
│   └── assets/
│       └── icons/                 ← runtime-pushed icon PNGs land here (§5.3 pt.5), not build-time ones
├── assets/
│   ├── icons_src/
│   │   └── icons8/                ← source PNGs downloaded from Icons8, checked in (§12.2)
│   │       ├── icon_light_on.png
│   │       └── icon_volume.png
│   └── icons_manifest.json        ← id → source URL/license/file mapping (§12.3)
├── scripts/
│   └── build_icons.py             ← pre-build hook: manifest↔config check + LVGL conversion (§12.5)
├── include/
├── lib/                           ← vendored/local libraries, if any
├── src/
│   ├── main.cpp                   ← setup()/loop(), task creation
│   ├── app/
│   │   ├── app_controller.cpp/.h  ← top-level state machine, screen routing
│   │   ├── menu_model.cpp/.h      ← in-memory menu tree built from config
│   │   ├── task_executor.cpp/.h   ← orchestrates param collection → send
│   │   ├── message_center.cpp/.h  ← inbox state, unread tracking
│   │   └── system_actions.cpp/.h  ← handles `action` nodes: reprovision,
│   │                                  restoreDefaultConfig, showAbout (§5.2)
│   ├── config/
│   │   ├── config_manager.cpp/.h  ← load/validate/stage/commit/rollback
│   │   └── config_schema.h        ← field names, defaults, limits
│   ├── ui/
│   │   ├── ui_manager.cpp/.h      ← LVGL init, display flush glue, screen stack
│   │   ├── theme.cpp/.h
│   │   ├── screens/
│   │   │   ├── icon_carousel_screen.cpp/.h
│   │   │   ├── list_screen.cpp/.h
│   │   │   ├── message_screen.cpp/.h
│   │   │   ├── param_edit_screen.cpp/.h
│   │   │   └── provisioning_screen.cpp/.h  ← QR code (lv_qrcode) + status text
│   │   ├── widgets/
│   │   │   ├── icon_widget.cpp/.h
│   │   │   ├── list_item_widget.cpp/.h
│   │   │   ├── value_stepper_widget.cpp/.h   ← int/float/options/bool (§5.2.1)
│   │   │   ├── segmented_field_widget.cpp/.h ← date/time
│   │   │   └── char_wheel_widget.cpp/.h      ← string entry
│   │   └── generated/              ← gitignored; icon C arrays + registry,
│   │                                  regenerated by scripts/build_icons.py (§12.5)
│   ├── input/
│   │   ├── input_manager.cpp/.h   ← mode FSM, event dispatch, factory-reset
│   │   │                            combo detection (§6.2, §11.4)
│   │   ├── input_timing.h         ← tunable ms thresholds, §6.2.1 — the
│   │   │                            one file to edit after hardware testing
│   │   ├── button_driver.cpp/.h   ← single button: debounce, short/long press
│   │   └── encoder_driver.cpp/.h  ← KY-040: quadrature decode + debounce,
│   │                                  push-button short/long press
│   ├── net/
│   │   ├── net_manager.cpp/.h     ← Wi-Fi connect/reconnect
│   │   ├── mqtt_client.cpp/.h     ← wraps esp_mqtt_client: connect (TLS +
│   │   │                            credentials from NVS), LWT/status,
│   │   │                            reconnect backoff, subscribe management,
│   │   │                            publish helpers, per-topic callback routing
│   │   └── task_publisher.cpp/.h  ← builds task payload from config + live
│   │                                param values, requestId correlation
│   ├── provisioning/
│   │   ├── ble_provisioning.cpp/.h   ← wraps wifi_provisioning/protocomm,
│   │   │                                registers the custom "mqtt_config"
│   │   │                                endpoint alongside the built-in
│   │   │                                Wi-Fi one
│   │   └── provisioning_manager.cpp/.h ← provisioned-flag check at boot,
│   │                                      session PoP generation, teardown
│   │                                      once credentials are confirmed
│   ├── storage/
│   │   ├── nvs_store.cpp/.h       ← secrets: MQTT username/password or
│   │   │                            TLS client cert+key, Wi-Fi creds
│   │   └── fs_store.cpp/.h        ← LittleFS helpers: config, icons, message queue
│   ├── hal/
│   │   ├── board_pins.h           ← all GPIO assignments in one place
│   │   └── display_hal.cpp/.h     ← LovyanGFX/panel init, backlight, rotation
│   └── util/
│       ├── event_bus.cpp/.h
│       └── logger.h
└── test/                          ← PlatformIO native/unity tests
    ├── test_config_manager/       ← JSON parsing/validation, no hardware needed
    ├── test_menu_model/
    └── test_input_fsm/
```

Rationale for the split: `app/` is the only layer allowed to know about
_both_ UI and network concepts — every other module is single-purpose and
mockable, which is what makes `test/` viable without hardware (config
parsing, menu tree building, and the input mode FSM are all pure logic and
can run under PlatformIO's `native` test environment).

## 8. Security notes

- The MQTT connection should run over TLS (`mqtts://`, port 8883) — decide
  now whether the device pins/trusts a specific broker CA cert (baked into
  `data/`, passed to `esp_mqtt_client`'s `cert_pem`) or skips verification.
  Given this is a local-network broker, cert pinning is the safer default
  and not much extra work, same reasoning as the original HTTPS plan.
- Authentication is now connection-level: MQTT username/password (or mutual
  TLS with a per-device client cert/key) presented at `CONNECT` time,
  replacing the REST login/token-refresh flow entirely. Credentials live in
  NVS, never in the JSON config.
- Because there's no longer an inbound HTTP endpoint to protect, the
  equivalent control is **broker-side topic ACLs**: this device's
  credentials should only be authorized to publish on its own
  `devices/<id>/cmd` topic and subscribe to its own `messages`/`config`/
  `cmd/result` topics. Without per-device ACLs, any client with broker
  access could publish fake messages/config to this device or spy on
  others' topics. Provisioning those ACLs is an operational/backend
  concern handled by a separate process, out of scope for this document —
  the firmware side only needs its BLE-delivered credentials (§11.2) to
  already be scoped correctly by whatever issues them.
- The LWT (Last Will and Testament) on `mqtt.topics.status` doubles as a
  security/observability signal: an unexpected disconnect publishes
  "offline" immediately, so the backend doesn't have to poll or guess.
- BLE provisioning (§11) uses `protocomm`'s **Security2** (SRP6a,
  username+password — confirmed) to encrypt the session, never Security0
  (unencrypted) or a fixed Security1 PoP, which would put Wi-Fi and MQTT
  credentials on the air in the clear or rely on a guessable secret. The
  session username+password pair is generated fresh per provisioning
  session and shown as a QR code on the device's own display, not printed
  on a label — this avoids a fixed secret derivable from the device's
  advertised MAC/name, and means no manufacturing-time secret provisioning
  step is needed.
- The BLE GATT stack and `protocomm` service are torn down as soon as
  provisioning succeeds (not left running), both to free RAM back to
  LVGL/MQTT (BLE+Wi-Fi coexistence is a tight budget on a single-core C6)
  and to shrink the attack surface once the device is in normal operation.

## 9. Milestones

1. **Skeleton** — PlatformIO project boots, display initialized, LVGL
   renders a static screen. Validates the hardware assumptions in §2.
2. **Menu engine** — load `default_config.json`, build `menu_model`, render
   IconCarouselScreen with KY-040 rotate/push navigation (§6.2).
3. **Provisioning** — BLE `protocomm` service comes up when unprovisioned,
   ProvisioningScreen renders a QR code, Wi-Fi credentials + MQTT broker
   config land in NVS/config from a minimal test companion app, device
   reboots into normal operation. (Can be stubbed with hardcoded Wi-Fi/MQTT
   values for Milestones 1–2 so UI/menu work isn't blocked on this.)
4. **Networking** — Wi-Fi connect, `mqtt_client` connects with TLS +
   credentials, `task_publisher` publishes a real command on encoder-push
   for a no-param task.
5. **Rotary encoder** — ParamEditScreen + `encoderAdjustable` params;
   encoder integrated into `input_manager`'s mode FSM.
6. **MQTT messaging** — subscription to the messages topic, MessageScreen
   with encoder-driven scrolling, Messages folder binding, command-result
   correlation (`requestId`) for task-execution toasts.
7. **Remote config update** — retained-message config push, staging/
   validation/rollback path.
8. **Polish** — unread badges, transient toasts for task results, icon
   delivery for pushed messages, recovery-mode config reset, re-enter-
   provisioning trigger for factory reset.

## 10. Open questions

Everything that was open as of the last few revisions has now been decided
— input hardware (§2), reboot behavior (§5.3), icon format/license/style
(§3, §12), BLE security scheme and provisioning source of truth (§8, §11),
result correlation (§5.2, §6.3), disconnected-command handling (§6.3), QoS
per topic (§5.1), and input timing defaults (§6.2.1, deliberately left as
tunable constants rather than fixed values). Broker-side topic ACL
provisioning (§8) is out of scope here — it's being handled as a separate
effort, not a firmware concern.

Nothing currently outstanding. Add items here as new ones come up during
implementation.

## 11. Initial setup / provisioning

The companion app that drives this flow is a **separate project, built in
parallel** — implementation is out of scope for this document, but the
wire contract it integration-tests against is not:
[BLE_PROVISIONING_PROTOCOL.md](BLE_PROVISIONING_PROTOCOL.md) is the
authoritative spec both sides build against, and [POC.md](POC.md)'s
provisioning step is the firmware-side reference implementation of it.
Everything below covers the firmware-side flow/state machine; §11.3 points
at the contract doc for the schema itself.

### 11.1 Why BLE, not SoftAP+HTTP or a "default" broker

The device ships with zero network identity: no Wi-Fi credentials, no MQTT
broker address. Two connectivity-bootstrap approaches were considered
(§ discussion prior to this doc):

- **SoftAP + a temporary local HTTP captive portal** — works from any
  browser, no companion app needed, but means the device runs an HTTP
  server, even if only transiently. Given the deliberate move away from
  HTTP everywhere else in this design (§3), and that a companion app was
  already planned for other reasons, this was passed over.
- **A "default" MQTT broker for setup** — not viable as the bootstrap
  transport itself: the device has no IP network at all until Wi-Fi is
  configured, so it cannot reach any broker, default or otherwise, until
  after the problem this step is meant to solve is already solved.
- **BLE provisioning (chosen)** — the device never opens a Wi-Fi AP or runs
  HTTP. A companion app talks to it over BLE GATT using ESP-IDF's
  `wifi_provisioning` component (built on `protocomm`), which handles the
  encrypted session, the Wi-Fi-credential endpoint, and connection-status
  reporting out of the box. We add one custom endpoint to the same session
  for MQTT broker config, so both are collected in a single provisioning
  flow.

### 11.2 Flow

1. **Entry**: at boot, `provisioning_manager` checks a `provisioned` flag in
   NVS. If unset (first boot, or after a factory reset — see §11.4), or if
   the "Reset Wi-Fi/MQTT" menu action or the hardware factory-reset combo
   is triggered (§11.4), `AppController` hands off to the provisioning path
   instead of the normal menu.
2. **Session start**: `provisioning_manager` generates a random Security2
   (SRP6a) username+password pair for this session only, and
   `ble_provisioning` starts `protocomm` over BLE, advertising a device
   name that includes a short unique suffix (e.g. derived from the MAC) so
   multiple in-range devices are distinguishable.
3. **Discovery**: `ui/screens/provisioning_screen` renders a QR code
   (`lv_qrcode`) encoding the device name + session credentials +
   transport, plus the same info as human-readable fallback text. No
   printed label or manufacturing-time secret is required — this is
   regenerated fresh every time provisioning mode is entered.
4. **Handshake**: the companion app scans the QR (or the user enters the
   fallback text), connects over BLE, and completes `protocomm`'s Security2
   handshake (encrypted session key established either way).
5. **Wi-Fi**: the app sends SSID/password over `wifi_provisioning`'s
   built-in endpoint; the device attempts to connect and reports
   success/failure back over the same BLE session (this status reporting
   is provided by the component, not something we build).
6. **MQTT**: the app sends **all** broker connection details — host, port,
   TLS flag, clientId, username, password (or client cert/key), and topics
   — over our custom `mqtt_config` endpoint (confirmed: nothing broker-
   related is preset in firmware; it's entirely delivered this way).
   `config_manager` writes the non-secret fields into `active.json`'s
   `mqtt` block and `storage/nvs_store` writes the password (or client
   cert/key) — same split as steady-state config (§5, §8).
7. **Verification (recommended)**: before declaring success, attempt a
   real MQTT connect with the newly-provisioned details and report that
   result back over BLE too — catches a typo'd broker address or bad
   credentials while the user still has the companion app open, instead of
   surfacing a cryptic failure on the device screen after BLE has already
   torn down.
8. **Teardown**: on confirmed success, `provisioning_manager` sets the
   `provisioned` flag, tears down `protocomm`/BLE completely (§8), and
   reboots into normal operation.

### 11.3 Protocol versioning

The custom `mqtt_config` BLE endpoint's payload shape is a contract between
two independently-built things — this firmware and the separately-built
companion app (§11 intro) — so it needs its own version field (e.g.
`provisioningProtocolVersion`) from day one, separate from `configVersion`
(§5), so the app can detect "firmware too old/new for this app" rather
than failing on a malformed payload. The full wire-level contract —
service/characteristic UUIDs, the QR payload shape, and the exact
`mqtt-config`/`mqtt-status` request/response schemas — is specified
separately in
[BLE_PROVISIONING_PROTOCOL.md](BLE_PROVISIONING_PROTOCOL.md), since both
firmware and app developers need to reference it independently; this
section just covers *why* it's versioned, not the schema itself.

### 11.4 Factory reset / re-provisioning

Two ways to re-enter this flow, both clearing the `provisioned` NVS flag
(and the stored Wi-Fi/MQTT credentials) and rebooting into it:

1. **"Reset Wi-Fi/MQTT" menu action** (§5.2, an `action` node under
   Settings) — the normal path, available whenever the menu itself is
   reachable. Only clears provisioning state; leaves `active.json` (menu
   config) untouched.
2. **Hardware factory-reset combo** — the KY-040's push-button and the
   dedicated button held down together for `kFactoryResetHoldMs` (default
   5000ms, §6.2.1 — well above the ordinary long-press threshold so it
   can't trigger by accident, subject to retuning once there's real
   hardware to test against). This is the fallback for when the menu
   itself is unreachable (e.g. a bad Wi-Fi/MQTT state with no way to
   navigate to Settings), so it does a
   **full reset**: provisioning state *and* `active.json` both revert
   (the latter via the same restore performed by "Restore Default Config,"
   §5.3 point 4), rather than requiring two separate recovery gestures.

Because provisioning re-entry now has its own dedicated two-control combo
(distinct from any single-button long-press, which always means Home —
§6.2), there's no collision to design around between this and ordinary
navigation.

## 12. Icon asset pipeline (Icons8 → firmware)

Icon IDs in the config (`"icon": "icon_light_on"`) are just strings; this
section defines where the actual artwork behind those IDs comes from and
how it becomes the baked-in LVGL image table referenced in §3 and §5.3
point 5.

### 12.1 Licensing note (confirmed: free tier)

Icons8's free tier requires attribution (a visible credit/link) wherever
the icons are used; their paid "Enhanced License"/subscription removes
that requirement and is what unlocks bulk/API access. **Decision: free
tier.** Consequences of that choice, concretely:

- The device needs a visible credit to stay compliant — this is now the
  `"showAbout"` `action` node under Settings (§5.2), a static text screen
  reading something like "Icons by Icons8" (with the attribution link, if
  the About screen supports rendering one, or in accompanying
  documentation/packaging otherwise) — not just a code comment.
  **Status: implemented** in the POC — `showAbout` renders the credit and
  link on-device. See `poc/src/main.cpp`.
- No official Icons8 API access. **The paid tier has been explicitly ruled
  out** (decision reaffirmed when §12.2's acquisition method changed), so
  the official-API route described at the end of §12.2 is not available to
  this project unless that reverses.

### 12.2 Source acquisition — automated download (revised)

> **This section was revised.** It previously specified a deliberate
> **manual** per-icon download, on the grounds that Icons8's ToS doesn't
> permit automated download outside their official paid API. The project
> now **automates** the download at build time, while remaining on the free
> tier. Recorded here in full, including the part that did not get
> resolved, so nobody later mistakes this for an oversight.

**What changed.** `poc/scripts/build_icons.py` reads the manifest and
fetches each icon's PNG from `img.icons8.com` during the build, caching it
under `data/icons_src/icons8/`. An icon is specified either by its Icons8
page URL (fetched by numeric ID — exactly that icon) or by a bare name
(fetched within the manifest's `style` — visually consistent across a set).
Both forms are tinted by `iconColor` (§12.8). A download happens only when
the PNG is absent — see the manual path below.

**The unresolved part — accepted risk, not a solved problem.**
`img.icons8.com` is the website's own CDN, not the official API. §12.1
rules out the paid tier, and the free tier has no API access, so this
automation has **no licence term that affirmatively permits it**. The
project has accepted that risk knowingly. Two things follow:

- This is the single change to revisit if Icons8 ever objects, changes
  their CDN, or the project's risk posture changes. Only
  `resolve_download_url()` in `build_icons.py` would need replacing.
- The free-tier **attribution obligation is entirely unaffected** by any
  of this and remains mandatory — see §12.1 and the `showAbout` screen.
  Automating acquisition does not dilute the attribution requirement; if
  anything it makes it more load-bearing, since it is now the project's
  only visible act of compliance.

**The manual path still exists, and needs no opt-in.** The rule is simply
that the file on disk wins: an icon whose PNG is already present is used
as-is and never re-downloaded or overwritten. Dropping a file into the
source tree is therefore the whole manual workflow — custom artwork,
separately-licensed assets, or this section's original per-icon manual
acquisition, all with no flag to set. Deleting a PNG is what re-fetches
it.

**Style selection** still works exactly as before:

1. Browse `icons8.com/icons/set/ios-filled` — **`ios-filled` is the
   project's default style** (flat, few-color, compresses well as indexed
   color — §12.4), configurable via `icons_manifest.json`'s `style` field
   (§12.3) if that ever changes. This is a **build-time** choice, not a
   runtime one: default icons are C arrays baked in at compile time
   (§12.4), so changing the style means re-running this pipeline and
   reflashing, not editing the runtime JSON config (§5) — the menu config
   only ever references icon *IDs*, never a style.
2. Add an entry to `icons_manifest.json` (§12.3) giving the icon's `id`,
   its `source` (page URL or bare name), and its `license` — this is what
   lets anyone later answer "is this icon actually licensed for what we're
   doing with it" without re-deriving it from memory.
3. Build. The PNG is downloaded to `data/icons_src/icons8/<icon_id>.png`
   at `sourceExportSize`, converted, and registered automatically.

An icon entry may set its own `"size"` (e.g. 28 for the Volume page's small
phone/computer icons); otherwise `sourceExportSize` applies.

`sourceExportSize` is both the download size **and** the final rendered
size — LVGLImage.py does not resize, so the source PNG's dimensions are
what get baked in. (This corrects an earlier assumption here that a large
canonical export would be downscaled at build time; it isn't.)

PNGs are fetched only when missing, so builds are offline-safe once the
artwork is present and the network is not touched on every rebuild.
Deleting a PNG is what re-fetches it.

The pipeline fails the build loudly rather than shipping wrong art: an
unknown icon name, a duplicate icon id, or a response that isn't a PNG (Icons8 answers unrecognised
requests with an HTML page, which is checked for explicitly).

If the paid tier is ever adopted after all, the *only* change that should
be made is pointing `resolve_download_url()` at Icons8's **official API**
with a valid key — the manifest and everything downstream stays identical.

### 12.3 Manifest (`icons_manifest.json`)

```jsonc
{
  "style": "ios-filled",
  "sourceExportSize": 128,
  // Tints BOTH source forms below. Defaults to FFFFFF because the UI is a
  // permanent dark theme (§12.8) and Icons8 icons default to solid black.
  "iconColor": "FFFFFF",
  // Icons8 free tier requires a visible credit (§12.1); the build fails
  // without this and renders it on the showAbout screen (§5.2).
  "attribution": "Icons by Icons8 - https://icons8.com",
  "icons": [
    {
      "id": "icon_light_on",
      // Bare name: fetched in "style" above, tinted with "iconColor".
      "source": "light-on",
      "license": "free-attribution",
      "file": "assets/icons_src/icons8/icon_light_on.png"
    },
    {
      "id": "icon_volume",
      // Page URL: fetched by numeric ID. Also tinted — add
      // "preserveColors": true to keep an icon's own colours (§12.8).
      "source": "https://icons8.com/icon/<id>/speaker",
      "color": "FFD54F",  // optional per-icon override of "iconColor"
      "license": "free-attribution",
      "file": "assets/icons_src/icons8/icon_volume.png"
    },
    {
      "id": "icon_custom",
      // Hand-placed art needs no flag: the file exists, so it is used as-is
      // and never downloaded. "source" is provenance only here.
      "source": "in-house artwork, not from Icons8",
      "license": "internal",
      "file": "assets/icons_src/icons8/icon_custom.png"
    }
  ]
}
```

`source` replaces the earlier `sourceUrl` and accepts both forms. `file` is
optional and defaults to `<icons_src>/<id>.png`. The POC uses `data/` rather
than `assets/` for this tree, because that's the directory PlatformIO builds
the LittleFS image from.

The manifest is checked into the repo alongside the source PNGs. It's the
single place that answers "what icons exist, where did each one come from,
and under what license" — the build script (§12.5) treats it as the
authoritative list, not a directory listing of `assets/icons_src/`.

### 12.4 Conversion to runtime format

Two runtime sizes are generated from each 128×128 source, both via Pillow
resize at build time rather than downloading twice:

| Use                          | Size  |
| ----------------------------- | ----- |
| `IconCarouselScreen` artwork  | 64×64 |
| `ListScreen`/message-row icons | 24×24 |

Each resized bitmap is then run through LVGL's official image converter
(`LVGLImage.py`, from the `lvgl/lvgl` repo's `scripts/` — used directly
rather than the Node `lv_img_conv` package, since PlatformIO's own build
scripting is already Python/SCons and this avoids adding a second language
toolchain just for icons) to produce an `lv_img_dsc_t` C array per icon.

Color format is picked per the chosen style, not fixed globally: flat,
few-color styles (recommended, §12.2) compress well as **indexed 4bpp or
8bpp + alpha**, which matters on a device with limited flash — a style
with gradients/photographic detail would force `true-color + alpha`
(roughly 4× the size per icon) and should be avoided for that reason as
much as for visual consistency.

### 12.5 Build integration

```
platformio.ini:
  extra_scripts = pre:scripts/build_icons.py
```

`scripts/build_icons.py` runs before every firmware build and:

1. Loads `icons_manifest.json` and confirms every source PNG it
   references exists.
2. Walks `data/config/default_config.json`'s `menu` tree (recursively,
   through `children`) collecting every `icon` value in use, and fails
   the build with a clear error listing any icon ID that has no manifest
   entry — this is what keeps the config and the icon set from silently
   drifting apart as tasks/folders are added.
3. Resizes each source PNG to the two sizes in §12.4 and runs the LVGL
   converter over each, writing output into `src/ui/generated/icons/`
   (gitignored — always regenerated, never hand-edited or committed).
4. Emits a generated lookup table, `icon_registry_gen.c/.h`, mapping each
   icon ID string to its `lv_img_dsc_t*` pair (carousel + list size) —
   this is the "baked-in LVGL image table" §5.3 point 5 already refers to
   for resolving `icon` IDs from config.

Because generated files are gitignored and rebuilt from the manifest +
source PNGs every time, there's exactly one source of truth for icon
artwork (`assets/icons_src/` + `icons_manifest.json`), not two.

### 12.6 Adding a new icon (day-to-day workflow)

1. Pick the icon on `icons8.com` in the project's chosen style (§12.2).
2. Download the 128×128 PNG, save as
   `assets/icons_src/icons8/<icon_id>.png`.
3. Add the entry to `icons_manifest.json`.
4. Reference `"icon": "<icon_id>"` in the JSON config (§5).
5. Build — `scripts/build_icons.py` regenerates the C tables and fails
   loudly if the manifest and config have drifted (step 2 of §12.5).

### 12.7 Relationship to server-pushed icons

This pipeline only covers icons baked in at build time — the set the
burned-in `default_config.json` can reference offline. It's unrelated to
the runtime path in §5.3 point 5 for icons delivered alongside a pushed
message or config update (`/assets/icons/<id>.bin` on LittleFS, raw
bytes, no build-time conversion involved): those never touch Icons8 or
this manifest, since they arrive from the server at runtime, not from a
build step.

### 12.8 Dark theme and icon colour

**The UI is dark-themed, always** — there is no light mode and no runtime
toggle. Implemented as `LV_THEME_DEFAULT_DARK` in `lv_conf.h`, which LVGL
applies inside `lv_display_create()`, so every screen built with
`lv_obj_create(NULL)` inherits it without per-screen styling.

Two consequences that are easy to get wrong, both of which are silent
visual failures rather than build errors:

- **Icons must be tinted at fetch time.** Icons8 serves icons as solid
  black by default — *including* catalogue entries named "…-logo", which
  are monochrome silhouettes, not the brand's colour mark. Against a dark
  background that is invisible. The manifest's `iconColor` (default
  `FFFFFF`) is therefore applied to **both** forms of `source`: as a path
  segment for the name form, and as a `color` query parameter for the
  page-URL form. Per-icon `color` overrides it; per-icon
  `preserveColors: true` disables tinting for genuinely multi-colour
  artwork.

  Do not assume an icon carries its own contrast because of what it is
  named — check the actual pixels. The POC shipped a black-on-black
  welcome icon for exactly this reason: "google-logo" was assumed to be
  the colour mark, and it is not.

- **Appearance settings only apply at download time.** `iconColor`,
  per-icon `color`, `preserveColors`, `style` and `sourceExportSize` shape
  the request URL, and the fetch only happens when a PNG is absent (§12.2).
  Editing one of them therefore does nothing to an icon that already has a
  file — delete the PNG to re-fetch it. The build names this on every line
  it prints, because a setting that appears not to work is otherwise very
  hard to distinguish from a setting that is broken.
- **QR codes stay dark-on-light and need their quiet zone.** The
  provisioning QR is the one surface that must *not* follow the theme:
  inverted codes are out of spec and a meaningful share of phone scanners
  reject them, which would break provisioning outright. Against a dark
  screen the surrounding light margin also stops being incidental, so
  `lv_qrcode_set_quiet_zone()` must be enabled — LVGL leaves it off by
  default, which lets the modules run to the canvas edge.
