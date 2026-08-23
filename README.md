# scanbridge

Firmware for an ESP32 that connects to a **ScanAvenger SA1100** barcode scanner
over BLE, prints scans to the serial console, and holds a WiFi station up
alongside it. Phase 1 of the scan-bridge project plus the network substrate
Phase 3 sits on: prove both radios before building anything on them.

Bench target is an **ESP32-S3** (dual core, 4 MB flash). Production target is the
XIAO ESP32-C5; the BLE central code is identical there.

The scanner's GATT layout is undocumented by the vendor and was recovered by
enumeration. Everything needed to reproduce that is in **Device facts** below;
the barcodes that switch the scanner into BLE mode are in section 7 of the
vendor's v5.0 manual, and the four you need are listed under **Getting the
scanner into BLE mode**.

## Status: working

Scans arrive and print:

```
I (12340) scanbridge: SCAN #1 (6 bytes): 123123
I (36060) scanbridge: SCAN #3 (12 bytes): GOOD JOB!!!!
```

WiFi joins the network in `sdkconfig.defaults.local` and reports alongside BLE
on one heartbeat line:

```
I (20329) scanbridge: alive: encrypted=1 bonded=1 itvl=20.00ms scans=3 wifi=up rssi=-51 ch=11 drops=0 roams=0
```

### Requires ESP-IDF v6.0.2 or newer

**This is the single most important thing in this file.** The firmware behaves
identically on an older IDF right up until the point where it should deliver
data, and then silently never does.

Built against `v6.0-dev-1362-g346870a304` (a master snapshot from 2025-07-23,
predating the v6.0.0 release), everything works except notification delivery:

- connect, LE Legacy bond, encrypt: fine (`encrypted=1 bonded=1`)
- full service and characteristic discovery: fine
- ATT MTU 185 negotiated: fine
- Service Changed CCCD and data CCCD written, verified by read-back: fine
- `BLE_GAP_EVENT_NOTIFY_RX`: **never fires, ever**

Rebuilt against **v6.0.2** with no source changes at all, scans arrive
immediately. It is a NimBLE bug in that development snapshot, which sits in the
middle of NimBLE's `CONNECT`/`LINK_ESTAB` event restructuring.

There is no diagnostic that distinguishes this from a peripheral-side problem
from either endpoint — the link looks perfect from the host and the scanner
behaves normally. Hours went into replicating a captured working BlueZ session
byte for byte at the ATT and SMP layers before the toolchain was suspected.

**Check `idf.py --version` before debugging anything else.** A separate IDF
lives at `~/Projects/Esp/esp-idf-v6.0.2`; source that one, not
`~/Projects/Esp/esp-idf`, which is the stale shared checkout pax-probe uses.

```sh
. ~/Projects/Esp/esp-idf-v6.0.2/export.sh
```

### What was actually load-bearing

Several changes were made while hunting the bug. Once a working IDF was in
place, each was reverted and retested, so this list is measured rather than
assumed:

**Required:**

- **`ble_store_config_init()`** — without it bonding cannot work at all.
- A **released ESP-IDF** (v6.0.2 here).

**Not required — reverted, still works:**

- Subscribing to **Service Changed** (`0x2A05`). BlueZ does it; the scanner
  does not care.
- A **random own-address**. Back on the public factory address, which is also
  the more stable identity for a bond meant to survive weeks.
- **Full attribute-table discovery.** Scoped back to `0xFEEA`, saving several
  round trips on every connect.

**Not required — and eventually removed from the default entirely:** bonding,
and then pairing itself. `SCANBRIDGE_ENCRYPT` defaults to **0**: the firmware
connects, discovers, and subscribes over a plaintext link, and the whole SMP
layer stays out of the critical path. The section on the "paired but amber"
saga below is the measured justification; the short version is that this
scanner's SMP goes catatonic after a power-on while its ATT layer keeps
answering, so every pairing strategy — bonded, escalating, stateless — stalled
in the same place, and skipping pairing removed the failure class outright.

