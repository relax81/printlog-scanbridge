# Design decisions, and what changed them

Why the firmware is shaped the way it is. Several of these reverse an earlier
decision in this same project. Where that happened the reversal is kept along
with its evidence rather than tidied away, because the wrong version was
reasonable at the time and someone will otherwise re-derive it.

## The premise: this device owes an answer

Every scan needs an accept/reject verdict, and a verdict needs a link. That one
sentence decides more of the design than anything else here: it is why the
queue is a jitter buffer rather than a store, why a scan taken offline flashes
amber rather than green, why "ready" means scanner *and* broker, and why
rebooting to recover became acceptable.

It replaced an earlier premise -- that capturing barcodes was the goal -- which
had produced a flash-backed queue requirement, an "offline, keep going"
operator state, and an hour-long scan expiry. All three were wrong, and none of
them looked wrong until the premise was said out loud.

## The verdict is an LED command, not a judgement

The firmware used to receive `{"ok": bool}` and decide for itself that
acceptance meant a green pulse and rejection a latched red. That put the policy
in the one place that needs a reflash to change, on a device whose whole point
is that a host can think for it.

The verdict now carries `color`, `brightness`, `blink` and `sustain`, and `ok`
is gone. The backend decides what an answer looks like; the firmware renders
it. This makes the bridge *more* general rather than more specific — the same
firmware can drive a warehouse accept/reject workflow, a three-state sorting
task, or anything else, without being touched.

Two guard rails, both of which exist because the LED is the only output an
operator has:

- **Every field is clamped.** `blink: 255` at a 140 ms half-period is a device
  that appears dead for over a minute. There is no keyboard and no way to
  rescue it in the field, so nothing reachable from the network may put it in a
  state it cannot leave.
- **A verdict may not render as darkness.** `#000000`, or any colour scaled to
  nothing by `brightness: 0`, would leave the LED off *and held*, since a
  latched verdict outranks the ready state. Dark is how a dead device looks.
  Found by testing `brightness: -50`, which clamped to zero exactly as designed
  and produced something indistinguishable from a crash.

An unparseable verdict shows amber and latches. It must resemble neither
approval nor a clean rejection: "the backend said no" and "we could not read
what the backend said" are different problems and the operator needs to tell
them apart.

## WiFi went on a second lamp, not a fourth colour

Amber means "cannot answer a scan". It covers three unrelated failures: no
scanner, a station that never associated, and a broker that is not there.
Three different people go and fix those, and the LED could not tell them
apart.

The obvious fix is more colours. It was rejected: the operator's vocabulary is
the expensive part, not the pixel. Someone standing at a bench needs to know
whether to pull the trigger, and growing that from two colours to four to carry
information only a technician acts on makes the common case worse to serve the
rare one. It also spends hues the backend owns -- the verdict palette is
deliberately unconstrained, and every colour the firmware claims is one a
backend can no longer mean something else by.

So the split went onto a second lamp instead, where it costs the operator
nothing: the board's own LED, off for dead, blinking for WiFi down, solid for
up.

Two things fell out of it that were not the reason for doing it.

The first is that it made the C5 usable before any soldering. That board has
no addressable LED -- a yellow user LED and a charge indicator -- so a bare one
with nothing wired to D10 renders the entire colour vocabulary to nobody. The
firmware was running dark and indistinguishable from not running at all, which
is precisely the confusion *Idle is dim blue* exists to prevent, arriving from
a direction that decision did not anticipate: not a colour choice, but a board
that cannot show colours.

The second is that off had to stop being a WiFi state. The obvious mapping is
off/blink/solid for down/joining/up, and it is wrong here for the same reason
dark idle is wrong -- it makes a disconnected board and a dead one identical.
So down blinks, and off is reserved.

## A new image proves itself by answering, not by booting

OTA became a requirement, which retired the `factory` partition and the
argument that had kept it: dual OTA plus a flash-backed queue did not fit on
the bench board's 4 MB, and the C5's 8 MB was chosen partly to end that. Two
3 MB slots now, against a 1.47 MB app.

The interesting decision is not the layout, it is what counts as a working
image.

ESP-IDF's rollback support boots a new image once and reverts unless the image
calls `esp_ota_mark_app_valid_cancel_rollback()`. The obvious place for that
call is early in `app_main`, and for most firmware that is right: if it runs,
it works.

It is wrong here. This device owes an answer for every scan, so an image that
boots, brings up WiFi and cannot reach the broker is not a degraded device --
it is a device that answers nothing, which is the failure the entire design
exists to prevent. Confirming such an image would make the rollback mechanism
agree that a useless device is a working one.

So the call sits in `on_uplink_up()`. The image is confirmed when the broker is
reachable and not before. A bad SSID, a wrong password, a broken uplink, a
change that compiles and cannot connect -- all of them now fail safe, on a
device with no console, without anyone walking over to it.

The cost is a class of false rollback: an image that is fine but boots while
the broker happens to be down will revert. That is the right way round. A
device one version behind is a nuisance; a device that cannot answer and does
not know it is the thing being prevented.

The same reasoning puts the SHA256 check *before* the slot is made bootable
rather than after. IDF already embeds a hash the bootloader verifies, so a
corrupt image fails to boot either way -- but failing it before the reboot is
the difference between a device that ignored a bad update and one that rebooted
into a rollback in front of an operator.

