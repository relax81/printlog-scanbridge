# Updates

Why an over-the-air update cannot leave a device that answers nothing. The [README](../README.md#updates) has the command.

## What a run looks like

```
image  build/scanbridge.bin  1.47 MB
sha256 4c8f2b...
device scanbridge-a1b2c3  (running 112a6a4)
serving http://192.0.2.5:41337/scanbridge.bin
  ota=12%
  ota=87%
  ota=idle

back up: d72961f  (was 112a6a4)
```

## From the setup page

The Overview shows *Update: up to date* or *new version abc1234* (it compares
the running build with the project's GitHub Pages, so the browser needs
internet, the bridge does not). *Update now* makes the browser download
`firmware/<chip>-ota.bin` from Pages and post it to the bridge (`/api/update`),
which writes it to the idle slot. The bridge needs no TLS and no internet.
The same rules apply as for the other update path: the setup page password
and same-origin check, a refusal of anything that is not scanbridge firmware
for this chip, the scan queue is drained before the restart, and the new image
only stays if it reaches the broker. Settings are kept (the update does not
touch the settings partition). The version is the number in `VERSION`
(`v1.2.3`; new features raise the middle number, fixes the last one),
and the page lists what is new from `CHANGELOG.md`. Documentation-only changes
do not raise it, so they never show up as an update. CI refuses a pull request
that changes the firmware without raising `VERSION`, and creates a GitHub
release with the images for each new version.

The first build that has this button must be flashed once through the
[web flasher](https://relax81.github.io/printlog-scanbridge/) (without
*Erase*); after that it works from the page.

## A bad update undoes itself

Two things have to be true before the device keeps a new image, and neither is
"it booted".

The SHA256 is checked against **what landed in flash**, not what was sent, and
before the slot is made bootable. A truncated download, a proxy serving
something else, or a write that did not stick all fail the same way: the update
is refused and the running image is untouched.

Then rollback. The bootloader keeps the previous image until the new one
confirms itself, and that confirmation is deliberately **gated on reaching the
broker** rather than on reaching `app_main`. An image that boots, joins WiFi,
and cannot reach the broker is a device that answers nothing -- which is the
exact failure this whole design exists to prevent -- so it never confirms, and
the next reboot reverts it. Nobody has to visit the device.

The reboot also waits for the scan queue to drain, up to 15 s. The queue is in
RAM and every scan in it is owed an answer; an update is never worth an
unanswered item. The wait is bounded, because a wedged uplink would otherwise
mean a device that can never be updated again.

`scanbridge/<id>/config` is not authenticated, like everything else here.
Anyone on the LAN can ask the device to install firmware from a URL they
choose. That is a bigger hole than forging a scan and it closes the same way,
with the brief's provisioning flow -- **do not put this on a floor as it
stands.**
