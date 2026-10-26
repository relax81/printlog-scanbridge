# Measurements

Taken on hardware, and several overturned an assumption that looked obvious.
Conditions unless stated: ESP32-S3 bench board, quiet home network at roughly
-50 dBm, a backend that does no work. A floor, not a forecast.

The method is recorded with each one, because re-deriving a number is cheap and
re-deriving how it was obtained is not.

## Verdict round trip

The full loop -- device, broker, backend, broker, device -- over 50 scans:

| p50 | p90 | max | mean |
|---|---|---|---|
| 161 ms | 286 ms | 377 ms | 179 ms |

**The variance is the finding, not the mean.** An 8x spread with nothing else
on the network, and p90 already brushing the brief's 200-500 ms budget before
any real backend work or a contended floor. That is what makes the two-tier
feedback model load-bearing rather than a nicety: feedback that is sometimes
50 ms and sometimes 380 ms reads as broken even when every single response is
inside budget.

### The C5 on 5 GHz is not meaningfully faster

Same loop, same broker, same backend, on the XIAO ESP32-C5 associated to a
5 GHz SSID (channel 153, -42 dBm, `drops=0 roams=0`), over 25 scans:

| | mean | n | band |
|---|---|---|---|
| ESP32-S3 | 179 ms | 50 | 2.4 GHz |
| XIAO ESP32-C5 + SA1100 | 161 ms | 25 | 5 GHz |
| **XIAO ESP32-C5 + NETUM C750** | **142 ms** | **25** | **5 GHz** |

161 ms is a 10% improvement on the mean, and it is *exactly* the S3's p50.
The C750 row landed a further 19 ms lower and should not be read as the
scanner being faster: the round trip runs from MQTT publish to verdict
receipt and BLE is not in that path, so the C750's 15 ms connection interval
cannot be the cause. Two 25-sample means 19 ms apart, on a network whose p90
sits near 286 ms, is the spread. What the C750 *does* change is the leg before
the bridge sees a byte -- its global-shutter decode is visibly quicker off a
screen or a creased label -- which the operator feels and this number cannot
see. For
a part with a faster core, a newer radio and an uncontended band, that is
close to nothing.

It also flatters the C5 twice over. The 25 scans were a burst -- seq 933-957
inside 11 seconds, about 2.3/s -- so `netlink_boost()` kept the radio awake
across nearly the whole run, which is the C5's best case rather than a typical
one. And 25 samples against 50 is a thin comparison for a distribution whose
whole character is its spread.

**This is the first real evidence on Phase 0 question 6**, and it points the
way the pessimistic reading did: the C5's advantage for *this* workload is
small even with 5 GHz actually in hand, which is what the coexistence argument
predicted. One RF front end still time-shares between WiFi and BLE regardless
of band, and ~178 of the S3's 179 ms was never in-band interference to begin
with -- it was the device's own network path. A quieter band does not shorten
that path.

Not yet closed, because this is a mean and *the variance is the finding*. The
device reports a running average and nothing else, so p50/p90/max on the C5 are
unmeasured. Adding min/max to the health payload is the next step.

**Method note.** Taken over MQTT, not the console: `scanbridge/<id>/health`
carries `verdicts` and `verdict_avg_ms` every 20 s. The console was unavailable
for the whole of this session -- esp-idf#18996, see the C5 notes in [serial.md](serial.md)
-- which is what prompted putting health on the network, and is the argument
for having done it. The console is recoverable by resetting the board by hand,
but a measurement that depends on nobody having reset it the wrong way is not
one worth relying on.

**It is not the transport and not the broker.** Measured separately, the broker
forwards in **0.6 ms** and the entire backend leg is **1.4 ms**. So ~178 of
those 179 ms are the ESP32's own network path and its share of the radio, which
settles the CoAP-versus-MQTT question empirically: any protocol would inherit
99% of it.

Two assumptions this killed, both mine:

- **Power save is not the cause.** Modem sleep buffers downlink traffic until
  the next DTIM beacon, which is a tidy explanation for a delayed *reply*.
  Turning it off entirely produced a statistically identical distribution
  (mean 191 ms over 51 scans, versus 185 ms with it on). Modem sleep is
  therefore free here and stays on as the default, on evidence rather than as
  a compromise.
- **40 ms of the original measurement was the test harness.** Publishing a
  verdict at QoS 1 from inside a paho `on_message` callback costs a flat
  ~41 ms against ~1 ms at QoS 0 -- unchanged by `TCP_NODELAY`, subscription
  QoS, or loop model. Verdicts now publish at QoS 0, which is correct on its
  own terms: a redelivered verdict is a *stale* verdict.

## Choosing an AP, and why the driver's own answer was not good enough

