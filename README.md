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

**Not required either — but kept on purpose:** bonding and encryption. Tested
with `SCANBRIDGE_BOND 0` and a wiped NVS: an unbonded, unencrypted link subscribes and
receives scans normally (`encrypted=0 bonded=0`, scans arriving). So the minimum
viable path is just:

```
scan -> connect -> discover 0xFEEA -> write CCCD 0x0001 -> receive
```

`SCANBRIDGE_BOND` defaults to **1** anyway, which is a deliberate trade-off rather
than a requirement:

- *For:* scan payloads are not encrypted at the application layer at all, so
  link-layer encryption is the only thing standing between a passive sniffer and
  every SKU or parcel ID scanned on the floor.
- *Against:* it is LE Legacy Just Works, so anyone who captures the pairing
  exchange can derive the LTK — the protection is real but shallow. It also
  creates the bond-eviction failure mode below, which would not otherwise exist:
  without a bond, another host pairing to the scanner cannot leave the ESP32
  holding a dead key.

Set `SCANBRIDGE_BOND` to 0 if the deployment would rather have one fewer failure mode
than shallow encryption. With it off, `ble_store_config_init()` and the stale-bond
recovery are both unnecessary.

## WiFi

Everything below was measured on this bench against a four-AP home network, not
taken from documentation. The numbers are specific to that network; the failure
modes are not.

### Configuration

Credentials live in `sdkconfig.defaults.local`, which `.gitignore` excludes and
the top-level `CMakeLists.txt` picks up automatically when present. The
committed `sdkconfig.defaults` sets them empty, and an empty SSID means the
firmware runs BLE-only exactly as it did in Phase 1.

```
CONFIG_SCANBRIDGE_WIFI_SSID="bench-2g"
CONFIG_SCANBRIDGE_WIFI_PASS="..."
```

**The bench S3 is a 2.4 GHz radio.** `bench-5g` is 5 GHz only (channels
36/40/153/157), so it is not reachable from this board at all — the symptom is
`WIFI_REASON_NO_AP_FOUND` forever, which reads like a range problem rather than
a band one. The C5 is dual-band and can take that SSID; the S3 cannot.

### Choosing an AP, and why the driver's own answer was not good enough

The obvious configuration is `WIFI_ALL_CHANNEL_SCAN` plus
`WIFI_CONNECT_AP_BY_SIGNAL`, which is what every example does. On this network
it picked the strongest AP **about half the time** — measured over repeated
boots, with BLE running and with BLE stopped, so it is not a coexistence
artefact. The rest of the time it settled on an AP at −73 dBm with a −52 dBm one
available, and then dropped it on a beacon timeout within the minute.

That matters more than it sounds. The bad association is not a failed join that
retries; it is a *successful* join to a link that then misbehaves, so it
presents as intermittent packet loss rather than as a connection problem.

So the firmware scans and picks the BSSID itself, logging every candidate:

```
scanbridge.wifi:   candidate a4:2b:8c:00:11:01 ch=11 rssi=-53
scanbridge.wifi:   candidate a4:2b:8c:00:22:02 ch= 1 rssi=-73
scanbridge.wifi:   candidate a4:2b:8c:00:33:03 ch= 6 rssi=-73
scanbridge.wifi:   candidate a4:2b:8c:00:44:04 ch= 1 rssi=-77
scanbridge.wifi: joining a4:2b:8c:00:11:01 ch=11 rssi=-53
```

Deterministic across every boot since, and — more useful — a bad association is
now diagnosable after the fact instead of being a mystery.

### The AP rejects the first attempt, every time

Once pinned to a BSSID, the first `esp_wifi_connect()` fails with
`WIFI_REASON_AUTH_FAIL` after about 10 ms, and the second succeeds. Every boot,
with BLE running or stopped. That is band steering: a dual-band AP declining a
client it would rather see on 5 GHz, which this radio cannot reach.

Treating that as a failure cost a rescan and a backoff for something the AP was
always going to allow on the next knock — 21 s to an IP instead of 9. The join
now simply knocks again.

