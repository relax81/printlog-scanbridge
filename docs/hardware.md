# Hardware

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
[Web flasher and setup page](setup-page.md)).

**Alternative, not tested on our device:** the project began on a
**XIAO ESP32-C5** (single core, 8 MB flash, 5 GHz WiFi) and the C5 build is
still produced. It has no addressable LED, so the status pixel is an external
WS2812 on the **D10** pad, and its USB-Serial/JTAG port needs the workflow in
[docs/serial.md](serial.md). The measurements in
[docs/measurements.md](measurements.md) were taken on that board.

**Also works with the NETUM C750**, which is a different OEM family entirely --
a Feasycom FSC-BT825 module with its own command set -- selected as a profile
in `menuconfig`. Same data path, every identifier different; the details are in
[docs/scanner.md](scanner.md).

**Probably works with rebrands of the same scanner.** The SA1100 is one badge on
a widely-relabelled OEM design, and the `%%SpecCode` configuration dialect is
shared: `juitnow/juit-alacrity-setup` documents 274 of the same codes for an
"Alacrity" unit, and `%%SpecCode15` is Battery Level in both. NETUM scanners
stream the same CR-terminated ASCII over a notify characteristic. If you have
one of those, [docs/scanner.md](scanner.md) is likely to apply: the GATT
handles are the part worth checking first.


## Putting the SA1100 into BLE mode

Four barcodes, plain ASCII in Code 128, so they can be rendered on screen:
`zint --barcode=20 -d '%%EnterSet'`.

| Payload | Meaning |
|---|---|
| `%%EnterSet` | enter setup mode |
| `%%SpecCodeAC` | Bluetooth BLE mode |
| `%%SpecCode99` | pair with receiver |
| `%%ExitSet` | exit setup mode |

`%%SpecCodeAA` returns it to HID mode. **Render that one before you need it.**

For the NETUM C750 use the Codes tab of the setup page or the printable sheets in [docs/scanner-codes](scanner-codes/).

## Status LED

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

Anything else on the pixel is the backend's verdict. [docs/led.md](led.md)
has the pin, colour order and reasoning.
