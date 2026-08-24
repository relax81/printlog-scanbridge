# scanbridge

Firmware for an ESP32 that bridges a **ScanAvenger SA1100** barcode scanner
from BLE to MQTT over WiFi, so a scan reaches a backend and its accept/reject
verdict reaches the operator without a phone in the middle.

It is not a data logger. Every scan owes an answer, and that premise shapes the
whole design — see [docs/decisions.md](docs/decisions.md).

Bench target is an **ESP32-S3**; the production target is a XIAO ESP32-C5 and
the code is target-agnostic.

**Probably works with rebrands of the same scanner.** The SA1100 is one badge on
a widely-relabelled OEM design, and the `%%SpecCode` configuration dialect is
shared: `juitnow/juit-alacrity-setup` documents 274 of the same codes for an
"Alacrity" unit, and `%%SpecCode15` is Battery Level in both. NETUM scanners
stream the same CR-terminated ASCII over a notify characteristic. If you have
one of those, [docs/scanner.md](docs/scanner.md) is likely to apply — the GATT
handles are the part worth checking first.

```
[SA1100] --BLE--> [ESP32] --MQTT--> [backend]
                     |                  |
                  LED feedback  <---- verdict
```

## Requires ESP-IDF v6.0.2 or newer

Not a preference. On a development snapshot everything works right up to the
point where data should arrive, and then silently never does — NimBLE never
delivers a notification while connect, pair, discover, MTU and CCCD read-back
all look perfect from both ends. **Check `idf.py --version` before debugging
anything else.**

```sh
. ~/Projects/Esp/esp-idf-v6.0.2/export.sh
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

## Configuration

Credentials live in `sdkconfig.defaults.local`, which is gitignored and picked
up automatically. Copy `sdkconfig.defaults.local.example` to start:

```
CONFIG_NETLINK_SSID="..."
CONFIG_NETLINK_PASS="..."
CONFIG_UPLINK_URI="mqtt://broker.lan:1883"
```

Everything else is `idf.py menuconfig` → *Scanner BLE link* / *Network link* /
*Uplink*. Each option carries the measurement behind its default.

Nothing else belongs in a commit: an SSID and a broker hostname together are
enough to identify a site, and a BSSID is enough to geolocate one.

## Getting the scanner into BLE mode

Four barcodes, plain ASCII in Code 128, so they can be rendered on screen —
`zint --barcode=20 -d '%%EnterSet'`:

| Payload | Meaning |
|---|---|
| `%%EnterSet` | enter setup mode |
| `%%SpecCodeAC` | Bluetooth BLE mode |
| `%%SpecCode99` | pair with receiver |
| `%%ExitSet` | exit setup mode |

`%%SpecCodeAA` returns it to HID mode. **Render that one before you need it.**

## Layout

Three components, none of which know about each other, and a `main/` that is
only wiring:

```
components/ble_scanner/   the SA1100 link: scan, connect, discover, subscribe,
                          reassemble notifications into whole barcodes
