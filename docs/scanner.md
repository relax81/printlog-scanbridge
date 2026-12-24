# The ScanAvenger SA1100 over BLE

Recovered by enumeration and measurement. The vendor documents none of it: the
manual says BLE mode "requires custom software" and stops there.

Useful beyond this project. The `%%SpecCode` configuration dialect is shared
across rebrands of the same OEM firmware -- `juitnow/juit-alacrity-setup`
documents 274 of the same codes for an "Alacrity" scanner, and NETUM units
behave identically -- so the facts below likely apply to those too.

## Using the scanner with a phone

The bridge reconnects the moment the link drops, so simply disconnecting does
not free the scanner. Instead the bridge can *release* it: it disconnects, stops
scanning for it, and takes it back after a set time.

- On the setup page, Overview, Scanner card: pick a time and press **Release for a phone**. **Take back now** ends it early.
- Or scan `SB-RELEASE-15` (15 minutes) or `SB-RELEASE-60` (1 hour) from the Codes tab, "Use the scanner with a phone". Press **Save image** on a code to print it or keep it on your phone. The bridge handles these codes itself; they are never sent to MQTT or Filametrics.

Then connect the scanner to the phone as usual. A restart of the bridge also ends a release. Not tested with a phone yet.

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

## Symbology is not reported, but can be

The payload carries no symbology tag: raw ASCII exactly as scanned, `CR`
suffix, nothing else. That is the factory setting, confirmed both on the wire
and by the manual marking `AIMENA0` as the default.

Two ways to turn it on, neither of them using the `%%` prefix that the
`%%SpecCode` family does:

| Payload | Effect |
|---|---|
| `AIMENA0` | AIM ID off — **default** |
| `AIMENA1` / `AIMENA2` | AIM ID before the barcode |
| `IDENA0` | Code ID off |
| `IDENA1` / `IDENA2` | Code ID as prefix / suffix |
| `PRGCID` | define a custom Code ID per symbology |
| `CLRAID` | clear custom Code IDs |

**AIM ID is the one to prefer.** It is ISO/IEC 15424 — `]C0` Code 128, `]E0`
EAN-13, `]Q0` QR — so a backend parses it portably rather than depending on a
vendor's private single-character mapping.

Untested here; the firmware currently assumes no prefix. Enabling it would
change the payload format, so the identifier should be split into its own field
rather than left glued to the code, or every lookup downstream breaks.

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

## The link that never establishes

## "Paired but amber": connection setup had no timeout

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

## How the saga actually ended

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

## NETUM C750

A second scanner, and a different OEM family. The README guessed NETUM units
would share the SA1100's protocol; the guess was half right. The *shape* is
identical -- ASCII barcode plus CR over a notify characteristic, one scan per
notification -- and every identifier differs. Nothing about the SA1100's
`%%SpecCode` dialect applies. The firmware handles it as a profile
(`idf.py menuconfig` -> *Scanner BLE link* -> *Scanner model*), which is a set
of defaults rather than different code.

### Device facts

| | |
|---|---|
| Bluetooth module | **Feasycom FSC-BT825**, fw 1.6.5, hw 1.1 (from the Device Information service) |
| Advertised name | factory `C barcode scanner`; renamed here to `C750-C30D` |
| Advertised service | `0xFFF0` (16-bit) -- the FSC-BT825 serial-over-BLE service |
| Notify characteristic | `0xFFF1`, value handle 10, CCCD 12 |
| Write characteristic | `0xFFF2`, value handle 13, write and write-without-response -- **live**, unlike the SA1100's |
| Also present | `0x180A` Device Information: manufacturer, model, serial, hw/fw revision |
| Address | random static, derived from the serial (`DC0D304BC30D` -> `DD:0D:30:4B:C3:0D`) |
| Payload | raw ASCII, bare `CR` -- same as the SA1100; 30-byte codes arrive whole |
| Connection interval | 15 ms (the SA1100 forces 20) |
| Pairing | NETUM's own SDK never bonds; plaintext link |
| Idle | sleeps after 1 min; `$RF#ST00` disables it |

The random static address matters for one thing: it is LE-only, so the BlueZ
BR/EDR paging trap above does not apply here even though the module is
dual-mode.

### Two command sets, and the interface trap

The scanner forwards `AT+` barcodes to the Feasycom module and `$XX#YY` /
`%#...` barcodes to its own engine. The manual prints all of them as images
with no text under them; these were recovered by decoding the barcodes from
the PDF and pinning each to its caption by pixel position.

**It ships using its 2.4 GHz USB dongle, not Bluetooth.** The Bluetooth
HID/SPP/BLE codes select a mode *within* the Bluetooth interface, and do
nothing visible until Bluetooth is the active interface. This cost an hour:
`AT+MODE=3` was scanned, nothing advertised, and the scanner was fine.

| step | code | |
|---|---|---|
| 1 | `%#IFSNO$4` | *Working via Bluetooth* -- select the interface |
| 2 | `AT+MODE=3` | BLE mode (1 = SPP, 2 = HID, the default) |
| 3 | `AT+NAME=C750-C30D` | name it; see below |
| escape | `AT+MODE=2` | back to HID; forget the old host first |
| | `%%ALL-CH` | un-pair from a previous host |

Also: "wired wins automatically" -- a plugged-in USB cable overrides all of
this.

### Naming

Feasycom documents `AT+NAME` as the Classic name and `AT+LENAME` as the BLE
one. NETUM's firmware does not honour that split: `AT+LENAME=` did nothing
here, while `AT+NAME=` -- the form NETUM's own "Modify Bluetooth Name" tool
generates, decoded from its QR -- changed the BLE name. That also explains
the factory name: `C barcode scanner` is simply what someone set with
`AT+NAME` on the line.

