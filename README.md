# scanbridge

A small ESP32 that connects a **Bluetooth barcode scanner** to **MQTT** over
WiFi, and brings an answer back: a colour on a LED and, if you want, a beep.
No phone, PC or app in the middle.

```
[scanner] --BLE--> [ESP32] --MQTT--> [your backend]
                      |                    |
              LED + buzzer  <---- verdict (optional)
```

It started as the scanner for [printlog](https://github.com/relax81/printlog)
(scan a filament spool, then a printer or shelf, and the spool is moved), and
printlog is what the defaults are set up for. But nothing in the bridge knows
about printlog: it publishes every scan as JSON to a topic you choose, and it
shows whatever colour a reply on another topic asks for. Home Assistant,
Node-RED, a script with `mosquitto_sub`, an inventory or a checkout desk all
work the same way.

<p>
<picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/uebersicht-dark.png"><img alt="Setup page, overview tab" src="docs/images/uebersicht-light.png" width="49%"></picture>
<picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/log-dark.png"><img alt="Setup page, log tab" src="docs/images/log-light.png" width="49%"></picture>
</p>

<p>
<picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/scanner-codes-dark.png"><img alt="Codes tab" src="docs/images/scanner-codes-light.png" width="49%"></picture>
<img alt="Settings tab on a phone" src="docs/images/settings-light.png" width="28%">
</p>

*The page the bridge serves on your network (example data).* The Codes tab lists the scanner's setting barcodes as tiles; a tap shows one code large, on its own.

## What you get

- **Flash from the browser, set up on the device.** A web flasher writes the
  firmware over USB; WiFi, MQTT broker, **MQTT topic**, pins, LED mode and
  buzzer are set on the board's own page, never in code. See
  [Web flasher and setup page](#web-flasher-and-setup-page).
- **Live status page**: scanner connected (with battery), WiFi signal, broker,
  the last scans in a log, English and German, light and dark.
- **Feedback at the scanner**: status LED (onboard or an external WS2812B) and a
  piezo buzzer, both optional and adjustable.
- **A page of scanner setting codes** to scan from the screen (NETUM C750), so
  switching the scanner to Bluetooth/BLE or back needs no manual.
- **Updates keep your settings.**
- **Any MQTT backend.** One JSON message per scan; the reply is optional.

## Use it without printlog

1. Flash it and open the setup page (see below).
2. Under MQTT, enter your broker and, if you like, your own **base topic**,
   for example `shop/desk1`. The pre-filled `scanbridge/<id>` is what printlog
   expects, so leave it alone for printlog.
3. Subscribe to `<base topic>/scan` and read the JSON, for example:
   `mosquitto_sub -t 'shop/desk1/scan'`.
4. To answer, publish to `<base topic>/verdict` (colour, blink, optional beep);
   see [Topics](#topics). Skip this if you only want to collect scans.

## Hardware

Our board is the **ESP32-S3-DevKitC-1 (ESP32-S3-WROOM-1 N16R8)**: 16 MB flash,
8 MB PSRAM and two USB-C ports. Boards from other makers with the same name and
module are the same thing, and any ESP32-S3 board works if you set its pins on
the setup page.

| Part | Pin | Notes |
|---|---|---|
| Status LED | GPIO48 | The onboard WS2812, colour order GRB. On our board the solder bridge marked **RGB** next to it is closed and the LED works on GPIO48; if yours stays dark, close that bridge. Some boards (DevKitC-1 v1.1) use GPIO38 instead; the page has 48 and 38 buttons. |
| Buzzer | GPIO4 | Passive piezo through an NPN transistor (for example BC337) with a base resistor of about 1.2 kOhm and a diode across the buzzer; optional. |
| Setup button | GPIO0 (BOOT) | Hold 3 s: open the setup hotspot. Hold 10 s: clear the page password. |
| USB, lower port (**COM**) | | Power, flashing and the serial log. The one to use in a closed case. |
| USB, upper port (**USB**) | | The chip's native USB; only needed if the COM port is not usable. |
| Battery measurement | none | Off on this board: GPIO26 is a flash line on the S3, never use it. |

Power the board from a plain USB charger or a PC port rather than a hub: a hub
can brown the board out in a reboot loop (we saw exactly that on a hub; on a plain supply it ran fine). These are only defaults; the setup
page stores the real pins on the device (see
[Web flasher and setup page](#web-flasher-and-setup-page)).

**Alternative, not tested on our device:** the project began on a
**XIAO ESP32-C5** (single core, 8 MB flash, 5 GHz WiFi) and the C5 build is
still produced. It has no addressable LED, so the status pixel is an external
WS2812 on the **D10** pad, and its USB-Serial/JTAG port needs the workflow in
[docs/serial.md](docs/serial.md). The measurements in
[docs/measurements.md](docs/measurements.md) were taken on that board.

**Also works with the NETUM C750**, which is a different OEM family entirely --
a Feasycom FSC-BT825 module with its own command set -- selected as a profile
in `menuconfig`. Same data path, every identifier different; the details are in
[docs/scanner.md](docs/scanner.md).

**Probably works with rebrands of the same scanner.** The SA1100 is one badge on
a widely-relabelled OEM design, and the `%%SpecCode` configuration dialect is
shared: `juitnow/juit-alacrity-setup` documents 274 of the same codes for an
"Alacrity" unit, and `%%SpecCode15` is Battery Level in both. NETUM scanners
stream the same CR-terminated ASCII over a notify characteristic. If you have
one of those, [docs/scanner.md](docs/scanner.md) is likely to apply: the GATT
handles are the part worth checking first.

## Install

### Requirements

ESP-IDF v6.0.2 or newer.

Not a preference. On a development snapshot everything works right up to the
point where data should arrive, and then silently never does: NimBLE never
delivers a notification while connect, pair, discover, MTU and CCCD read-back
all look perfect from both ends. **Check `idf.py --version` before debugging
anything else.**

### Build and flash

```sh
. ~/Projects/Esp/esp-idf-v6.0.2/export.sh
idf.py build
```

On the ESP32-S3 `idf.py flash` works over the COM port. On the XIAO C5 it cannot
be used: its USB-Serial/JTAG port drops back into download mode or wedges the
console on the resets it issues. Flash that board once with `esptool` and a
hand reset, as in [docs/serial.md](docs/serial.md). After the first flash,
[updates go over the air](#updates), or use the
[web flasher](#web-flasher-and-setup-page) again, which keeps your settings.

## Usage

### Getting the scanner into BLE mode

Four barcodes, plain ASCII in Code 128, so they can be rendered on screen:
`zint --barcode=20 -d '%%EnterSet'`.

| Payload | Meaning |
|---|---|
| `%%EnterSet` | enter setup mode |
| `%%SpecCodeAC` | Bluetooth BLE mode |
| `%%SpecCode99` | pair with receiver |
| `%%ExitSet` | exit setup mode |

`%%SpecCodeAA` returns it to HID mode. **Render that one before you need it.**

### Status LED

One WS2812 says whether the device can answer a scan: on the S3 board that is the
onboard LED (GPIO48), on the XIAO C5 an external pixel on D10. On a board that
also has a plain lamp wired to the WiFi-lamp pin, that lamp shows whether WiFi
is up (table below). The LED mode and brightness are set on the setup page;
by default it stays dark until something happens.

| Colour | Meaning |
|---|---|
| dim blue | ready: scanner attached **and** broker reachable |
| amber | cannot answer: scanner or broker missing |
| green flash | scan sent, an answer is expected |
| amber flash | scan held, no link, **no answer coming** |
| red flash | scan lost: rescan it |

| WiFi lamp (plain LED, optional) | Meaning |
|---|---|
| off | firmware not running |
| slow blink | WiFi down: joining, retrying, or no SSID configured |
| solid | WiFi up, station has an IP |

Anything else on the pixel is the backend's verdict. [docs/led.md](docs/led.md)
has the pin, colour order and reasoning.

## Web flasher and setup page

No toolchain needed for the common case.

1. Open **https://relax81.github.io/printlog-scanbridge/** in Chrome, Edge or
   Opera, plug the board in over USB and press *Install*. The page flashes the
   latest build from `master` (ESP32-S3 and ESP32-C5).
2. The board opens a WiFi network `scanbridge-xxxxxx-setup` (LED flashes
   purple). Join it; the setup page opens by itself, or browse to
   `http://192.168.4.1/`.
3. Enter WiFi, MQTT broker (address, user, password) and, if you like, the
   pins for the status LED, an external WS2812B, the piezo buzzer and a plain
   WiFi lamp. *Save and restart.*

Everything is stored in NVS on the device, so the same image works at every
site.

The setup page is also served on the home network, always, at the device's
address (the router lists it as `scanbridge-xxxxxx`), and shows the live state
of WiFi, MQTT and scanner. Set a password on the page itself if you want one
(HTTP Basic, any user name; plain HTTP, so it keeps out casual users and other
web pages, not an attacker on your network). Forgot it? Hold BOOT for 10
seconds: the password is cleared and the board restarts. Without a password,
changes from other web pages are refused (JSON only, same origin).

The page speaks English and German. It follows the browser language until you
press the DE | EN button (the choice is remembered in the browser). The
*Scanner settings* tile on the Overview sets the scanner's beep volume and
pitch, vibration and sleep time over Bluetooth. The "Codes" tab shows the
NETUM C750 setting barcodes (Bluetooth, BLE, clear pairings, keyboard layout,
beep, trigger, sleep, stored scans) to scan straight from the
screen, with a short "back to the bridge" sequence on top. Factory reset sits
in a collapsed section. The barcodes (Code 128) are drawn in the browser, so
the firmware stores only the text.
The same codes as printable PDFs with bookmarks:
[English](docs/scanner-codes/netum-c750-codes-en.pdf) and
[Deutsch](docs/scanner-codes/netum-c750-codes-de.pdf).

The status LED has three modes on the page (Settings, saved in the device):
*Only when needed* (default; dark at rest, lights up for a scan and its answer,
blinks amber every few seconds while WiFi or the broker is down), *Always on*
(the colours described above) and *Off*. A brightness slider (5-100 %) applies
to all of them. A scanner that fell asleep is normal and never counts as a
fault.

Only the hotspot is temporary: it opens when no WiFi is configured, when BOOT
is held for three seconds, or when the saved WiFi cannot be reached for two
minutes, and closes itself after fifteen minutes when WiFi is set. It is open
(the WiFi password is typed there), so it is not left running on a working
device.

The page is built by the `build` workflow and published with GitHub Pages;
enable it once under *Settings -> Pages -> Source: GitHub Actions*. Builds from
other branches are available as workflow artifacts (`firmware-esp32s3`, ...).

If the board restarts in a loop with "Brownout detector was triggered", the USB supply is too weak for the WiFi radio's start-up peak: use a charger or a direct port instead of a hub, and a short, good cable.

To update an already set-up device, use the web flasher **without** ticking *Erase*: the settings live in their own flash area and survive. Over MQTT (`ota` command) they survive too.

Building from source keeps working: `sdkconfig.defaults.local` still seeds the
defaults of a device that has never been configured, and
`sdkconfig.defaults.<chip>` holds the per-chip board defaults (the S3 one logs
on the UART/COM port and defaults the onboard LED to GPIO38).

## Configuration

The optional piezo buzzer is described in [docs/mqtt.md](docs/mqtt.md#beeps).

These are build-time defaults; the setup page above overrides them on the device. Credentials can live in `sdkconfig.defaults.local`, which is gitignored and picked
up automatically. Copy `sdkconfig.defaults.local.example` to start:

```
CONFIG_NETLINK_SSID="..."
CONFIG_NETLINK_PASS="..."
CONFIG_UPLINK_URI="mqtt://broker.lan:1883"
```

Everything else is `idf.py menuconfig` -> *Scanner BLE link* / *Network link* /
*Uplink*. Each option carries the measurement behind its default.

Nothing else belongs in a commit: an SSID and a broker hostname together are
enough to identify a site, and a BSSID is enough to geolocate one.

## Topics

The device names itself from its MAC (`scanbridge-a1b2c3`) and owns five
topics under a base topic. The base topic is `scanbridge/<id>` unless you
change it on the setup page (MQTT section; no spaces, `+`, `#` or `$`, up to
48 characters). The table shows the default:

| Topic | Direction | QoS | Retained |
|---|---|---|---|
| `scanbridge/<id>/scan` | uplink | 1 | no |
| `scanbridge/<id>/status` | uplink | 1 | **yes** (also the last will) |
| `scanbridge/<id>/verdict` | downlink | 1 | no |
| `scanbridge/<id>/config` | downlink | 1 | no |
| `scanbridge/<id>/health` | uplink | 0 | no |

```json
{"seq":100,"id":"scanbridge-a1b2c3","code":"123123","uptime_ms":11840}
```

The reply is a rendering instruction, not a judgement:

```json
{"seq":100,"color":"#00c800","brightness":40,"blink":1,"sustain":800}
```

Run only one backend at a time: every backend answers what it hears on
`scanbridge/+/scan`, and the device shows whichever reply landed last.
[docs/mqtt.md](docs/mqtt.md) covers the health topic, the verdict rules and
why.

## Updates

Serial flashing this board needs someone standing at it holding two buttons
(see [docs/serial.md](docs/serial.md)), which does not scale past one device on
one bench. So firmware goes over the air:

```sh
./tools/scanbridge-update build/scanbridge.bin
```

It serves the image over HTTP from this machine, publishes the URL and its
SHA256 to `scanbridge/<id>/config`, and watches until the device comes back.

The request is a plain JSON command, so nothing stops you sending it by hand:

```json
{"cmd":"ota","url":"http://desk.lan:8080/scanbridge.bin","sha256":"4c8f2b..."}
```

The SHA256 is checked against what landed in flash, and a new image only stays
once it has reached the broker; [docs/updates.md](docs/updates.md) shows a
run and explains the rollback. `scanbridge/<id>/config` is not authenticated: **do not put this
on a floor as it stands.**

## How it works

Five components that do not know about each other (the BLE link, WiFi, MQTT,
OTA and the board's battery) and a `main/` that only joins them. The BLE
callbacks run on the NimBLE host task, so a handler must not block or touch
flash. [docs/architecture.md](docs/architecture.md) has the layout and the
partition table.

## Development

`tools/scanbridge-watch` subscribes to every device at once and prints scans as they
land, with presence tracked alongside.

```sh
./tools/scanbridge-watch -H 192.0.2.10
```

```
connected to 192.0.2.10:1883, waiting for scans
00:07:21  online   scanbridge-a1b2c3 vaa33ab8
00:07:39  OFFLINE  scanbridge-a1b2c3 vaa33ab8
00:07:39  online   scanbridge-a1b2c3 vaa33ab8
00:07:40  #100   scanbridge-a1b2c3  test
```

`--json` emits one object per line for piping. It needs only `paho-mqtt`, which
the shebang fetches through `uv`: there is nothing to install.

`tools/scanbridge-verdict` is a stand-in backend, so the accept/reject path and
its timing can be exercised without one. It answers every scan using the
Response Topic and Correlation Data the device nominated.

```sh
./tools/scanbridge-verdict                      # accept everything
./tools/scanbridge-verdict --reject-prefix BAD  # reject codes starting BAD
./tools/scanbridge-verdict --delay-ms 250       # simulate a slow backend
```

The rejection rule is deliberately trivial. The point is the timing and the
round trip, not the business logic.

The findings are kept out of this file on purpose; it should stay readable.

| | |
|---|---|
| [docs/scanner.md](docs/scanner.md) | the SA1100's undocumented protocol and its quirks: useful with any rebrand of the same OEM firmware |
| [docs/measurements.md](docs/measurements.md) | every number taken on hardware, with the method: coexistence, latency, AP selection, stacks, power |
| [docs/decisions.md](docs/decisions.md) | why the firmware is shaped this way, including the decisions that were reversed and what reversed them |
| [docs/led.md](docs/led.md) | the status pixel and the WiFi lamp |
| [docs/mqtt.md](docs/mqtt.md) | the health topic, the verdict as an LED command, and one backend at a time |
| [docs/updates.md](docs/updates.md) | why a bad update undoes itself |
| [docs/serial.md](docs/serial.md) | flashing the C5, and the S3's native USB |
| [docs/architecture.md](docs/architecture.md) | the component layout and the partition table |

## License

MIT © 2026 Shaun Lastra. See [LICENSE](LICENSE).