And the reboot waits for the scan queue to drain, because the queue is in RAM
and every scan in it is owed an answer. Bounded at 15 s: a wedged uplink would
otherwise mean a device that can never be updated again, which trades a
temporary problem for a permanent one.

## The device answers whoever replies first

There is no notion of an authorised backend. Anything that can reach the broker
can answer a scan, and the firmware renders whatever arrives.

That is a consequence of the device being dumb, not an oversight, and it has a
cost worth stating: two backends running at once both reply, and the operator
sees whichever landed last. Making the firmware pick a favourite would mean
teaching it who to trust, which is the policy this design deliberately keeps
off the device — so the answer belongs upstream, in a backend that claims a
device and ignores the rest.

It is also the same gap as the authentication one below. A device that renders
any verdict it is handed is a device that renders a forged one, and both close
the same way: with the provisioning flow the brief describes.

## The queue is a jitter buffer, not a store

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

## Requires ESP-IDF v6.0.2 or newer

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

## What was actually load-bearing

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

## Choosing the broker address, and when to connect

Scans are published to the broker in `CONFIG_UPLINK_URI` — `mqtt://broker.lan:1883`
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

## MQTT 5, and the three properties that earn their place

Not for novelty. Three properties change behaviour rather than bytes:

**`will_delay_interval` stops presence flapping.** Without it the broker
publishes the offline notice the instant TCP drops, so an AP roam that recovers
in under a second still shows offline-then-online back to back. Observed in
testing:

```
00:07:39  OFFLINE  scanbridge-a1b2c3
00:07:39  online   scanbridge-a1b2c3
```

An indicator that cries wolf gets ignored, which defeats the point of having
one. The broker now holds the notice and discards it entirely if the device
reconnects first.

**`session_expiry_interval` keeps subscriptions and undelivered QoS 1 traffic
alive across that same gap**, so the verdict for a scan taken just before a
roam is still waiting when the device returns. Effectively a broker-side
downlink queue.

**`message_expiry_interval` drops what has gone stale** rather than delivering
it late. A verdict nobody collected within a minute is worse than no verdict:
the operator has moved on and acting on it would be confusing.

And **request/response** (`Response Topic` + `Correlation Data`) means a verdict
is matched to its scan by the protocol rather than by parsing it back out of a
payload. That also settled a question worth recording: CoAP was considered for
lower verdict latency, and the measurements say the transport is not the problem
— the broker and backend together account for under 1% of the round trip.


## Status is a presence topic, not a log line

`scanbridge/<id>/status` is retained and doubles as the MQTT last will. A subscriber
that connects an hour later still learns the device exists and what state it is
in, and the *same topic* answers whether the device said goodbye or simply
vanished — from the subscriber's side those are deliberately indistinguishable.
Verified by resetting the board with no clean disconnect: the will landed 18 s
later (the broker's keepalive), then the device reappeared.

This is the brief's "instrument silence" principle applied to the network. A
bridge that has stopped scanning and a bridge that has died look identical in a
list of scans, and only one of them needs someone to walk over.

## Sequence numbers survive reboots

The backend dedupes on `seq`, so a repeat would be silent data loss. Committing
one number to flash per scan would be slow and hard on the part, so a block of
100 is reserved at a time: NVS holds the first number *not yet handed out*, and
is written only when a block runs dry.

A reboot therefore skips whatever was left in the current block — the counter
visibly jumps 0 → 100 across a reset. **Gaps are fine; reuse is not.** One flash
write per hundred scans.

## Nothing is authenticated

Plaintext MQTT, anonymous broker. Scan payloads cross the LAN in the clear and
anyone on it can publish to the same topics — including forging scans. Fine on a
bench; the brief's provisioning flow, where the device trades a one-time claim
token for a device-scoped credential in NVS, is where per-device auth and TLS
belong. Do not put this on a floor as it stands.

## Roaming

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

**6. 5 GHz floor coverage — first evidence in, and it favours the pessimistic
reading.** Measured on the C5 associated to 5 GHz: a 161 ms mean verdict round
trip against the S3's 179 ms on 2.4 GHz — a 10% improvement that is exactly the
S3's p50, from a burst that flattered the C5. See *The C5 on 5 GHz is not
meaningfully faster* in `measurements.md`. Not closed: that is a mean, and the
variance is the finding. The original reasoning, unchanged:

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
- **The C5 arrived at rev v1.0, so HUK-576 applies.** This list asked for the
  revision to be checked on arrival; it was, and the answer is the bad one.
  `esptool` reports ESP32-C5 revision v1.0, 8 MB flash, MAC
  `38:44:be:1f:46:88`. HUK-576 leaves the hardware-unique key unavailable
  through rev v1.0 with no workaround, and it is fixed only in v1.2 silicon.
  That blocks key-manager-derived flash encryption, which is exactly how the
  device-scoped credential in NVS — see *Nothing is authenticated* — would have
  been protected by a key the firmware never sees. Three ways out, none free:
  source v1.2 parts, use a flash-encryption key that is not HUK-derived, or
  keep the credential off the device. Decide before Phase 3, not during.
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

