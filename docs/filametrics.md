# Filametrics mode

Contents: [Switching](#switching) · [Scan flow](#scan-flow) · [Labels](#labels) · [Sounds and LED](#sounds-and-led) · [Queue](#queue) · [API key](#api-key) · [Limits](#limits)

## Switching

[![Connection tab, Filametrics mode](images/verbindung-filametrics-dark.png)](images/verbindung-filametrics-dark.png)

The same tab in MQTT mode: [screenshot](images/verbindung-mqtt-dark.png). The Overview then shows a Filametrics tile instead of the MQTT one: [screenshot](images/uebersicht-filametrics-dark.png).

Setup page, tab **Connection**: choose MQTT or Filametrics API. Either one, never both. The settings of the inactive mode stay saved. Saving restarts the bridge.

## Scan flow

1. Scan a roll or a refillable spool. The bridge waits for the place (default 30 s, 5 to 300 s).
2. Scan a storage location or printer. The roll is moved (`PATCH /api/filaments/{id}`, `location_id`). Second confirmation sound when it went through.

**Filling an empty spool:** scan the empty spool, then a roll (or the roll first, then the spool), within the same time window. The roll is put on the spool (`PATCH /api/spools/{id}/swap-filament` with `new_filament_id`). A spool that already has a roll is refused (`the spool already has a roll`), never overwritten. The empty spool is recognised on its own scan (one lookup): own sound "Empty spool read" and an orange LED. Dry run writes nothing. Switch **Fill empty spools** on the Connection tab (default on); off = a second roll or spool replaces the first as before. The booking waits in the same queue and survives a power cut.

Errors: a place before a roll, a printer whose slots are all taken (Filametrics refuses it itself; the log shows `refused: Printer has no available slots for filaments` and the error sound plays), a second roll while one is held (replaces the first, or error sound if that is switched off), an unusable code, a place that does not follow in time (expired sound). An optional reminder beep repeats while the bridge waits.

## Labels

Roll, location and printer labels (`.../qrcodes/<uuid>`) do not say what they are: the bridge asks `GET /api/qr-codes/<uuid>` once and remembers the answer (32 labels, survives restarts). Refillable spool labels (`.../by-resource/spools/<uuid>`) are recognised directly; the spool's roll is looked up. An unknown label while offline gives the error sound.

## Sounds and LED

Every step has its own sound under Settings, Sounds (section Filametrics mode). LED: violet while waiting for the place, yellow while booking, green when done, orange when saved for later, red for problems.

## Queue

Up to 8 bookings are kept in flash and survive a power cut. Retries back off from 5 s to 5 min. Refused bookings (unknown item, full printer) are dropped with the reason in the log. A rejected key or the free plan parks the queue until fixed; the Overview card and the Connection tab then say "queue stopped". The Connection tab lists waiting bookings with retry and discard.

## API key

Stored on the bridge, write-only: never shown again. Certificates are always verified. A key is only kept while a page password is set (Settings): saving a key without one is refused, and removing the password needs the key removed first. A key found without a password is not used and the Overview shows "password needed". Writing needs the Pro plan. Start in dry run: everything is looked up, nothing is moved.

## Limits

One TLS connection at a time (about 25 KB RAM peak, 1 to 3 s per call, see [measurements](measurements.md)). Rate limits of the plan apply (Pro 600/min).