Set `SCANBRIDGE_ENCRYPT` to 1 to pair fresh on each connect (nothing is ever
stored). Know what it buys before paying: LE Legacy Just Works is defeated by
anyone who captures a pairing exchange, and the scanner **sends scan data to
any connected central regardless of encryption state anyway** (verified — see
below), so the link cipher protects against passive sniffing only, and costs
power-cycle robustness with this scanner. Real protection for the payload
belongs at the application layer.

## Phase 0 answers

Closing out the blocking questions from `scan-bridge-brief.md`.

**1. GATT service and characteristic UUIDs — answered.** Service `0xFEEA`,
notify `0x2AA1` (value 42, CCCD 43), write `0x2AA2` (value 47). Not HOGP: no
`0x1812` anywhere, so no HID descriptor parsing. Two corrections to the brief's
expectations: it is a **16-bit** UUID, not a 128-bit custom one, so ESP32 client
code needs `ESP_UUID_LEN_16` / a 16-bit filter; and the service UUID **is**
advertised, so filtering on the advertisement works.

**2. Payload framing — answered.** Raw ASCII, exactly as scanned, with a `CR`
suffix. No length prefix, sequence number, checksum or symbology tag. The
negotiated ATT MTU is **185**, so a notification carries up to 182 bytes and
ordinary barcodes arrive whole — the 20-byte fragmentation the brief worried
about does not exist. Reassembly is still implemented for longer payloads and
for the case where the suffix is configured off.

**3. Encryption / bonding — answered, emphatically.** The scanner pairs **LE
Legacy, Just Works** and rejects Secure Connections outright; confirmed from
its own SMP Pairing Response in an HCI capture. It does not require bonding,
it does not require encryption, and it does not even gate notifications on
the CCCD: a buffered scan has been observed arriving on a link that was
unencrypted, unpaired, *and* not yet subscribed. The firmware still writes
the CCCD because that is what the spec says a client does, but the data path
plainly does not depend on it.

**4. Which side reconnects — answered.** The scanner advertises on its own after
an idle disconnect or a power cycle, so the ESP32 is the central and
scans-and-connects. Verified repeatedly, including unattended recovery.

**5. Flash size — answered from the datasheet.** The XIAO ESP32-C5 has **8 MB**
flash and 8 MB PSRAM, so the brief's "dual OTA plus queue is tight on 4 MB"
risk does not apply. CPU is 240 MHz, not 160.

**6. 5 GHz floor coverage — still open, and now load-bearing.** The C5 has a
single RF front end; Wi-Fi, BLE and 802.15.4 time-share it regardless of band.
With both connected the documented split is 50/50 over a coexistence period of
>100 ms anchored to the AP beacon. 5 GHz removes in-band interference but not
time-domain arbitration, so it is a demand-side win, not a scheduling one. If
the floor is 2.4-only, the C5's advantage over an S3 for this use case is close
to zero.

**7. HID escape hatch — closed.** `%%SpecCodeAA` puts the scanner back into HID
mode from anywhere, so there is a way out if BLE mode leaves it speaking
something the bench does not. Locate it *before* scanning `%%SpecCodeAC`.

### Additions to the brief's risk list

- **Pin ESP-IDF to a release.** v5.5.5 or v6.0.2 minimum. Beyond the NimBLE bug
  above, the C5 fixes for PSRAM reset hang, AES/SHA-on-PSRAM corruption and
  Wi-Fi/BLE sleep-coexistence watchdogs all land in v5.5.2+/v6.0+.
- **ECDSA Secure Boot V2 is broken on the C5** (ROM-level, no software fix, needs
  new silicon). Use **RSA** Secure Boot V2 instead. OTA signature verification at
  the application layer is unaffected.