The obvious configuration is `WIFI_ALL_CHANNEL_SCAN` plus
`WIFI_CONNECT_AP_BY_SIGNAL`, which is what every example does. On this network
it picked the strongest AP **about half the time** — measured over repeated
boots, with BLE running and with BLE stopped, so it is not a coexistence
artefact. The rest of the time it settled on an AP at −73 dBm with a −52 dBm one
available, and then dropped it on a beacon timeout within the minute.

That matters more than it sounds. The bad association is not a failed join that
retries; it is a *successful* join to a link that then misbehaves, so it
presents as intermittent packet loss rather than as a connection problem.

So the firmware scans and picks the BSSID itself, logging every candidate:

```
scanbridge.wifi:   candidate a4:2b:8c:00:11:01 ch=11 rssi=-53
scanbridge.wifi:   candidate a4:2b:8c:00:22:02 ch= 1 rssi=-73
scanbridge.wifi:   candidate a4:2b:8c:00:33:03 ch= 6 rssi=-73
scanbridge.wifi:   candidate a4:2b:8c:00:44:04 ch= 1 rssi=-77
scanbridge.wifi: joining a4:2b:8c:00:11:01 ch=11 rssi=-53
```

Deterministic across every boot since, and — more useful — a bad association is
now diagnosable after the fact instead of being a mystery.

## The AP rejects the first attempt, every time

Once pinned to a BSSID, the first `esp_wifi_connect()` fails with
`WIFI_REASON_AUTH_FAIL` after about 10 ms, and the second succeeds. Every boot,
with BLE running or stopped. That is band steering: a dual-band AP declining a
client it would rather see on 5 GHz, which this radio cannot reach.

Treating that as a failure cost a rescan and a backoff for something the AP was
always going to allow on the next knock — 21 s to an IP instead of 9. The join
now simply knocks again.

The retry policy is **reason-aware**, because the two failure modes cost wildly
different amounts:

| Failure | Cost per attempt | Policy |
|---|---|---|
| AP rejected us (`AUTH_FAIL` and friends) | ~10 ms | re-knock, up to 4 times |
| AP did not answer (`NO_AP_FOUND`) | ~4.8 s (driver probe timeout) | give up immediately, rescan |

Without that split, a stale cached AP burned 20 s in re-knocks to learn what the
first attempt had already established.

## Remembering the AP

A full scan is ~8.5 s of continuous receive before the station has even tried to
associate — the single largest block of radio-on time in the join, and on a LiPo
the one worth removing. A bridge sits in one place, so the last AP is almost
always still right. It is cached in NVS and tried first, with the scan as
fallback.

| Path | Time to IP |
|---|---|
| Driver's own AP selection | 5–21 s, wrong AP ~50% of the time |
| Explicit scan and select | 10.2 s, always the strongest |
| Remembered AP (the common case) | **1.7 s**, no scan at all |

Recovery from a stale cache was tested by corrupting the stored BSSID: one
failed attempt (~5 s), then a rescan, then a correct join at ~17 s.

## Power

At rest the station uses `WIFI_PS_MIN_MODEM`, parking the radio between DTIM
beacons. `wifi_boost()` lifts it to `WIFI_PS_NONE` for
`CONFIG_SCANBRIDGE_WIFI_BOOST_MS` (4 s), and is called the instant a barcode arrives —
before the scan is even logged — so the radio is already awake when the verdict
comes back rather than waking up to receive it.

Measured RTT from a wired host on the same subnet:

| Power save | BLE | avg | max | loss |
|---|---|---|---|---|
| `MIN_MODEM` | disconnected | 561 ms | 2231 ms | 32.5% |
| `MIN_MODEM` | connected | 63 ms | 112 ms | 0% |
| `NONE` | connected | 26 ms | 74 ms | 0% |
| `NONE` | disconnected | 3.1 ms | 13.4 ms | 0% |

The first row is the one that looks alarming and matters least: with BLE down
there is nothing to send. The useful comparison is the middle two — **an active
BLE link already keeps the radio awake enough that modem sleep costs about 37 ms
of extra latency, not half a second**, because coexistence is servicing the BLE
connection every 20 ms regardless. Both sit well inside the brief's 200–500 ms
verdict budget.

That also means `wifi_boost()` is a smaller win than it looks on paper. It is
kept because it costs almost nothing and the margin is free, not because the
firmware would miss its latency budget without it.

**Not yet measured: actual current draw.** Everything above is latency, which is
a proxy at best. Sizing a battery needs a meter on the supply rail — and the
bench board is USB-powered, so this has to wait for the C5 on its LiPo. The two
open questions for that session are whether `esp_pm` DFS is worth enabling
(`CONFIG_PM_ENABLE` plus `CONFIG_ESP_COEX_POWER_MANAGEMENT`) and whether
automatic light sleep is survivable with both radios up.

