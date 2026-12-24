# Web flasher and setup page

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

The Overview shows the scanner (battery and Bluetooth signal strength, the last value while it sleeps), WiFi, broker, the device and its firmware version.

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
[English](scanner-codes/netum-c750-codes-en.pdf) and
[Deutsch](scanner-codes/netum-c750-codes-de.pdf).

The status LED has three modes on the page (Settings, saved in the device):
*Only when needed* (default; dark while the scanner sleeps, dim blue while it
is connected, a green flash for a scan and then the answer, a short red blink
every few seconds while WiFi or the broker is down), *Always on*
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


## Tabs

**Overview**, **Log**, **Codes** (printable scanner codes, also the typing-speed codes for the USB dongle on a PC), **Connection** (MQTT or Filametrics API, see [filametrics.md](filametrics.md)) and **Settings**. The MQTT broker fields live in the Connection tab; the WiFi, pins, LEDs, sounds and page password are under Settings.

## Build-time defaults

## Updates

The Overview tells you when a newer build is available and updates the bridge with one button, without USB. Details: [docs/updates.md](updates.md).

## Sounds

*Settings > Sounds* assigns a sound to each event: bridge ready (once per
power-up, never per scanner wake-up), scanner connected, error, scan not
delivered, WiFi or broker lost (after about 15 s) and back online. Choose from
four simple beeps, five melodies or one custom melody in RTTTL; every event
has a play button. A good scan stays silent, the scanner confirms it itself.
Volume 100 is the *maximum drive* (PWM duty): *Compare* plays six beeps at 8
to 50 % so you can pick the loudest by ear, because the loudest duty depends
on the buzzer. The status LED lights briefly when you move the brightness
slider, even in mode *off*. More: [docs/mqtt.md](mqtt.md#beeps).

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