The retry policy is **reason-aware**, because the two failure modes cost wildly
different amounts:

| Failure | Cost per attempt | Policy |
|---|---|---|
| AP rejected us (`AUTH_FAIL` and friends) | ~10 ms | re-knock, up to 4 times |
| AP did not answer (`NO_AP_FOUND`) | ~4.8 s (driver probe timeout) | give up immediately, rescan |

Without that split, a stale cached AP burned 20 s in re-knocks to learn what the
first attempt had already established.

### Remembering the AP

A full scan is ~8.5 s of continuous receive before the station has even tried to
associate — the single largest block of radio-on time in the join, and on a LiPo
the one worth removing. A bridge sits in one place, so the last AP is almost
always still right. It is cached in NVS and tried first, with the scan as
fallback.

| Path | Time to IP |
|---|---|
| Driver's own AP selection | 5–21 s, wrong AP ~50% of the time |
| Explicit scan and select | 10.2 s, always the strongest |
| Remembered AP (the common case) | **1.7 s**, no scan at all |

Recovery from a stale cache was tested by corrupting the stored BSSID: one
failed attempt (~5 s), then a rescan, then a correct join at ~17 s.

### Roaming

`esp_wifi_set_rssi_threshold()` raises `WIFI_EVENT_STA_BSS_RSSI_LOW` when the
current AP drops below `CONFIG_SCANBRIDGE_WIFI_ROAM_RSSI` (−70 dBm by default, chosen
above the ~−75 dBm where beacon timeouts actually began here). The station then
scans and moves only for something at least 8 dB better, at most once every
30 s. RSSI wanders by several dB on its own, so a smaller margin would have it
ping-ponging between two APs and dropping the link on every hop — worse than
staying on the weaker one.

This is a disconnect and a fresh association, not a fast transition: it costs a
DHCP round trip and a second or two of downtime, which is why the margin is
generous.

**The proper answer exists and is not ready.** ESP-IDF ships a roaming app
(`CONFIG_ESP_WIFI_ENABLE_ROAMING_APP`) combining 802.11k/v with legacy roaming,
but in v6.0.2 it is gated behind `IDF_EXPERIMENTAL_FEATURES` and carries
Espressif's own warning that enabling it "can lead to unpredictable scanning,
connection and roaming attempts". Worth re-checking before Phase 3 ships; not
worth shipping to a warehouse floor today.

### Power

At rest the station uses `WIFI_PS_MIN_MODEM`, parking the radio between DTIM
beacons. `wifi_boost()` lifts it to `WIFI_PS_NONE` for
`CONFIG_SCANBRIDGE_WIFI_BOOST_MS` (4 s), and is called the instant a barcode arrives —
before the scan is even logged — so the radio is already awake when the verdict
comes back rather than waking up to receive it.

Measured RTT from a wired host on the same subnet:

| Power save | BLE | avg | max | loss |
|---|---|---|---|---|
| `MIN_MODEM` | disconnected | 561 ms | 2231 ms | 32.5% |
| `MIN_MODEM` | connected | 63 ms | 112 ms | 0% |
| `NONE` | connected | 26 ms | 74 ms | 0% |
| `NONE` | disconnected | 3.1 ms | 13.4 ms | 0% |

The first row is the one that looks alarming and matters least: with BLE down
there is nothing to send. The useful comparison is the middle two — **an active
BLE link already keeps the radio awake enough that modem sleep costs about 37 ms
of extra latency, not half a second**, because coexistence is servicing the BLE
connection every 20 ms regardless. Both sit well inside the brief's 200–500 ms
verdict budget.

That also means `wifi_boost()` is a smaller win than it looks on paper. It is
kept because it costs almost nothing and the margin is free, not because the
firmware would miss its latency budget without it.

**Not yet measured: actual current draw.** Everything above is latency, which is
a proxy at best. Sizing a battery needs a meter on the supply rail — and the
bench board is USB-powered, so this has to wait for the C5 on its LiPo. The two
open questions for that session are whether `esp_pm` DFS is worth enabling
(`CONFIG_PM_ENABLE` plus `CONFIG_ESP_COEX_POWER_MANAGEMENT`) and whether
automatic light sleep is survivable with both radios up.

