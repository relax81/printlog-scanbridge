# LED and sounds over MQTT

How a backend (Home Assistant, Node-RED, a script, printlog) drives the status LED and the buzzer. The protocol in general: [mqtt.md](mqtt.md).

**Contents**

- [Before you start](#before-you-start)
- [LED](#led)
  - [Fields](#fields)
  - [Examples](#led-examples)
  - [What to know](#led-notes)
  - [A strip instead of one LED](#a-strip-instead-of-one-led)
- [Sounds](#sounds)
  - [Examples](#sound-examples)
  - [Names](#sound-names)
  - [Your own melody (RTTTL)](#your-own-melody-rtttl)
- [What the bridge plays by itself](#what-the-bridge-plays-by-itself)

## Before you start

`<base>` is the base topic from the setup page, `scanbridge/<id>` by default. The examples use `mosquitto_pub`; add `-h`, `-u`, `-P` for your broker. They are derived from the firmware source, not run against a device.

| What | Topic | Payload |
|---|---|---|
| LED colour | `<base>/verdict` | JSON, below |
| Sound | `<base>/config` or inside a verdict | `{"cmd":"beep","beep":...}` |

A verdict does **not** need a scan before it and no sequence number: the bridge shows whatever arrives (the sequence only serves the round-trip timing in its log).

## LED

### Fields

| field | meaning | default |
|---|---|---|
| `color` | `"#RRGGBB"` (required, otherwise amber) | amber |
| `brightness` | 0-100 percent of the colour | 40 |
| `blink` | number of on/off pulses (max 10), then the colour stays | 0 |
| `sustain` | ms to hold the colour; **0 = until the next scan** | 0 |
| `pulse` | `true`: blink continuously. `sustain` is then how long (0 = until the next scan), `blink` is ignored | false |
| `period` | ms for one on/off cycle of a pulse, 200-5000 | 280 |
| `beep` | a sound, see [Sounds](#sounds) | none |

Each field is optional except for a usable `color`. Without `pulse` a verdict behaves as it always did.

### LED examples

```sh
# green for 3 seconds, then the LED returns to its normal state
mosquitto_pub -t '<base>/verdict' -m '{"color":"#00ff00","sustain":3000}'

# red, solid, until the next scan
mosquitto_pub -t '<base>/verdict' -m '{"color":"#ff0000"}'

# red, blinks twice, then stays red until the next scan
mosquitto_pub -t '<base>/verdict' -m '{"color":"#ff0000","blink":2}'

# amber blinking for 10 seconds, one cycle per second
mosquitto_pub -t '<base>/verdict' -m '{"color":"#ff8000","pulse":true,"period":1000,"sustain":10000}'

# violet blinking until the next scan (for "waiting for the second scan")
mosquitto_pub -t '<base>/verdict' -m '{"color":"#8000ff","pulse":true}'

# dim blue at 15 % brightness for one minute
mosquitto_pub -t '<base>/verdict' -m '{"color":"#0000ff","brightness":15,"sustain":60000}'
```

### LED notes

- `brightness` scales the colour and is scaled **again** by the brightness slider on the setup page (Settings, status LED).
- LED mode *Off* on the setup page keeps verdicts dark too.
- Black is refused and shows amber, so a verdict can never look like a dead device. There is no "LED off" verdict: use `sustain` for a colour that goes away by itself.
- A new scan clears a held or blinking colour; a new verdict replaces the one running.

### A strip instead of one LED

The second LED output (Settings, Pins) can be a WS2812B strip: enter the number of LEDs (1-60). Every LED of it shows exactly what the status LED shows: same colour, blinking and brightness, no separate control. Each LED can draw up to 60 mA at full white; a long strip needs its own 5 V supply, and a PC's USB port only carries a few at moderate brightness.

## Sounds

The buzzer must be switched on on the setup page; the volume is the one set there. A sound goes in a verdict (`"beep"` next to the colour) or alone to `<base>/config`.

### Sound examples

```sh
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":"happy"}'
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":{"melody":"sad"}}'
# the sound chosen for "Error" on the setup page
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":"error"}'
# your own melody
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":{"melody":"ok:d=8,o=6,b=180:c,e,g,2c7"}}'
# plain beeps: pitch Hz, length ms, gap ms, count
mosquitto_pub -t '<base>/config' -m '{"cmd":"beep","beep":{"freq":1000,"on":300,"off":150,"count":3}}'
# colour and sound in one verdict
mosquitto_pub -t '<base>/verdict' -m '{"color":"#ff0000","beep":"alarm"}'
```

### Sound names

`short`, `double`, `triple`, `falling` (these use the pitch set on the page), `happy`, `sad`, `chime`, `alarm`, `fanfare`, and `custom` (the melody typed on the setup page). `error` plays whatever the page assigns to *Error*; `warn` and `info` are short beeps. Anything else is ignored.

### Your own melody (RTTTL)

RTTTL is the old ring-tone text format: `name:d=<default length>,o=<default octave>,b=<tempo>:<notes>`. A note is `[length]note[#][.][octave]`, for example `8c`, `4e6`, `2c#7.`; `p` is a pause. At most 100 characters, 64 notes and 10 seconds.

## What the bridge plays by itself

Set on the setup page, Settings, Sounds: bridge ready (once per power-up), scanner connected, error, scan not delivered, WiFi or broker lost (after about 15 s), back online. A good scan stays silent: the scanner confirms it itself.
