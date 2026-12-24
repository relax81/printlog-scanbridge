# Building, updating and tools

## Install and build

### Requirements

ESP-IDF v6.0.2 or newer.

Not a preference. On a development snapshot everything works right up to the
point where data should arrive, and then silently never does: NimBLE never
delivers a notification while connect, pair, discover, MTU and CCCD read-back
all look perfect from both ends. **Check `idf.py --version` before debugging
anything else.**

### Build and flash

```sh
. ~/Projects/Esp/esp-idf-v6.0.2/export.sh
idf.py build
```

On the ESP32-S3 `idf.py flash` works over the COM port. On the XIAO C5 it cannot
be used: its USB-Serial/JTAG port drops back into download mode or wedges the
console on the resets it issues. Flash that board once with `esptool` and a
hand reset, as in [docs/serial.md](serial.md). After the first flash,
[updates go over the air](#updates), or use the
[web flasher](setup-page.md) again, which keeps your settings.


## Updates

Serial flashing this board needs someone standing at it holding two buttons
(see [docs/serial.md](serial.md)), which does not scale past one device on
one bench. So firmware goes over the air:

```sh
./tools/scanbridge-update build/scanbridge.bin
```

It serves the image over HTTP from this machine, publishes the URL and its
SHA256 to `scanbridge/<id>/config`, and watches until the device comes back.

The request is a plain JSON command, so nothing stops you sending it by hand:

```json
{"cmd":"ota","url":"http://desk.lan:8080/scanbridge.bin","sha256":"4c8f2b..."}
```

The SHA256 is checked against what landed in flash, and a new image only stays
once it has reached the broker; [docs/updates.md](updates.md) shows a
run and explains the rollback. `scanbridge/<id>/config` is not authenticated: **do not put this
on a floor as it stands.**


## How it works

Five components that do not know about each other (the BLE link, WiFi, MQTT,
OTA and the board's battery) and a `main/` that only joins them. The BLE
callbacks run on the NimBLE host task, so a handler must not block or touch
flash. [docs/architecture.md](architecture.md) has the layout and the
partition table.


## Development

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
the shebang fetches through `uv`: there is nothing to install.

`tools/scanbridge-verdict` is a stand-in backend, so the accept/reject path and
its timing can be exercised without one. It answers every scan using the
Response Topic and Correlation Data the device nominated.

```sh
./tools/scanbridge-verdict                      # accept everything
./tools/scanbridge-verdict --reject-prefix BAD  # reject codes starting BAD
./tools/scanbridge-verdict --delay-ms 250       # simulate a slow backend
```

The rejection rule is deliberately trivial. The point is the timing and the
round trip, not the business logic.

## Versions

`VERSION` holds the firmware version (`1.0.0`). Any change to the firmware
(`main/`, `components/`, `CMakeLists.txt`, `partitions.csv`, `sdkconfig.defaults*`)
raises it and adds an entry at the top of `CHANGELOG.md`; CI fails otherwise.
New features raise the middle number, fixes the last one. On master, CI builds
the web flasher with the number, writes it and the change list into
`manifest.json`, and creates the GitHub release `vX.Y.Z` once.
