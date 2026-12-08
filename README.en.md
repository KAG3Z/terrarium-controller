# Terrarium Controller (ESP32-S3)

**English** · [Русский](README.md)

Climate controller for a reptile terrarium, built on an ESP32-S3. It holds two
temperature zones to a day/night schedule, drives daylight, UV and heating
through relays, and controls an air conditioner over infrared. Configured from
a browser, with a Telegram bot and Home Assistant integration via MQTT
Discovery.

> Built for one specific terrarium and one specific set of parts. It works, but
> it is not a commercial product — read the [Warning](#warning) before you trust
> it with live animals.

> Note: code comments and the on-device UI are in Russian.

## What it does

**Two climate zones.** Two DHT22 sensors: T1 is the basking zone, T2 is the
shade. Each zone gets its own `min`/`max` band, separately for day and night.

**Heating with hysteresis.** The heat relay turns on below `min` and off at
`min + heat_off_delta`, so it does not chatter around the threshold. `max` acts
as a hard safety stop. For the first 30 minutes after the daylight lamp comes
on, heating is held back — the lamp itself warms the zone, and without the
delay it overshoots.

**Light and UV run purely on schedule.** The daylight lamp ignores sensors
entirely: in AUTO it follows the clock, full stop. That is deliberate — a
photoperiod flickering with sensor noise is worse for the animal than an
imperfect temperature.

**Air conditioner over IR.** Turns on above `ac_on` and off below `ac_off`,
with separate day and night thresholds. The remote's protocol is identified by
the built-in learning mode (`/ir_learn`); the default is LG.

**Verification that the AC actually turned off.** An IR command is fire and
forget — the split never acknowledges. So after an OFF command the controller
watches the temperature: if it keeps falling, the command never landed (dead
emitter, blocked line of sight, wrong mode on the unit). The command is
repeated every 3 minutes, an alert goes to Telegram after 15 minutes, and
reminders follow every 30 minutes. Overnight overcooling is more dangerous to
the animal than heat, which is exactly why this part exists.

**Manual overrides.** Every relay and the AC can be set independently to
`AUTO` / `forced OFF` / `forced ON`. Overrides live in NVS and survive a
reboot; if the controller restarts with one active, it says so in Telegram, so
a forgotten "forced OFF" does not become permanent. It also records which
interface set the mode last (web, Telegram, Home Assistant, serial).

**Resilient networking.** Wi-Fi is brought up by a state machine with async
scanning, best-RSSI AP selection, BSSID and channel pinning, and a fallback to
a plain `begin()` after three failures. With no known network it raises its own
access point with captive-portal DNS. This was written for a link around
−79 dBm — poor conditions, not a lab bench.

**Time.** A DS3231 is the primary source; NTP re-syncs every 30 minutes.
Schedules keep working with no internet at all.

**Three ways to drive it.** Web UI, Telegram bot, Home Assistant — plus a
serial console for diagnostics.

## Hardware

| Part | Role |
|---|---|
| ESP32-S3 DevKitC-1 N16R8 | controller (16 MB flash, 8 MB PSRAM) |
| 2 × DHT22 | temperature and humidity, basking zone and shade |
| DS3231 | battery-backed real-time clock |
| LCD1602 + I2C backpack | local display, address `0x27` |
| 4-channel relay module | daylight, UV, heat, spare |
| IR LED + transistor | sends commands to the AC |
| IR receiver (VS1838B or similar) | learns from the original remote |

Pinout, wiring and assembly notes: [docs/HARDWARE.md](docs/HARDWARE.md).

## Quick start

### 1. Dependencies

Espressif **esp32 core 3.3.4 or newer** (Boards Manager), plus these Library
Manager libraries:

| Library | Author |
|---|---|
| LiquidCrystal_I2C | Frank de Brabander |
| RTClib | Adafruit |
| DHT sensor library | Adafruit |
| Adafruit Unified Sensor | Adafruit |
| IRremoteESP8266 | crankyoldgit |
| PubSubClient | Nick O'Leary |

### 2. Credentials

No passwords are stored in the repository. Before the first build:

```bash
cp wifiController_v5/secrets.example.h wifiController_v5/secrets.h
```

Then put your own values in `secrets.h`. **Change both passwords** — the OTA
page login and the access point password. `secrets.h` is git-ignored.

### 3. Build and flash

Arduino IDE: open `wifiController_v5/wifiController_v5.ino`, select board
**ESP32S3 Dev Module** with `Flash Size: 16MB`,
`Partition Scheme: Minimal SPIFFS (1.9MB APP with OTA)`, `PSRAM: OPI PSRAM`.

Or from a shell:

```bash
arduino-cli compile --fqbn esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,PartitionScheme=min_spiffs --export-binaries wifiController_v5
```

```bash
arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,PartitionScheme=min_spiffs wifiController_v5
```

The firmware fills roughly 76 % of the app partition — keep that in mind when
adding libraries.

### 4. First-time setup

1. With no known network, the controller raises an access point using the SSID
   from `secrets.h`. Join it and open `http://192.168.4.1`.
2. On the **Settings** page enter your Wi-Fi SSID and password and save; the
   controller switches to station mode. From then on reach it at the IP shown
   on the LCD.
3. Set the schedules, the temperature bands and, if you want them, the Telegram
   token and MQTT settings.

Later updates can go over the air: the `/update` page takes
`build/esp32.esp32.esp32s3/wifiController_v5.ino.bin` — that file, **not**
`merged.bin`.

## Web interface

| Path | Purpose |
|---|---|
| `/` | dashboard: temperatures, relay and AC state, network, time |
| `/settings` | schedules, thresholds, Wi-Fi, Telegram, MQTT |
| `/ac` | AC mode, setpoint, fan speed |
| `/ir_learn` | learn the protocol from the AC's own remote |
| `/timesync`, `/settime` | NTP sync and manual clock setting |
| `/wifiinfo`, `/i2cscan` | network and I2C bus diagnostics |
| `/update` | OTA update (basic auth) |
| `/reboot` | restart |

## Telegram bot

Create a bot with [@BotFather](https://t.me/BotFather), then enter the token
and your chat_id on the Settings page. The controller only accepts commands
from that chat_id. The bot also pushes alerts on its own: an AC that would not
turn off, a reboot with a manual override still active.

```
/state                                 system state
/light_on   /light_off   /light_auto   daylight
/uv_on      /uv_off      /uv_auto      UV lamp
/heat_on    /heat_off    /heat_auto    heating
/ac_on      /ac_off      /ac_auto      air conditioner
/ac_temp <t>                           AC setpoint
```

Bot replies and the web UI are in Russian.

## Home Assistant

Enable MQTT on the Settings page, point it at your broker (usually the Home
Assistant host itself) and give it a username and password. The controller
publishes MQTT Discovery and shows up as a single device with all of its
entities: temperature and humidity sensors, relay states, a `climate` entity
for the AC, `select` entities for the manual modes, `number` entities for the
temperature thresholds, `text` entities for the schedules, and a diagnostic
sensor naming whoever last changed the AC mode. Nothing goes into
`configuration.yaml`.

One gotcha: a `climate` entity always renders temperatures in the Home
Assistant system unit. If the setpoint shows up in Fahrenheit, that is not the
firmware — switch **Settings → System → General → Unit system** to Metric.
Unlike ordinary sensors, `climate` entities cannot be overridden per entity.

## Warning

The web interface is deliberately left without authentication (the OTA page
aside): it assumes a trusted home network. **Do not expose the controller to
the internet**, directly or through port forwarding. If you need remote access,
put it behind a VPN.

This is a hobby project, not certified animal-husbandry equipment. Relays fail,
sometimes welded closed; sensors drop off the bus; RTC batteries die. Keep
independent protection in place — a thermostat with a hardware limit on the
heater — and check on the enclosure with your own eyes. The authors accept no
liability; see [LICENSE](LICENSE).

## License

MIT — see [LICENSE](LICENSE).
