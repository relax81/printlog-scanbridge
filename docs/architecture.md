# How scanbridge is put together

The component split, the callback contract, and the partition table.

## Layout

Five components, none of which know about each other, and a `main/` that is
only wiring:

```
components/ble_scanner/   the SA1100 link: scan, connect, discover, subscribe,
                          reassemble notifications into whole barcodes
components/netlink/       WiFi station: pick an AP deliberately, stay on it, roam
components/uplink/        MQTT 5: publish scans, carry verdicts back, presence
components/updater/       OTA: download, check the SHA256 in flash, rollback
components/battery/       this board's own cell, read through the XIAO's divider
main/                     the LEDs, the policy joining the rest, one heartbeat
```

`ble_scanner` reports through callbacks rather than acting -- it does not drive
the LED, publish anything, or know MQTT exists. That is the whole point of the
split: the scanner link and what the application does about a scan change for
unrelated reasons. When the split landed, `main.c` went from 867 lines to
under 200 doing nothing but joining them.

Every component declares explicit `REQUIRES`. `main` does too, which is not the
default -- an ESP-IDF `main` implicitly depends on every component in the build,
and that hides what it actually uses.

**The callbacks run on the NimBLE host task.** That is a documented contract in
`ble_scanner.h`, not an accident: do not block in them and do not touch flash.
A scan handler that blocks stalls connection events, and on the single-core C5
it stalls the radio scheduler with them.

## Partitions

`partitions.csv` replaces the stock single-app table. The default gives the app
1 MB, and BLE plus WiFi already needs ~1 MB: it overflowed the moment WiFi
landed, at 96% full with nothing else added.

Two things bite here and neither announces itself:

- The default flash size is **2 MB**. On a bigger board that silently truncates
  the table, and `gen_esp32part.py` reports it as a bare `code=2` with no
  message. `CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y` is required on the C5.
- `nvs` keeps the stock offset and size on purpose. Moving it wipes the scanner
  bond on every repartition.

The 4 MB S3 bench board had no OTA slots. Dual OTA plus a flash-backed queue
did not fit on 4 MB alongside both radios. That was the brief's flash-budget
risk, arriving early, and it is the concrete reason the production target needs
the C5's 8 MB. The C5 table has two 3 MB OTA slots and a `storage` partition
reserved for the flash-backed queue; the comments in `partitions.csv` explain
the sizes.
