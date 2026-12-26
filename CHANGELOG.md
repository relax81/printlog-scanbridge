# Changelog

Newest first. The number in `VERSION` is the firmware version: new features raise the middle number, fixes the last one. Every change to the firmware raises it (CI checks this); documentation-only changes do not. The setup page shows the entries newer than the running version when an update is available.

## 1.7.0 - 2026-12-26

- Filametrics mode: fill an empty spool. Scan an empty spool, then a roll (or the roll first, then the spool): the roll is put on the spool in Filametrics (`PATCH /api/spools/{id}/swap-filament`). A spool that already has a roll is never changed (refused with a message). In a dry run nothing is written.
- An empty spool is recognised when it is scanned (one extra lookup): its own sound ("Empty spool read" under Settings, Sounds; default chime) and an orange LED while the bridge waits for the roll. Without a connection the ordinary roll sound plays.
- New switch "Fill empty spools" under Connection (default on). Off: a spool and a roll behave as before (the second replaces the first).

## 1.6.0 - 2026-12-24

- Use the scanner with a phone: the Overview has a new "Release for a phone" button (15 minutes, 1 hour, 4 hours or until taken back). The bridge disconnects the scanner and stops looking for it, so the phone can connect. It takes the scanner back when the time is up, on "Take back now", or after a restart. The Scanner card shows how long is left.
- The same from the scanner itself: new barcodes in the Codes tab (`SB-RELEASE-15`, `SB-RELEASE-60`, and `SB-RELEASE-HOLD` for no time limit). The bridge handles them itself and never sends them to MQTT or Filametrics, in either mode.
- Phone app handover over WiFi (no cloud, no MQTT): `/api/handover` with its own secret key, no page password. Settings → "Phone app" shows a pairing QR code and can make a new key. See [docs/handover.md](docs/handover.md).
- Every barcode in the Codes tab can be saved as a PNG image.

## 1.5.2 - 2026-12-24

- Filametrics mode: the API key is only kept (and used) while the setup page has a password. Saving a key without one is refused with a hint; removing the password needs the key removed first.
- After a wrong scan the violet "waiting for the place" light comes back for the time that is left.
- The Overview card and the Connection tab say clearly when bookings are stopped (key refused, free plan, or password missing).
- MQTT mode: the optional `reason` of a verdict is shown in the log next to "answer: rejected".

## 1.5.1 - 2026-12-24

- Codes tab: new group "Typing speed (dongle on a PC)" with the receiver levels (fast, medium, slow), the matching scanner levels and a code to read the current setting. Only for the 2.4 GHz dongle.

## 1.5.0 - 2026-12-24

- New optional mode: send scans straight to Filametrics instead of MQTT (either one, never both). Scan a roll or spool first, then a storage location or printer; the bridge moves the roll through the Filametrics API. Sounds and LED for every step (roll read, reminder, booked, wrong order, unusable code, time ran out, saved for later, refused), a configurable time window and an optional repeating reminder.
- Bookings are kept on the bridge, also across a power cut, and retried until Filametrics accepts them. Dry run mode (default) looks everything up but moves nothing. The API key is stored write-only and never shown again; writing needs the Filametrics Pro plan.
- Setup page: new "Connection" tab with a switch between MQTT and Filametrics API; the settings of the mode that is not active stay saved. The connection test moved there too.
- The scan log shows the whole scanned code (it was cut at 60 characters).

## 1.4.4 - 2026-12-24

- Update from the setup page: the progress bar no longer sticks at "sending" when the bridge restarts before it answers. The page now tells the steps apart (sending, checking and installing, restarting, done and which version runs), keeps the old firmware version in the tile while updating and reloads once the new version runs. The bridge also waits a moment so its reply gets out before it restarts.

## 1.4.3 - 2026-12-24

- TLS: support cross-signed certificate chains in the certificate bundle (fixes "No matching trusted root certificate found" for servers whose chain ends in a cross-signed certificate, such as api.myfilametrics.com). Certificate checking stays on.

## 1.4.2 - 2026-12-24

- The update on the Overview shows one progress bar over all steps: download, sending to the bridge, restart, with the note not to unplug the bridge until the page reloads.

## 1.4.1 - 2026-12-24

- Connection test: the result now includes the TLS and certificate messages of the run, and the test host can be changed (a control against another server). No change to scanning.

## 1.4.0 - 2026-12-24

- Overview: a connection test for the Filametrics API (measurement only). It reads `GET /api/usage/` once or twice and shows time (DNS, secure connection, first answer), free memory before, during and after, and whether the clock could be set. An API key is optional and is not stored. Nothing is booked. Firmware now includes TLS and the certificate bundle.

## 1.3.0 - 2026-12-24

- New default LED scheme (*Only when needed*): dark while the scanner sleeps, dim blue while it is connected, short red blink every few seconds when WiFi or the broker is down (was amber). Scan flash and the answer colours are unchanged.

## 1.2.0 - 2026-12-24

- An external WS2812B strip can have up to 60 LEDs (setting on the page); all show the same as the status LED.
- Verdicts can blink continuously: `"pulse":true` with `sustain` as the duration (0 = until the next scan) and an optional `period`. Existing verdicts behave as before.
- New documentation for driving the LED and the buzzer over MQTT.

## 1.1.1 - 2026-12-24

- The sound settings are a collapsible section.

## 1.1.0 - 2026-12-24

- Bluetooth signal strength of the scanner on the Overview (dBm, last value while it sleeps) and as `scanner_rssi` in the health topic.

## 1.0.0 - 2026-12-24

- Setup page with Overview, Log, Codes and Settings, English and German, light and dark.
- WiFi, MQTT, base topic, pins, LED and buzzer are set on the page, not in code.
- Scanner settings (volume, pitch, vibration, sleep) are sent to the NETUM C750 from the page; 36 setting barcodes can be scanned from the screen.
- Status LED modes (always on, only when needed, off) with brightness and a live preview.
- Sounds and melodies per event (ready, scanner connected, error, scan not delivered, WiFi lost, back online), custom RTTTL melody, buzzer maximum drive with a compare test.
- Firmware update from the setup page with one button, settings are kept, a bad update rolls back.
- Web flasher on GitHub Pages.
