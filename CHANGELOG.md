# Changelog

Newest first. The number in `VERSION` is the firmware version: new features raise the middle number, fixes the last one. Every change to the firmware raises it (CI checks this); documentation-only changes do not. The setup page shows the entries newer than the running version when an update is available.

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
