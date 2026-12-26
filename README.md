# scanbridge

A small ESP32 that connects a **Bluetooth barcode scanner** to **MQTT** over
WiFi and brings an answer back: a colour on a LED and, if you want, a beep. No
phone, PC or app in the middle.

```
[scanner] --BLE--> [ESP32] --MQTT--> [your backend]
                      |                    |
              LED + buzzer  <---- verdict (optional)
```

It started as the scanner for [printlog](https://github.com/relax81/printlog)
(scan a spool, then a printer or shelf, and the spool is moved), and printlog is
what the defaults are set up for. But the bridge knows nothing about printlog:
it publishes every scan as JSON to a topic you choose and shows whatever colour
a reply on another topic asks for. Home Assistant, Node-RED, a `mosquitto_sub`
one-liner, an inventory or a checkout desk work the same way.

[![Overview](docs/images/uebersicht-dark.png)](docs/images/uebersicht-dark.png)
[![Codes tab](docs/images/scanner-codes-dark.png)](docs/images/scanner-codes-dark.png)
[![Connection tab, Filametrics mode](docs/images/verbindung-filametrics-dark.png)](docs/images/verbindung-filametrics-dark.png)

<a href="docs/images/settings-dark.png"><img src="docs/images/settings-dark.png" alt="Settings, sounds per event" width="280"></a>

*The setup page the bridge serves on your network (example data; click to enlarge). The Connection tab switches between MQTT and Filametrics. Settings shown on a phone. More: [log](docs/images/log-dark.png).*

## What you get

- **Flash from the browser, set up on the device.** WiFi, broker, MQTT topic,
  pins, LED and buzzer are set on the board's own page, never in code.
- **Live status page**: scanner (battery, Bluetooth signal), WiFi, broker, a log of scans;
  English and German, light and dark.
- **Update from the page**: one button installs the newest version over WiFi, settings stay. Versions: [CHANGELOG.md](CHANGELOG.md).
- **Feedback at the scanner**: status LED and an optional piezo buzzer with melodies per event.
- **Scanner settings from the page**: beep volume and pitch, vibration, sleep
  time, plus the NETUM C750's setting barcodes to scan from the screen
  ([printable sheets](docs/scanner-codes/): [EN](docs/scanner-codes/netum-c750-codes-en.pdf),
  [DE](docs/scanner-codes/netum-c750-codes-de.pdf)).
- **Phone handover**: release the scanner for a phone by button, barcode or app, then take it back ([details](docs/handover.md)).
- **Optional Filametrics mode**: scan a roll, then its place, and the bridge moves it in Filametrics, no MQTT needed. Switch in the *Connection* tab; both modes keep their settings; an empty spool plus a roll puts the roll on the spool ([details](docs/filametrics.md)).
- **Updates keep your settings**, from the page, over USB or over MQTT.

## Quick start

1. Open **https://relax81.github.io/printlog-scanbridge/** in Chrome, Edge or
   Opera, plug the board in over USB and press *Install*.
2. Join the WiFi `scanbridge-xxxxxx-setup` the board opens; the setup page
   appears (or browse to `http://192.168.4.1/`).
3. Enter WiFi and broker, *Save and restart*. From then on the page is on your
   network at the board's address.

Details, password, hotspot rules and LED modes: [docs/setup-page.md](docs/setup-page.md).

## Use it without printlog

1. Flash it and open the setup page.
2. Under MQTT enter your broker and, if you like, your own **base topic**, for
   example `shop/desk1`. The pre-filled `scanbridge/<id>` is what printlog
   expects, so leave it for printlog.
3. Subscribe to `<base topic>/scan`: `mosquitto_sub -t 'shop/desk1/scan'`.
4. To answer, publish to `<base topic>/verdict` (colour, blink, optional beep).
   Skip this if you only collect scans.

## Hardware

Our board is the **ESP32-S3-DevKitC-1 (ESP32-S3-WROOM-1 N16R8)**, two USB-C
ports; use the lower **COM** one and no USB hub. Defaults: status LED = the
onboard WS2812 on **GPIO48** (close the solder bridge marked RGB if it stays
dark; GPIO38 on some revisions), piezo on **GPIO4**, BOOT button for setup.
All pins can be changed on the setup page. The scanner is a **NETUM C750**; the
original **ScanAvenger SA1100** works with another profile. A **XIAO ESP32-C5**
build is still produced but not tested on our device.
Pins, wiring and notes: [docs/hardware.md](docs/hardware.md).

## Topics

The base topic is `scanbridge/<id>` (`<id>` is `scanbridge-` plus the last
three MAC bytes) unless changed on the setup page.

| Topic | Direction | QoS | Retained |
|---|---|---|---|
| `<base>/scan` | uplink | 1 | no |
| `<base>/status` | uplink | 1 | **yes** (also the last will) |
| `<base>/verdict` | downlink | 1 | no |
| `<base>/config` | downlink | 1 | no |
| `<base>/health` | uplink | 0 | no |

```json
{"seq":100,"id":"scanbridge-a1b2c3","code":"123123","uptime_ms":11840}
```

The reply is a rendering instruction, not a judgement:

```json
{"seq":100,"color":"#00c800","brightness":40,"blink":1,"sustain":800}
```

Run only one backend at a time: the device shows whichever reply landed last.
Health topic and verdict rules: [docs/mqtt.md](docs/mqtt.md). **LED colour, blinking, brightness and sounds with copy-paste examples: [docs/mqtt-led-sound.md](docs/mqtt-led-sound.md).**

## Documentation

| | |
|---|---|
| [docs/handover.md](docs/handover.md) | use the scanner with a phone: release button, barcodes, app API |
| [docs/filametrics.md](docs/filametrics.md) | optional Filametrics mode: scan flow, sounds, queue, key handling |
| [docs/setup-page.md](docs/setup-page.md) | web flasher, setup page, password, hotspot, LED modes, build-time defaults |
| [docs/hardware.md](docs/hardware.md) | boards, pins, wiring, status LED colours, scanner BLE mode |
| [docs/development.md](docs/development.md) | building, OTA updates, the watch and verdict tools |
| [docs/mqtt.md](docs/mqtt.md) | health topic, the verdict as an LED command, beeps |
| [docs/mqtt-led-sound.md](docs/mqtt-led-sound.md) | drive the LED and the buzzer over MQTT: colours, blinking, sounds, melodies |
| [docs/scanner.md](docs/scanner.md) | the scanners' protocols, settings over BLE, quirks (useful with any rebrand) |
| [docs/led.md](docs/led.md) | the status pixel and the WiFi lamp |
| [docs/updates.md](docs/updates.md) | why a bad update undoes itself |
| [docs/serial.md](docs/serial.md) | flashing the C5, the S3's native USB |
| [docs/architecture.md](docs/architecture.md) | component layout, partition table |
| [docs/measurements.md](docs/measurements.md) | numbers taken on hardware, with method |
| [docs/decisions.md](docs/decisions.md) | why the firmware is shaped this way |

## License

MIT © 2026 Shaun Lastra. See [LICENSE](LICENSE).