**BLE power is not ours to tune.** The scanner requests a 20 ms connection
interval with zero slave latency and holds it; asking for 30–50 ms is refused.
So BLE's share of the radio is fixed by the peripheral, which also caps how much
coexistence can be improved from this end.

### Coexistence

Both radios share one front end and time-slice it 50/50 while connected. The
measured cost, with power save off in both cases so only BLE varies: WiFi RTT
goes from 3.1 ms average / 13.4 ms max to **26.1 ms average / 74.0 ms max, with
zero packet loss** — roughly three BLE connection intervals of worst case, which
is what time-division at 20 ms predicts. No BLE scans were lost during sustained
WiFi load.

Espressif's guidance is to run the WiFi stack and the Bluetooth controller and
host on **different CPUs**. The S3 can; the C5 is single-core and cannot. That
reads like a mark against the C5, and it was on the risk list until it was
measured — at which point it turned out not to matter.

Both configurations, 900 pings each under load with the BLE link up:

| WiFi task | mean | p50 | p90 | p99 |
|---|---|---|---|---|
| core 0 (with BT) | 43.2 ms | 39.1 ms | 95.6 ms | 119 ms |
| core 1 (separate) | 43.3 ms | 39.7 ms | 95.4 ms | 115 ms |

Indistinguishable. The bottleneck is the shared RF front end, not CPU
contention: one BLE connection event every 20 ms plus a trickle of MQTT leaves
both cores close to idle. Espressif's advice is aimed at throughput cases such
as A2DP streaming, not at a workload this light.

Two consequences. **The C5's single core costs nothing for this workload** —
strike it off the risk list. And since all three stacks default to core 0
anyway, every measurement in this project has effectively been a single-core
measurement, which makes the bench a better predictor of C5 behaviour than it
looked. It is pinned to core 0 explicitly now to keep it that way.

Worth noting how nearly this went the other way: the first sample of each
configuration showed a 300–400 ms outlier and a single pair of runs appeared to
show the tail halving. It was noise. Percentiles over 900 samples say
otherwise, and `max` should not be trusted as a statistic here.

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

**3. Encryption / bonding — answered.** The scanner pairs **LE Legacy, Just
Works** and rejects Secure Connections outright; confirmed from its own SMP
Pairing Response in an HCI capture. It does **not** require bonding: with
`SCANBRIDGE_BOND 0` and a wiped NVS, an unbonded plaintext link subscribes and
receives scans normally. Bonding is kept as a deliberate trade-off, not a
requirement — see above.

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
slow and not ours to hurry. The watchdog terminates at 5 s, but the controller
cannot complete the termination while the LL encryption procedure is pending
with an unresponsive peer -- one observed cycle took 30 s (the SM timeout) plus
10 s (LL response timeout) before the link actually died. Worst case observed,
fully unattended: ~55 s from first connect to subscribed, against ~3 s when the
scanner is healthy. The state machine recovers on its own either way; the dead
air in the middle belongs to the peer.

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
| Pairing | LE **Legacy**, Just Works; bonding optional, see `SCANBRIDGE_BOND` |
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
| amber | scanning, scanner not found |
| dim blue | connected, encrypted, subscribed, idle |
| green flash | barcode received |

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

### The offline queue is not the real one yet

Scans are queued in RAM (`CONFIG_SCANBRIDGE_MQTT_QUEUE_DEPTH`, 32 by default) and held
until the broker is reachable. The publisher task waits rather than dropping, and
a failed publish goes back to the *front* of the queue so ordering holds.

This is **not** the durable queue the brief requires. It is lost on reset and on
a flat battery. It exists so a WiFi blip does not cost scans, and so the wire
format and the sequence numbering are settled before the flash-backed version
gets written against them. The `storage` partition is already reserved for it.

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
| `SCANBRIDGE_BOND 0` | plaintext BLE link, no pairing |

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
