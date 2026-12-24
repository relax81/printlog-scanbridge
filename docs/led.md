# Status LEDs

What the status WS2812 (and an optional plain WiFi lamp) say, and why the vocabulary is split between the firmware and the backend.

## Status LED

A single WS2812, pin and colour order set on the setup page (defaults from
`idf.py menuconfig` -> *Status LED*). On our ESP32-S3-DevKitC-1 it is the
onboard pixel on GPIO48 (GPIO38 on some revisions), **GRB**; the solder bridge
marked RGB must be closed. On the XIAO ESP32-C5, which has none, it is an
external pixel, defaulting to GPIO10 (the **D10** pad).

**What the firmware decides**: link state, and the immediate cue that a scan
went out. None of it waits on the network. Default mode, *Only when needed*:

| Colour | Meaning |
|---|---|
| dark | the scanner sleeps (normal) |
| dim blue | the scanner is connected |
| short red blink every few seconds | WiFi or broker down: scans cannot be answered |
| green flash | scan sent, an answer is expected |
| amber flash | scan held, no link, **no answer coming** |
| red flash | scan lost: rescan it |
| amber blink every few seconds | firmware update running |

The red blink is a short single flash on top of the blue or dark; an error
*answer* from the backend is solid red until the next scan, so the two do not
look alike. Mode *Always on* keeps the older picture (dim blue = ready: scanner
and broker, amber = cannot answer) and mode *Off* never lights the LED.

**What the backend decides**: everything else. The verdict arrives as a
colour, a brightness, a blink count and a sustain, and the firmware renders it
without an opinion about what it means. Green-for-good and latched-red-for-bad
are conventions `scanbridge-verdict` happens to send; a different backend can
choose differently without the device changing.

In mode *Always on* idle is dim blue rather than off on purpose: dark has to
mean broken, or a dead board and a working idle one look identical. In the
default mode dark means the scanner is asleep, and trouble shows as a red
blink; the WiFi lamp below is the always-on proof of life.

## The WiFi lamp

The pixel above says whether the device can answer a scan. It cannot say
*why not*: one amber covers a missing scanner, a station that never
associated, and an unreachable broker.

So WiFi goes on a second lamp -- the board's own LED, no wiring -- where it
costs the operator no extra vocabulary:

| Onboard LED | Meaning |
|---|---|
| off | firmware not running |
| slow blink | WiFi down: joining, retrying, or no SSID configured |
| solid | WiFi up, station has an IP |

Off is not a WiFi state, for the same reason idle is not dark.

This matters most on a bare board. The XIAO ESP32-C5 has **no addressable LED**
-- a yellow user LED on GPIO27 and a charge indicator, nothing more -- so until
a WS2812 is wired to D10 the entire colour vocabulary above renders to nobody,
and this lamp is the only thing the device can say.