- **Check the C5 silicon revision on arrival** (`esptool chip_id`). HUK-576
  leaves the hardware-unique key unavailable through rev v1.0 with no
  workaround, which blocks key-manager-derived flash encryption — directly
  relevant to persisting a device credential in NVS. Fixed in v1.2.
- **`esp_coex_preference_set()` is deprecated, and its replacement does not
  cover this case.** The public status bits in `esp_coexist.h` are BLE-mesh
  (`ESP_COEX_BLE_ST_MESH_*`) and A2DP only — there is no bit meaning "I have a
  BLE connection whose latency matters". So there is no supported way to bias
  the scheduler toward BLE for a plain central + STA app. The levers that do
  exist are WiFi power save, the BLE connection interval (which the scanner
  dictates, not us), and measurement.
- **Do not accept the scanner's preferred connection parameters.** `0x2A04`
  advertises 7.5 ms interval with slave latency 100 against a 3 s supervision
  timeout — thin margin under coexistence. In practice the peripheral then
  requests 20 ms with latency 0, which is much healthier, but the central should
  not rely on that.

## Two gotchas worth knowing

**`ble_store_config_init()` is mandatory and undeclared.** ESP-IDF does not
declare it in any public header, but without it NimBLE's bond store callbacks
stay null, pairing cannot allocate a bond, and `ble_gap_security_initiate()`
returns `BLE_HS_ENOTSUP` (8). That error reads exactly like "security is not
compiled into this build", which sends you off checking Kconfig — `NIMBLE_BLE_SM`
was 1 the whole time. Declare it yourself and call it after `nimble_port_init()`.

**Asymmetric bond loss is real and it looks like a MIC failure.** Bond the
scanner to anything else and it silently evicts the ESP32 — its bond table is
tiny, plausibly a single slot. The ESP32 keeps an LTK it believes is valid,
encryption then fails with:

```
encryption change: status 573   (0x023D = HCI "Connection Terminated Due to MIC Failure")
```

Retrying with that key loops forever. `BLE_GAP_EVENT_ENC_CHANGE` with a non-zero
status now deletes the stored bond via `ble_store_util_delete_peer()` and
re-pairs on reconnect, which recovers in one cycle.

## Getting the scanner into BLE mode

Four barcodes, in order, encoded as plain ASCII in Code 128 — so they can be
rendered on screen rather than printed. `zint --barcode=20 -d '%%EnterSet'`
produces a scannable one.

| Payload | Meaning |
|---|---|
| `%%EnterSet` | enter setup mode |
| `%%SpecCodeAC` | Bluetooth BLE mode |
| `%%SpecCode99` | pair with receiver |
| `%%ExitSet` | exit setup mode |

`%%SpecCodeAA` is the way back to HID mode. Render it before you need it.

### "Paired but amber": connection setup had no timeout

The symptom: connect to a bridge that has been running a while, the scanner's
own indicator shows paired, but the LED stays amber and nothing is received.
Scanning a code makes the scanner drop and reconnect, and the second attempt
works.

Setup runs as a chain, each step waiting on the peer:

```
LINK_ESTAB -> security_initiate() -> ENC_CHANGE -> discover -> write CCCD -> linked
```

Nothing in it had a timeout. A scanner that accepts the connection and then
never answers the pairing request -- seen with a low battery -- left the link
up at the link layer, which is why it reads as paired from its side, while the
firmware sat waiting for an event that was never coming. Both ends believed
something different and neither retried, which is the worst kind of stuck.

Three fixes:

- **A setup watchdog.** Ten seconds from connect to subscribed, or the link is
  dropped and the scan restarts. The failure is now a logged blip instead of a
  permanent state.
- **`BLE_HS_EALREADY` was a dead end.** Discovery only ever started from
  `ENC_CHANGE`, so if the link was *already* encrypted -- when
  `security_initiate()` returns `EALREADY` and no event follows -- the same
  hang occurred for a completely different reason. It now goes straight to
  discovery.