Naming convention: model plus the unit's MAC suffix, `C750-C30D`. It matches
the bridge's `scanbridge-1f4688` and the label printers' `Y813BT-EAFF`, stays
under the advertising-packet budget, and lets the firmware match on the
`C750` prefix while health shows which unit attached.

### A slow, double-beeping attach means it remembers someone else

After the C750 had been connected from the desk a few times during
characterisation, it started taking up to nine seconds to attach to the
bridge, sometimes quickly and sometimes not, and made two pairing sounds each
time instead of one. Measured from the desk: the scanner began advertising
promptly at ~190 ms intervals and then sat there for nine seconds before the
bridge took it. Measured from the bridge, over the health topic: `fails=0`
across every attach and setup in 700-800 ms, so the bridge was never chasing
a ghost and never slow once it saw the scanner.

The cause is the module's, and it is default behaviour: Feasycom's
`AT+AUTOCONN` (default 3) makes the FSC-BT825 **attempt to reconnect to its
last host after power on** before advertising to anyone else. The last host
was the desk. Three attempts at a laptop that was not listening, then
advertise, then the bridge connects -- the wait, the variability, and the
second sound, all from one setting.

`%%ALL-CH` clears the memory and fixes it until the next time something else
connects to the scanner directly -- which is exactly what a technician's
laptop will do on a floor. The robust fix is `AT+AUTOCONN=0`, then a power
cycle: the bridge is always scanning, so the scanner gains nothing from
remembering anyone, and an undirected advertisement is caught in well under a
second every time.

The SA1100 did the same during its own development for the same reason. It
had been connected from the desk for every HCI capture in this document.

**Rule for the bench:** if you connect to a scanner from anything other than
the bridge, clear its pairing memory before handing it back.

### What the write characteristic can do

On the SA1100 the write characteristic accepts bytes and does nothing. On the
C750 it is the engine's command channel, which makes several things possible
from the bridge that were not before. From NETUM's Android BLE SDK
(`Scanner.java`):

| | |
|---|---|
| `$RF#ST00` | never sleep (`$RF#ST02` = 1 min, `$RF#ST06` = 3 min) |
| `%BAT_VOL#` | battery level -- belongs in the health topic |
| `%SCANTM#n#` | soft trigger, n = 1-7 seconds -- a scan fired from the host |
| `$SW#VER` | firmware version |
| `%#NORMD` / `%#INVMD` | normal vs store-and-forward mode |

`%BAT_VOL#` is sent on connect when the last reading is more than ten minutes
old, and every five minutes during a long session. The reply comes back on the
notify characteristic as `BAT_VOL=3.82V 61%` -- in the same stream as
barcodes, which is why it is filtered by prefix before the scan path sees it.
It reaches the health topic as `battery_pct`.

**Every query costs a beep.** The scanner treats its own reply as a scan and
plays the good-read tone for it, so a query on every connect made each wake
from idle sound like the scanner pairing twice. That is why the ten-minute
floor exists: a battery does not change between one trigger pull and the
next, and the operator should hear one beep per wake.

Idle sleep is left on deliberately. The scanner reattaches within a couple of
seconds of a trigger pull, which makes the one-minute sleep free battery
rather than an inconvenience, and every wake refreshes the battery reading
anyway.

### Settings from the setup page

The setup page's *Scanner settings* tile writes the setting barcodes below to
that command characteristic, so volume, pitch, vibration and sleep time can be
changed without scanning anything. Only this fixed list is accepted, one
command at a time with a pause, because the scanner beeps for each. It cannot
report the current values, so the page shows only what was sent since the
bridge started, and a change made while the scanner sleeps waits until it
links again. Untested on the device at the time of writing: the codes are the
manual's (v1.0.0, 2026-06-27), the transport is the one `%BAT_VOL#` already
uses.

| slot | values |
|---|---|
| volume | `$BUZZ#0` mute, `#1` loud, `#2` medium, `#3` quiet |
| pitch | `$BUZZ#4` high, `#5` low |
| vibration | `$MOTO#0` off, `#1` on (not every model has the motor) |
| sleep | `$RF#ST` + `02` 1 min, `06` 3 min, `10` 5 min, `20` 10 min, `60` 30 min, `<0` 1 h, `H0` 2 h, `00` never |

The manual lists **3 minutes** as the sleep default; the 1 minute mentioned
above is what this unit was measured doing earlier. Other codes from the manual
are on the setup page's Codes tab: `%%0AS` (stay awake while connected, a
toggle), `%%0H8` (trigger hold 8 s switches radio, a toggle), `%#IFSNO$CS`
(save your own defaults; `%#IFSNO$B` then restores them, and `%#IFSNO$CR` is
the real factory reset) and the stored-scan memory (`%AutoSav#On`, `%#TXMEM`,
`%#+TCNT`, `%#*NEW*`). Resets, un-pairing and interface changes are not offered
as buttons because the link drops while they run.

### Sources

The C750 manual (v20.1.2 PDF), decoded barcode by barcode. NETUM's Android
BLE SDK, whose `ServiceList.java` hardcodes the GATT layout and names the
two module types (BT825 on `0xFFF0`, BT246 on `0x18F0`; the latter turned
out to be their label printers). Feasycom's FSC-BT825 AT command reference.
And a live connection from the bench, which is where the handles, the MTU,
the terminator and the factory name came from -- the manual was wrong or
silent on all four.