components/netlink/       WiFi station: pick an AP deliberately, stay on it, roam
components/uplink/        MQTT 5: publish scans, carry verdicts back, presence
main/                     the LED, the policy joining the three, one heartbeat
```

`ble_scanner` reports through callbacks rather than acting -- it does not drive
the LED, publish anything, or know MQTT exists. That is the whole point of the
split: the scanner link and what the application does about a scan change for
unrelated reasons. `main.c` went from 867 lines to under 200 doing nothing but
joining them.

Every component declares explicit `REQUIRES`. `main` does too, which is not the
default -- an ESP-IDF `main` implicitly depends on every component in the build,
and that hides what it actually uses.

**The callbacks run on the NimBLE host task.** That is a documented contract in
`ble_scanner.h`, not an accident: do not block in them and do not touch flash.
A scan handler that blocks stalls connection events, and on the single-core C5
it stalls the radio scheduler with them.

## Status LED

Onboard WS2812 on GPIO 48, **RGB**-ordered on this board (not the usual GRB).

**What the firmware decides** — link state, and the immediate cue that a scan
went out. None of it waits on the network:

| Colour | Meaning |
|---|---|
| dim blue | ready: scanner attached **and** broker reachable |
| amber | cannot answer — scanner or broker missing |
| green flash | scan sent, an answer is expected |
| amber flash | scan held, no link, **no answer coming** |
| red flash | scan lost — rescan it |

**What the backend decides** — everything else. The verdict arrives as a
colour, a brightness, a blink count and a sustain, and the firmware renders it
without an opinion about what it means. Green-for-good and latched-red-for-bad
are conventions `scanbridge-verdict` happens to send; a different backend can
choose differently without the device changing.

Idle is dim blue rather than off on purpose: dark has to mean broken, or a dead
board and a working idle one look identical.

## Topics

The device names itself from its MAC — `scanbridge-a1b2c3` — and owns three
topics:

| Topic | Direction | QoS | Retained |
|---|---|---|---|
| `scanbridge/<id>/scan` | uplink | 1 | no |
| `scanbridge/<id>/status` | uplink | 1 | **yes** (also the last will) |
| `scanbridge/<id>/verdict` | downlink | 1 | no |

```json
{"seq":100,"id":"scanbridge-a1b2c3","code":"123123","uptime_ms":11840}
```

### The verdict is an LED command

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
protocol looks like this — see [docs/decisions.md](docs/decisions.md).

Every field is clamped, and a verdict that would render as darkness is
refused: a dark device is how a dead one looks, and those must not be
confusable. An unreadable verdict shows amber and latches — it must resemble
neither approval nor a clean rejection.

MQTT 5, for request/response (the verdict is matched to its scan by the
protocol, not by parsing a payload), will-delay, and message expiry. The
reasoning is in [docs/decisions.md](docs/decisions.md).

### Only one backend at a time

Every backend subscribes to `scanbridge/+/scan` and answers what it hears, so
two running at once both reply and the device shows whichever landed last.
This is not theoretical — it bit twice during development, once as a forgotten
process answering from a warm cache and producing a green where an amber was
expected, and it looks exactly like a firmware bug.

The firmware cannot help here: it renders the verdict it is given and has no
way to know two arrived. Preventing it is the backend's job, and the pattern
that works is for a backend to answer only devices it has claimed rather than
everything on the topic.

## scanbridge-watch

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
the shebang fetches through `uv` — there is nothing to install.

## scanbridge-verdict

A stand-in backend, so the accept/reject path and its timing can be exercised
without one. It answers every scan using the Response Topic and Correlation
Data the device nominated.

```sh
./tools/scanbridge-verdict                      # accept everything
./tools/scanbridge-verdict --reject-prefix BAD  # reject codes starting BAD
./tools/scanbridge-verdict --delay-ms 250       # simulate a slow backend
```

The rejection rule is deliberately trivial. The point is the timing and the
round trip, not the business logic.

## Partitions

`partitions.csv` replaces the stock single-app table. The default gives the app
1 MB, and BLE plus WiFi already needs ~1 MB — it overflowed the moment WiFi
landed, at 96% full with nothing else added.

Two things bite here and neither announces itself:

- The default flash size is **2 MB**. On a 4 MB board that silently truncates
  the table, and `gen_esp32part.py` reports it as a bare `code=2` with no
  message. `CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y` is required.
- `nvs` keeps the stock offset and size on purpose. Moving it wipes the scanner
  bond on every repartition.

There are no OTA slots. Dual OTA plus a flash-backed queue does not fit on 4 MB
alongside both radios — that is the brief's flash-budget risk, arriving early,
and it is the concrete reason the production target needs the C5's 8 MB.

## Serial notes

The S3's native USB (`/dev/ttyACM0`) has three habits worth knowing:

- **Only one reader at a time.** A second gets nothing while the first consumes
  the bytes, which looks exactly like a dead device.
- Killing a `uv run` wrapper does **not** kill the child holding the port.
  Check with `fuser /dev/ttyACM0`.
- Output written while no host had the port open is discarded — open the port
  first, then pulse DTR/RTS, or you lose the boot log.

## Further reading

The findings are kept out of this file on purpose; it should stay readable.

| | |
|---|---|
| [docs/scanner.md](docs/scanner.md) | the SA1100's undocumented protocol and its quirks — useful with any rebrand of the same OEM firmware |
| [docs/measurements.md](docs/measurements.md) | every number taken on hardware, with the method: coexistence, latency, AP selection, stacks, power |
| [docs/decisions.md](docs/decisions.md) | why the firmware is shaped this way, including the decisions that were reversed and what reversed them |

## Licence

MIT — see [LICENSE](LICENSE).