- **Bond deletion escalates instead of guessing.** The two causes of an
  encryption failure cannot be told apart from this side. A radio blip or a
  half-asleep low-battery scanner produces a timeout, and the right move is to
  keep the bond and retry. A *stale* bond -- our LTK survived, the scanner's
  copy did not, which its store does not guarantee across a dead battery --
  produces **the same timeout**, because this stack does not reject an unknown
  key, it just never answers; the MIC failure that would prove the key bad only
  surfaces if encrypted traffic flows. (That is why the folk remedy worked:
  scanning while stuck forced traffic, the MIC check failed, and the link
  finally died.) Deleting on the first failure re-pairs needlessly on every
  blip; never deleting on timeouts loops forever on a stale key -- both were
  shipped at some point during this project. So: tolerate one failure, delete
  the bond on the second consecutive one. Just Works pairing costs ~300 ms,
  which makes escalation nearly free.

One caveat, measured: when the scanner wedges mid-encryption, the *teardown* is
slow and not ours to hurry. The watchdog terminates (now at 3 s), but the
controller cannot complete the termination while the LL encryption procedure is
pending with an unresponsive peer — one observed cycle took 30 s (the SM
timeout) plus 10 s (LL response timeout) before the link actually died. The
watchdog therefore has a second phase: 2 s after a termination that has not
completed, it resets the NimBLE host outright (`ble_hs_sched_reset()`, private
but linked, same story as `ble_store_config_init`). WiFi and MQTT are
untouched; BLE re-syncs and rescans in ~100 ms.

### How the saga actually ended

Every bond policy above turned out to be treatment for the wrong disease. The
sequence of theories, each killed by a measurement:

1. *Stale bond* — our stored LTK outliving the scanner's. Plausible, fixed
   with deletion-and-re-pair, and yet fresh pairing then stalled identically
   with nothing stored at all.
2. *Setup procedure collision* — three concurrent procedures thrown at a
   2013-era stack. Serialized (one in flight at a time, MTU after encryption);
   good hygiene, kept; changed nothing.
3. *The actual mechanism*: after a power-on, the scanner's **SMP simply stops
   answering** — any pairing or encryption request meets silence until
   something wakes its host, and a trigger pull is what does it. Its **ATT
   layer keeps working the entire time**: during one "stalled pairing", a
   trigger pull delivered a barcode notification over the unencrypted,
   unsubscribed link, straight through to MQTT.

So the fix was not a better pairing strategy. It was noticing that the only
subsystem that fails is one the data path never needed, and removing it:
`SCANBRIDGE_ENCRYPT 0`, connect → discover → subscribe, ~1 s, verified across
scanner power cycles that defeated every pairing-based approach that day.

Two residual quirks, both handled: after a power-on the scanner sometimes
advertises its name from a transient random address that never completes a
connection (the 5 s connect timeout bounds the cost, and the rescan finds the
real one), and `BLE_GAP_EVENT_LINK_ESTAB` fires for failed connections too, so
its status field must be checked before acting on it.

The success path is logged too (`pairing requested, waiting for the scanner`).
Without it, "pairing was requested and ignored" and "pairing was never
requested" produced identical output -- no output -- which is exactly the
ambiguity that made this hard to find.

## Device facts

| | |
|---|---|
| Advertised name | `ScanAvengerBLE` |
| Advertised service | `0xFEEA` (16-bit, **not** a 128-bit custom UUID) |
| Notify characteristic | `0x2AA1`, value handle 42, CCCD 43 |
| Write characteristic | `0x2AA2`, value handle 47 (accepts writes, does nothing) |
| Pairing | LE **Legacy**, Just Works; entirely optional — data flows without encryption, and SMP goes silent after power-on until the host wakes |
| ATT MTU | 185 |
| Connection params | peripheral forces 20 ms interval, latency 0, 3 s timeout |
| LE Data Length Extension | unsupported (`BLE_ERR_UNSUPP_REM_FEATURE`) |

