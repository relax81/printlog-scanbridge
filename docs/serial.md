# Serial notes

Flashing the XIAO ESP32-C5 over its USB-Serial/JTAG port, and the S3's native USB habits.

The main board of this project is the ESP32-S3-DevKitC-1 (N16R8). Use its lower **COM** port: it is served by a USB-serial chip, so none of the C5 trouble below applies to it, and `idf.py flash` or the web flasher work. The C5 notes remain for anyone using that board.

## Flashing the C5, and why the console goes quiet

Two separate USB-Serial/JTAG problems bite here. Both are the peripheral's,
not this firmware's, and the workflow below exists to route around them.

**A core reset does not re-sample the boot straps.** The USB-Serial/JTAG
peripheral can only trigger a core reset, so once the board is in download
mode, GPIO28 stays *sampled* low even after BOOT is physically released, and
every `Hard resetting via RTS pin...` drops it straight back into download
mode. `--after watchdog-reset` does re-sample them; `idf.py flash` uses
neither flag and so cannot be used on this board as it stands.

**A reset issued *through* the USJ can kill the peripheral.** This is
[esp-idf#18996](https://github.com/espressif/esp-idf/issues/18996), reported
on the S3 and reproduced here on a C5 rev v1.0 with IDF v6.0.2. The
peripheral dies at the bootloader-to-application handoff: the application
boots and runs perfectly -- WiFi associates, MQTT connects, scans publish --
while the console is dead in both directions and the device stays enumerated.
Host writes time out, so `esptool` cannot even get back in. Only a physical
EN reset recovers it.

It is not intermittent here the way it is for the reporter. `--after
watchdog-reset` wedged the console on every boot; `--before default-reset`
against a *running* application is worse still, stopping the application and
wedging the peripheral without reaching download mode, which needs a
BOOT+RESET to undo. A physical RESET has never once failed.

So: reset the board by hand, and never ask esptool to do it.

```sh
# 1. hold BOOT, tap RESET, release BOOT   -- enters download mode
# 2. flash, and do not let esptool reset anything afterwards
esptool --port /dev/ttyACM0 --chip esp32c5 \
    --before no-reset --after no-reset \
    write-flash --flash-size 8MB \
    0x2000 build/bootloader/bootloader.bin \
    0x8000 build/partition_table/partition-table.bin \
    0x10000 build/scanbridge.bin
# 3. tap RESET                            -- runs the app, console alive
```

`--after watchdog-reset` saves the third step and costs the console. That is
a fair trade when flashing a device that reports over MQTT anyway, and a bad
one when debugging.

The reporter also has a software workaround -- a watchdog task that notices
stalled TX delivery and re-attaches the peripheral, recovering in about six
seconds without anyone touching the board. Not implemented here. Worth it if
the console ever becomes load-bearing again; health moved onto MQTT partly
so that it would not.

## The S3's native USB

The S3's native USB (`/dev/ttyACM0`) has three habits worth knowing:

- **Only one reader at a time.** A second gets nothing while the first consumes
  the bytes, which looks exactly like a dead device.
- Killing a `uv run` wrapper does **not** kill the child holding the port.
  Check with `fuser /dev/ttyACM0`.
- Output written while no host had the port open is discarded: open the port
  first, then pulse DTR/RTS, or you lose the boot log.
