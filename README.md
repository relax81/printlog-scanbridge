# scanbridge

BLE central firmware for an ESP32 that connects to a **ScanAvenger SA1100**
barcode scanner and prints scans to the serial console. Phase 1 of the
scan-bridge project: prove the link before building anything on it.

Bench target is an **ESP32-S3** (dual core, 4 MB flash). Production target is the
XIAO ESP32-C5; the BLE central code is identical there.

The scanner's GATT layout is undocumented by the vendor and was recovered by
enumeration — see `~/Projects/Scratch/sa1100/README.md` for that work and for a
scannable console of every configuration barcode in the manual.

## Status: link works, notifications do not

**Working, reproducibly:**

- Scan, filter on the advertised `0xFEEA`, connect
- LE **Legacy** pairing, Just Works, bonded and encrypted (`encrypted=1 bonded=1`)
- Full service and characteristic discovery
- ATT MTU 185 negotiated (182-byte payload)
- Service Changed CCCD subscribed (`0x0002` → handle 15)
- Data CCCD subscribed (`0x0001` → handle 43), verified by read-back
- Stable 20 ms connection interval, held for many minutes
- Clean reconnect after a scanner power cycle
- Automatic recovery from stale bonds (see below)
- WS2812 status LED

**Not working:** `BLE_GAP_EVENT_NOTIFY_RX` never fires. Not once, in any
configuration tried.

This is not a scanner fault. With the ESP32 parked in its bootloader, the same
scanner delivers scans to BlueZ on the same machine, minutes apart, repeatedly:

```
LINUX CONNECTED+BONDED -- SCAN NOW
RESULT: b'123123\r'
```

### What was ruled out

Every observable difference between the ESP32 and the working BlueZ link was
replicated, one at a time, and none of them fixed it:

| Suspected difference | Outcome |
|---|---|
| Link not encrypted / not bonded | Fixed — still no data |
| CCCD `0x0003` vs BlueZ's `0x0001` | Matched BlueZ — still no data |
| Only discovering `0xFEEA` vs BlueZ's full enumeration | Full sweep — still no data |
| Missing Service Changed subscription (handle 15 ← `0x0002`) | Added — still no data |
| Public own-address vs BlueZ's random | Switched to random — still no data |
| Another host holding the scanner's bond slot | Bond made exclusive — still no data |

The ATT and SMP traffic now matches the captured working session as closely as
HCI-level inspection can show.

### Next step

A **BLE sniffer** (nRF52840 dongle, Wireshark). Everything visible from either
endpoint has been checked; the remaining question is what is actually on the
air — specifically whether the scanner transmits anything at all on the ESP32's
link when the trigger is pulled. That single observation splits the problem in
half and neither host can answer it.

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

## Device facts

| | |
|---|---|
| Advertised name | `ScanAvengerBLE` |
| Advertised service | `0xFEEA` (16-bit, **not** a 128-bit custom UUID) |
| Notify characteristic | `0x2AA1`, value handle 42, CCCD 43 |
| Write characteristic | `0x2AA2`, value handle 47 (accepts writes, does nothing) |
| Pairing | LE **Legacy**, Just Works, bonding required |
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

## Build and run

```sh
. ~/Projects/Esp/esp-idf/export.sh
idf.py build
idf.py -p /dev/ttyACM0 flash
```

Serial notes for the S3's native USB (`/dev/ttyACM0`):

- **Only one reader at a time.** A second one silently gets nothing while the
  first consumes the bytes, which looks exactly like a dead device.
- Killing a `uv run` wrapper does **not** kill the child python holding the port.
  Check with `fuser /dev/ttyACM0` and kill the listed PIDs.
- Output written while no host had the port open is discarded. Open the port
  first, then pulse DTR/RTS to reset, or you miss the boot log.