Both characteristic UUIDs are SIG-assigned values reused for vendor purposes —
`0x2AA1` is officially *Magnetic Flux Density – 3D*. Tools that pretty-print SIG
names mislabel them, and anyone filtering for "the custom characteristic" skips
right past them.

The scanner advertises **without** the "BR/EDR Not Supported" flag
(`AdvertisingFlags = 0x02`), because it is genuinely dual-mode — HID and SPP are
Classic. That has a sharp consequence on Linux: once no bond exists, BlueZ pages
it over BR/EDR and every connection fails with `Page Timeout`, while the device
sits there advertising happily. Forcing the adapter LE-only fixes it:

```sh
sudo btmgmt power off; sudo btmgmt bredr off; sudo btmgmt power on   # revert with bredr on
```

## Status LED

Onboard WS2812 on GPIO 48, **RGB**-ordered on this board (not the usual GRB).

| Colour | Meaning |
|---|---|
| amber | **cannot answer** -- scanner or broker missing |
| dim blue | ready: scanner attached and broker reachable |
| green flash | scan sent, verdict expected |
| amber flash | scan held, no link, no verdict coming |
| red flash | scan lost -- rescan it |
| bright green pulse | **accepted** |
| solid red, latched | **rejected** -- clears on the next scan |

Idle is dim blue rather than off on purpose: dark has to mean broken, or a dead
board and a working idle one look identical.

## MQTT

Scans are published to the broker in `CONFIG_SCANBRIDGE_MQTT_URI` — `mqtt://broker.lan:1883`
here, resolved by the OPNsense box, which registers DHCP leases in DNS so the
name follows the host if its lease moves. Worth using a name rather than the
address: this box is a DHCP client, and when the address goes stale the symptom
is a bare transport error with everything else looking healthy.

`broker.local` is **not** an alternative. It resolves to a Tailscale IPv6 address
(`fd7a:115c:...`), not the LAN IPv4, so pointing the firmware at it would fail in
a way indistinguishable from a dead broker.

The client is not started until the station has an IP. Starting it at boot buys
one guaranteed-doomed connect attempt and then esp-mqtt's 10 s reconnect
backoff, so a device whose network was up at 1.8 s did not reach the broker
until 15.4 s — and logged a transport error on every boot, which is how people
learn to ignore real errors. Deferred, it connects 40 ms after the IP arrives.

The device names
itself from its MAC — `scanbridge-a1b2c3` — and owns three topics under it:

| Topic | Direction | QoS | Retained |
|---|---|---|---|
| `scanbridge/<id>/scan` | uplink | 1 | no |
| `scanbridge/<id>/status` | uplink | 1 | **yes** |
| `scanbridge/<id>/config` | downlink | 1 | yes (by the publisher) |

```json
{"seq":100,"id":"scanbridge-a1b2c3","code":"123123","uptime_ms":11840}
```

QoS 1 is at-least-once: a duplicate is recoverable at the far end via `seq`, a
lost scan is not recoverable at all. `scanbridge-watch` flags redeliveries rather than
hiding them.

### Status is a presence topic, not a log line

