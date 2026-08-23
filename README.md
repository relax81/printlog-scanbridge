# scanbridge

BLE central firmware for an ESP32 that connects to a **ScanAvenger SA1100**
barcode scanner and prints scans to the serial console. Phase 1 of the
scan-bridge project: prove the link before building anything on it.

Bench target is an **ESP32-S3** (dual core, 4 MB flash). Production target is the
XIAO ESP32-C5; the BLE central code is identical there.

The scanner's GATT layout is undocumented by the vendor and was recovered by
enumeration — see `~/Projects/Scratch/sa1100/README.md` for that work and for a
scannable console of every configuration barcode in the manual.

## Status: working

Scans arrive and print:

```
I (12340) scanbridge: SCAN #1 (6 bytes): 123123
I (36060) scanbridge: SCAN #3 (12 bytes): GOOD JOB!!!!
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

### Caveat on the other fixes

Several changes were made while hunting this, and only some are known to be
required. `ble_store_config_init()` is definitely necessary — without it
bonding cannot work at all. Whether bonding itself, the Service Changed
subscription, the notify-only CCCD value, or the random own-address are
strictly required has **not** been retested on a working IDF. They match what
BlueZ does, so they are kept, but do not treat them as proven necessary.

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

**3. Encryption / bonding — partly answered.** The scanner pairs **LE Legacy,
Just Works** and rejects Secure Connections outright; confirmed from its own SMP
Pairing Response in an HCI capture. Whether it *requires* bonding before sending
data is still untested — see the caveat above.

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

**7. HID escape hatch — closed.** `%%SpecCodeAA`. Every configuration barcode in
the manual is decoded and renderable on demand; see the sa1100 project.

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
- **`esp_coex_preference_set()` is deprecated**; use `esp_coex_status_bit_set()`
  / `esp_coex_status_bit_clear()`.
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
. ~/Projects/Esp/esp-idf-v6.0.2/export.sh     # NOT the shared ~/Projects/Esp/esp-idf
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
