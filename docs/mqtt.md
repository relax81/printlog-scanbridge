# MQTT protocol

What the device publishes on `health`, what a verdict looks like, and the one rule a backend must follow. The topic list is in the [README](../README.md#topics).

## Health is on the network, not the console

Every 20 s the device publishes the same line its heartbeat logs:

```json
{"id":"scanbridge-a1b2c3","uptime_ms":860843,
 "ble":"ble=up itvl=15.00ms rssi=-58 scans=33 bat=61% links=4 wait=210ms setup=700ms",
 "wifi":"wifi=up rssi=-43 ch=153 drops=0 roams=0",
 "mqtt":"mqtt=up sent=33 queued=0 verdicts=25 avg=161ms",
 "ota":"ota=idle",
 "battery_pct":61,
 "scanner_rssi":-58,
 "bridge_mv":3964,"bridge_bat":"ok",
 "verdicts":25,"verdict_avg_ms":161}
```

Two batteries, deliberately distinguished. `battery_pct` is the **scanner's**, as
the scanner reports it (null until it has been asked). `bridge_mv` is **this
board's** cell, read through the XIAO's divider and calibrated -- the one that
matters on a floor, since a bridge going flat is a bridge that vanishes from the
broker with every scan after it unanswered. `bridge_bat` says why the number is
what it is: `ok`, `raw:no-efuse-cal` if the silicon lacks calibration data and
the reading is nominal, or the init step that failed.

The `ble` line also carries link telemetry, because the console on this board
cannot be relied on and "why did the scanner take eight seconds to attach" has
to be answerable from the broker: `wait` is how long the bridge scanned before
it saw the scanner advertise (including any time the scanner spent asleep, so
it only measures the bridge on a wake), `setup` is connect to subscribed, and
while detached the line shows `fails`, how long the last link lasted and the
HCI reason it ended.

QoS 0 and **not** retained, unlike `status`. Presence is a fact worth keeping
for a late subscriber; health is true for twenty seconds, and a retained copy
would go on asserting a round trip measured hours ago.

This exists because the heartbeat used to be a log line only, which is a
console-shaped assumption in a device meant to run with nothing plugged into
it. The verdict round trip is measured here.

## The verdict is an LED command

The reply is a rendering instruction, not a judgement:

```json
{"seq":100,"color":"#00c800","brightness":40,"blink":1,"sustain":800}
```

| field | meaning | absent |
|---|---|---|
| `color` | `#RRGGBB` | amber |
| `brightness` | 0–100 percent | 40 |
| `blink` | on/off pulses before settling | 0 |
| `sustain` | ms to hold after blinking; **0 = until the next scan** | 0 |

**The firmware has no opinion about what any of it means.** Green for good and
latched red for bad are conventions the backend picks, so changing them is a
restart of a host tool rather than a reflash. That is the whole reason the
protocol looks like this; see [decisions.md](decisions.md).

Every field is clamped, and a verdict that would render as darkness is
refused: a dark device is how a dead one looks, and those must not be
confusable. An unreadable verdict shows amber and latches: it must resemble
neither approval nor a clean rejection.

MQTT 5, for request/response (the verdict is matched to its scan by the
protocol, not by parsing a payload), will-delay, and message expiry. The
reasoning is in [decisions.md](decisions.md).

## Beeps

An optional passive piezo (*Buzzer*, `idf.py menuconfig`; off unless a GPIO is
set) can be sounded by the backend. The device never beeps on its own -- the
scanner already confirms a good scan, so the bridge stays quiet then and is
for errors and warnings the backend wants noticed.

Two ways in, same value:

```json
{"seq":100,"color":"#c80000","blink":3,"beep":"error"}
{"cmd":"beep","beep":{"freq":1000,"on":300,"off":150,"count":3}}
```

The first rides on a verdict; the second goes to `scanbridge/<id>/config` for
problems that are not an answer to a scan. `beep` is a name (`error`, `warn`,
`info`) or an object with optional `freq` (200-8000 Hz), `on` (10-1000 ms),
`off` (0-1000 ms) and `count` (1-10). Everything is clamped; unreadable values
are ignored. Beeps are queued and played in order (depth 4, extras dropped),
never blocking a scan (depth 8).

The setup page also maps the bridge's own events (ready, scanner connected,
error, scan not delivered, WiFi lost, back online) to sounds and melodies. The
backend can play the same ones: `"beep":"happy"` or
`"beep":{"melody":"sad"}`. Names: `short`, `double`, `triple`, `falling`,
`happy`, `sad`, `chime`, `alarm`, `fanfare`, `custom` (the melody typed on the
page), or an RTTTL string (`name:d=8,o=6,b=180:c,e,g`, at most 100 characters,
at most 64 notes and 10 seconds). `"beep":"error"` plays whatever the page
assigns to *Error*.

## Copy-paste examples

`<base>` is the base topic on the setup page, `scanbridge/<id>` by default.
Everything below is checked against the firmware source; the commands
themselves have not been run against a device.

**Colour and brightness (the LED).** A verdict can be published at any time:
it does not need a scan before it and no sequence number (the sequence only
serves the round-trip timing in the log).

```sh
# green for 3 s, at 60 % of the colour
mosquitto_pub -t '<base>/verdict' -m '{"color":"#00ff00","brightness":60,"sustain":3000}'
# red, blinking twice, then stays red until the next scan
mosquitto_pub -t '<base>/verdict' -m '{"color":"#ff0000","blink":2}'
```

Notes: `brightness` (default 40) scales the colour and is then scaled again by
the brightness slider on the setup page. In LED mode *Off* verdicts stay dark.
Black is refused and shows amber instead, so there is no "LED off" verdict:
use `sustain` for a colour that goes away by itself (the LED then returns to
its normal state). A second WS2812B (setup page, *Pins*) mirrors the first:
same colour, blinking and brightness, no separate control.

**Sounds.** Either rides on a verdict or goes to the config topic, which needs
no scan either:

```sh
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":"happy"}'
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":{"melody":"sad"}}'
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":"error"}'      # the sound chosen for Error on the page
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":{"melody":"name:d=8,o=6,b=180:c,e,g,2c7"}}'
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":{"freq":1000,"on":300,"off":150,"count":3}}'
mosquitto_pub -t '<base>/verdict' -m '{"color":"#ff0000","beep":"alarm"}'
```

Melody names: `short`, `double`, `triple`, `falling`, `happy`, `sad`, `chime`,
`alarm`, `fanfare`, `custom`. The buzzer must be switched on on the page.
Volume is the one set there.

## Only one backend at a time

Every backend subscribes to `scanbridge/+/scan` and answers what it hears, so
two running at once both reply and the device shows whichever landed last.
This is not theoretical. It bit twice during development, once as a forgotten
process answering from a warm cache and producing a green where an amber was
expected, and it looks exactly like a firmware bug.

The firmware cannot help here: it renders the verdict it is given and has no
way to know two arrived. Preventing it is the backend's job, and the pattern
that works is for a backend to answer only devices it has claimed rather than
everything on the topic.
