# Handing the scanner to a phone

- [What it does](#what-it-does)
- [On the bridge: button and barcodes](#on-the-bridge-button-and-barcodes)
- [For apps: the handover API](#for-apps-the-handover-api)
- [Pairing code](#pairing-code)
- [Security](#security)

## What it does

The scanner talks to one device at a time. The bridge reconnects the moment the link drops, so simply disconnecting does not free it. The bridge can therefore *release* the scanner: it disconnects, stops looking for it, and lets a phone connect. It takes the scanner back when the release ends. Nothing is saved: after a restart the bridge searches again.

## On the bridge: button and barcodes

- Setup page, Overview, Scanner card: pick a time (15 min, 1 h, 4 h or *until taken back*) and press **Release for a phone**. **Take back now** ends it.
- Or scan a barcode from the Codes tab, group "Use the scanner with a phone": `SB-RELEASE-15`, `SB-RELEASE-60` (the bridge comes back after that time) or `SB-RELEASE-HOLD` (stays away until taken back). The bridge handles these codes itself; they are never sent to MQTT or Filametrics. **Save image** stores any code as a PNG to print or keep on the phone.

## For apps: the handover API

Plain HTTP on port 80, no page password. Every request carries `Authorization: Bearer <key>` (see [Pairing code](#pairing-code)). Android apps must allow cleartext HTTP for the bridge address.

`GET /api/handover` reads the state without changing anything. `POST /api/handover` with `Content-Type: application/json`:

| Body | Effect |
|---|---|
| `{"action":"release","client":"<id>","lease":true}` | Release; this client holds a lease and must send `keepalive` at least every 150 s. `client` is a fixed random id per device (letters, digits, `-`, `_`, up to 24). Several devices can hold leases; the bridge searches again when none is left. |
| `{"action":"release"}` | Release with no lease: stays released until someone sends `take`. |
| `{"action":"keepalive","client":"<id>"}` | Extends that client's lease. If the lease no longer exists (ended by hand, expired, bridge restarted) the answer is `409 no_lease` and nothing is revived: the app decides. A changed `boot` value tells a restart apart. |
| `{"action":"take","client":"<id>"}` | Ends only that client's lease. The bridge searches again when no lease and no manual hold is left. |
| `{"action":"take"}` | Takes the scanner back for good: clears every lease and hold, also the button's. |

Answer (200, also for GET): `{"ok":true,"v":1,"id":"scanbridge-xxxxxx","state":"connected|connecting|releasing|released","by":"none|app|button|barcode","lease_left_s":-1,"battery":-1,"boot":123456}`

- `releasing` = release accepted but the link is still going down (the answer to `release` waits at most 1.5 s). `connecting` = the bridge is searching.
- `lease_left_s`: the calling client's lease, -1 for none. `battery`: -1 unknown. `boot`: changes at every restart.
- Errors: `401 bad_key`, `400 bad_request` (unknown action, missing client with `lease`/`keepalive`, bad JSON), `409 no_lease`, `429 too_many_attempts` (10 wrong keys in a row lock the endpoint for 60 s).

## Pairing code

Setup page, Settings, **Phone app**: *Show pairing code* displays a QR code with

`scanbridge://pair?v=1&id=<id>&host=<name>&ip=<ip>&port=80&key=<key>`

`ip` is the address to try first, `host` the name the bridge registers at the router (no mDNS). A fixed address (DHCP reservation in the router) is the most robust. **Make a new key** invalidates the old one at once; every phone must scan again.

## Security

The traffic is plain HTTP, so the key can be read by anyone on the WiFi. The key can only release and take back the scanner: it cannot read or change settings, WiFi or API keys. The worst case is someone on your WiFi disconnecting your scanner.