`scanbridge/<id>/status` is retained and doubles as the MQTT last will. A subscriber
that connects an hour later still learns the device exists and what state it is
in, and the *same topic* answers whether the device said goodbye or simply
vanished — from the subscriber's side those are deliberately indistinguishable.
Verified by resetting the board with no clean disconnect: the will landed 18 s
later (the broker's keepalive), then the device reappeared.

This is the brief's "instrument silence" principle applied to the network. A
bridge that has stopped scanning and a bridge that has died look identical in a
list of scans, and only one of them needs someone to walk over.

### Sequence numbers survive reboots

The backend dedupes on `seq`, so a repeat would be silent data loss. Committing
one number to flash per scan would be slow and hard on the part, so a block of
100 is reserved at a time: NVS holds the first number *not yet handed out*, and
is written only when a block runs dry.

A reboot therefore skips whatever was left in the current block — the counter
visibly jumps 0 → 100 across a reset. **Gaps are fine; reuse is not.** One flash
write per hundred scans.

### The queue is a jitter buffer, not a store

This device is **not a data logger**. Every scan needs an accept/reject answer,
and an answer needs a link -- so a scan captured while offline is not a scan
saved, it is a scan whose verdict is not coming. The operator wanted to know
*then*, standing at the item.

That premise decides the design:

- Scans queue in RAM (`CONFIG_UPLINK_QUEUE_DEPTH`) to ride out a blip of a few
  seconds, which is short enough that the operator is still there.
- Anything held longer than `CONFIG_UPLINK_MAX_SCAN_AGE_S` (60 s) is
  **dropped, not published**. A verdict for a scan from ten minutes ago cannot
  be acted on by anyone, and the backend would process a stale event as
  current -- worse than never receiving it. The MQTT message expiry is set to
  match, so the broker drops a late one too.
- There is **no flash-backed queue**, and there should not be. Durability
  would preserve scans whose value expired while they sat there.

The brief calls the offline queue "non-negotiable" on the grounds that losing
scans is worse than the phone. That was written when capture was the goal.
Once every scan needs an answer, a durable queue buys nothing the operator can
use, and **the scanner's own 16 MB batch mode is the right tool** for a genuine
outage -- it is designed for exactly that, and the brief already lists it as a
fallback. It should be promoted to *the* answer.

Two consequences worth noticing:

- **The `storage` partition is free.** It was reserved for the flash queue, and
  1 MB is enough to make dual OTA fit on 4 MB hardware -- which was one of the
  arguments for the C5's 8 MB.
- **Reboot-as-recovery becomes viable.** It was ruled out because restarting
  would discard queued scans; those scans turn out not to be worth protecting,
  so a watchdog *may* reboot to clear a wedged state.

### Nothing is authenticated

Plaintext MQTT, anonymous broker. Scan payloads cross the LAN in the clear and
anyone on it can publish to the same topics — including forging scans. Fine on a
bench; the brief's provisioning flow, where the device trades a one-time claim
token for a device-scoped credential in NVS, is where per-device auth and TLS
belong. Do not put this on a floor as it stands.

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

### Stack sizes are measured

ESP-IDF reports stack high-water marks in **bytes**, unlike stock FreeRTOS
which reports words. Read them as words and every task looks four times
healthier than it is.

Measured under load (scans arriving while WiFi and MQTT are working), worst
case free stack:

| task | before | after | size | headroom |
|---|---|---|---|---|
| `Tmr Svc` | 440 B | 1384 B | 2048 | 68% |
| `heartbeat` | — | 1532 B | 3072 | 50% |
| `nimble_host` | 1236 B | 1724 B | 4096 | 42% |
| `mqtt_pub` | 1072 B | 2096 B | 5120 | 41% |
| `wifi_join` | 2516 B | 2516 B | 4096 | 61% |

Three changes got there, and only one of them was "make the stack bigger":

- **The heartbeat moved off the FreeRTOS timer service task onto its own.** It
  was the deepest thing on a task shared with every other component that
  queues timer work — 21% headroom — because it formats a double, calls
  `esp_wifi_sta_get_ap_info()`, and calls `ble_gap_conn_find()`, which takes
  the NimBLE host mutex. Reaching into three subsystems from a shared task is
  how you get a stack overflow nobody can attribute.
- **The notification path stopped using a bounce buffer.** It flattened each
  notification into a 512-byte stack local and then copied that into the
  reassembly buffer — an eighth of the NimBLE host task's budget for a copy
  that bought nothing. It now flattens straight into place; only the
  terminator needs to be known first, and that is one byte via
  `os_mbuf_copydata()`.
- `mqtt_pub` grew to 5120, because `payload[768]` and `escaped[512]` are
  genuinely locals there and `next_seq()` descends into an NVS commit.

Worth keeping 25–30% margin rather than trimming to fit: the only detector
configured is `CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY`, which reports at
the next context switch — well after the corruption.

## Watchdogs

Four are in play and they protect against different things. Only two are ours.

| | what it catches |
|---|---|
| `ESP_INT_WDT` (300 ms) | an ISR that never returns |
| `ESP_TASK_WDT` (5 s, **idle tasks only**) | a runaway task starving the system |
| setup watchdog (3 s + 2 s) | a scanner that connects and stops answering |
| broker watchdog (30 s) | a link that is up while delivering nothing |

**The custom tasks are deliberately not subscribed to the task watchdog**, and
that is worth stating because it looks like an oversight. `wifi_join` waits on
`ulTaskNotifyTake(portMAX_DELAY)` and legitimately does nothing for days when
WiFi is stable; `publisher_task` yields properly. The TWDT fires when a
subscribed task fails to reset it in time, so subscribing these means either
false panics or adding artificial wakeups purely to pet the dog — restructuring
correct code to satisfy a tool measuring the wrong thing. It is watching the
idle tasks, which is the configuration that actually earns its keep.

What was genuinely unprotected is not CPU starvation but **liveness of
purpose**: every task yielding, nothing firing, and no scans reaching the
backend. That is what the two bounded-operation watchdogs are for. Both follow
the same shape — watch one operation whose normal duration is *measured*, and
escalate when it is exceeded:

- connection setup measures ~1 s → give up at 3 s, reset the BLE host at 5 s
- broker connect measures ~40 ms → complain and force a reconnect at 30 s

### Nothing reboots to recover, on purpose

The scan queue is in RAM. Restarting to fix an unreachable broker would discard
exactly the scans that could not be sent — trading a recoverable outage for
permanent data loss. Reboot-as-recovery has to wait for a queue that survives a
reboot, which makes the flash-backed queue a prerequisite for the recovery
policy rather than an independent nicety.

### Reset reason

Panics reboot with a zero-second delay and print a backtrace to a console
nobody is attached to, so in the field every reset looked identical: the device
was there, then it was there again. `esp_reset_reason()` now rides in the
retained status topic and `scanbridge-watch` colours the alarming ones red:

```
14:49:49  online   scanbridge-a1b2c3 vf53d069  reset:usb
```

`brownout` in particular is a supply problem no amount of firmware reading
would reveal — worth having before the C5 goes on a LiPo.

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

## Build and run

```sh
. ~/Projects/Esp/esp-idf-v6.0.2/export.sh     # NOT the shared ~/Projects/Esp/esp-idf
idf.py build
idf.py -p /dev/ttyACM0 flash
```

Two compile-time flags in `main/main.c` isolate the radios, which is how most of
the findings above were established:

| Flag | Effect |
|---|---|
| `SCANBRIDGE_BLE 0` | WiFi only; the BLE stack is never started |
| `SCANBRIDGE_ENCRYPT 1` | pair fresh each connect (never stored); default is plaintext |

Both radios share one front end, so when either misbehaves the first question is
always whether it still misbehaves alone. Being able to answer that without
editing the boot path is worth the two lines it costs — it is what ruled
coexistence out of the AP-selection bug in about four minutes.

Serial notes for the S3's native USB (`/dev/ttyACM0`):

- **Only one reader at a time.** A second one silently gets nothing while the
  first consumes the bytes, which looks exactly like a dead device.
- Killing a `uv run` wrapper does **not** kill the child python holding the port.
  Check with `fuser /dev/ttyACM0` and kill the listed PIDs.
- Output written while no host had the port open is discarded. Open the port
  first, then pulse DTR/RTS to reset, or you miss the boot log.