**BLE power is not ours to tune.** The scanner requests a 20 ms connection
interval with zero slave latency and holds it; asking for 30–50 ms is refused.
So BLE's share of the radio is fixed by the peripheral, which also caps how much
coexistence can be improved from this end.

## Coexistence

Both radios share one front end and time-slice it 50/50 while connected. The
measured cost, with power save off in both cases so only BLE varies: WiFi RTT
goes from 3.1 ms average / 13.4 ms max to **26.1 ms average / 74.0 ms max, with
zero packet loss** — roughly three BLE connection intervals of worst case, which
is what time-division at 20 ms predicts. No BLE scans were lost during sustained
WiFi load.

Espressif's guidance is to run the WiFi stack and the Bluetooth controller and
host on **different CPUs**. The S3 can; the C5 is single-core and cannot. That
reads like a mark against the C5, and it was on the risk list until it was
measured — at which point it turned out not to matter.

Both configurations, 900 pings each under load with the BLE link up:

| WiFi task | mean | p50 | p90 | p99 |
|---|---|---|---|---|
| core 0 (with BT) | 43.2 ms | 39.1 ms | 95.6 ms | 119 ms |
| core 1 (separate) | 43.3 ms | 39.7 ms | 95.4 ms | 115 ms |

Indistinguishable. The bottleneck is the shared RF front end, not CPU
contention: one BLE connection event every 20 ms plus a trickle of MQTT leaves
both cores close to idle. Espressif's advice is aimed at throughput cases such
as A2DP streaming, not at a workload this light.

Two consequences. **The C5's single core costs nothing for this workload** —
strike it off the risk list. And since all three stacks default to core 0
anyway, every measurement in this project has effectively been a single-core
measurement, which makes the bench a better predictor of C5 behaviour than it
looked. It is pinned to core 0 explicitly now to keep it that way.

Worth noting how nearly this went the other way: the first sample of each
configuration showed a 300–400 ms outlier and a single pair of runs appeared to
show the tail halving. It was noise. Percentiles over 900 samples say
otherwise, and `max` should not be trusted as a statistic here.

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

**3. Encryption / bonding — answered.** The scanner pairs **LE Legacy, Just
Works** and rejects Secure Connections outright; confirmed from its own SMP
Pairing Response in an HCI capture. It does **not** require bonding: with
`SCANBRIDGE_BOND 0` and a wiped NVS, an unbonded plaintext link subscribes and
receives scans normally. Bonding is kept as a deliberate trade-off, not a
requirement — see above.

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

**7. HID escape hatch — closed.** `%%SpecCodeAA` puts the scanner back into HID
mode from anywhere, so there is a way out if BLE mode leaves it speaking
something the bench does not. Locate it *before* scanning `%%SpecCodeAC`.

## Stack sizes are measured

ESP-IDF reports stack high-water marks in **bytes**, unlike stock FreeRTOS
which reports words. Read them as words and every task looks four times
healthier than it is.

Measured under load (scans arriving while WiFi and MQTT are working), worst
case free stack:

| task | before | after | size | headroom |
|---|---|---|---|---|
| `Tmr Svc` | 440 B | 1384 B | 2048 | 68% |
| `heartbeat` | — | 1532 B | 3072 | 50% |
| `nimble_host` | 1236 B | 1724 B | 4096 | 42% |
| `mqtt_pub` | 1072 B | 2096 B | 5120 | 41% |
| `wifi_join` | 2516 B | 2516 B | 4096 | 61% |

Three changes got there, and only one of them was "make the stack bigger":

- **The heartbeat moved off the FreeRTOS timer service task onto its own.** It
  was the deepest thing on a task shared with every other component that
  queues timer work — 21% headroom — because it formats a double, calls
  `esp_wifi_sta_get_ap_info()`, and calls `ble_gap_conn_find()`, which takes
  the NimBLE host mutex. Reaching into three subsystems from a shared task is
  how you get a stack overflow nobody can attribute.
- **The notification path stopped using a bounce buffer.** It flattened each
  notification into a 512-byte stack local and then copied that into the
  reassembly buffer — an eighth of the NimBLE host task's budget for a copy
  that bought nothing. It now flattens straight into place; only the
  terminator needs to be known first, and that is one byte via
  `os_mbuf_copydata()`.
- `mqtt_pub` grew to 5120, because `payload[768]` and `escaped[512]` are
  genuinely locals there and `next_seq()` descends into an NVS commit.

Worth keeping 25–30% margin rather than trimming to fit: the only detector
configured is `CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY`, which reports at
the next context switch — well after the corruption.

