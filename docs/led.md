# Status LEDs

What the WS2812 and the board's own LED say, and why the vocabulary is split between the firmware and the backend.

## Status LED

A single WS2812, pin and colour order set by `idf.py menuconfig` -> *Status
LED*. On the production XIAO ESP32-C5 it is external, defaulting to GPIO10
(the **D10** pad) in the ordinary **GRB** order. The S3 bench devkit had one
onboard on GPIO48, and was the oddity: it wanted **RGB**.

**What the firmware decides**: link state, and the immediate cue that a scan
went out. None of it waits on the network:

| Colour | Meaning |
|---|---|
| dim blue | ready: scanner attached **and** broker reachable |
| amber | cannot answer: scanner or broker missing |
| green flash | scan sent, an answer is expected |
| amber flash | scan held, no link, **no answer coming** |
| red flash | scan lost: rescan it |

**What the backend decides**: everything else. The verdict arrives as a
colour, a brightness, a blink count and a sustain, and the firmware renders it
without an opinion about what it means. Green-for-good and latched-red-for-bad
are conventions `scanbridge-verdict` happens to send; a different backend can
choose differently without the device changing.

Idle is dim blue rather than off on purpose: dark has to mean broken, or a dead
board and a working idle one look identical.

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
