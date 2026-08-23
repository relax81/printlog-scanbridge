# The ScanAvenger SA1100 over BLE

Recovered by enumeration and measurement. The vendor documents none of it: the
manual says BLE mode "requires custom software" and stops there.

Useful beyond this project. The `%%SpecCode` configuration dialect is shared
across rebrands of the same OEM firmware -- `juitnow/juit-alacrity-setup`
documents 274 of the same codes for an "Alacrity" scanner, and NETUM units
behave identically -- so the facts below likely apply to those too.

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

