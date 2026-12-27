# Networking

WiFi exists to serve the gauge, never to delay it. `net_svc` starts **last** and runs on core
0; nothing in the display path waits on it. See [architecture.md](architecture.md).

> **Verification status (2026-09-14, on hardware, gauge joined to a home network):**
>
> - Provisioning from a phone via the setup page, including a failed attempt that correctly fell
>   back to the setup network without saving anything.
> - Credentials persist across reboots and OTA updates.
> - `ai-gauge-91e8.local` resolves from a Windows PC.
> - 17 endpoint checks pass: status, gauge list, config get, 404 for unknown, malformed upload
>   rejected with the live config intact, valid upload reloaded live, create, delete, path
>   traversal rejected, malformed telemetry ignored, garbage OTA image rejected without a reboot.
> - Telemetry drives the needle: a 58.6Hz feed rendered every datagram.
> - OTA of a real 1.58MB image over WiFi in ~15s; the bootloader's OTA data then records ota_1 as
>   VALID, and it stayed booted there across two further reboots.
>
> - Boot-time rollback: an image that passed upload validation, booted, and aborted before
>   confirming itself was marked ABORTED by the bootloader, which then booted the previous image.
>   The gauge was back on the network about 5s later.
> - Late-crash rollback: an image that built its UI, joined WiFi, then crashed 3s later (before
>   its 15s confirmation) was marked ABORTED and the previous image booted and re-confirmed.

## Provisioning

1. On boot, credentials are read from NVS (namespace `net_svc`).
2. If present, connect as a station. Retry with exponential backoff (2s up to 30s),
   indefinitely, in the background.
3. If absent, start an **open** SoftAP named **`ai-gauge-setup`**. Join it and browse to
   **`http://192.168.4.1`** for a form that takes the network name and password.
4. New credentials are saved to NVS **only after they connect**. If they fail, the setup
   network comes back and any previously working credentials are left untouched, so a typo
   cannot lock the device out.

This is a plain setup page at a fixed address, not a captive portal: phones will not pop it up
automatically. A DNS-redirecting captive portal is an open item.

The settings page shows the current state: connected network and address, setup mode with
instructions, or connecting. Its **Reset network** button (tap, then tap again within 4s to
confirm) forgets the stored credentials and brings the setup network straight back up, with no
reboot.

## Hostname and mDNS

The device advertises as **`ai-gauge-XXXX.local`**, where `XXXX` is the last four hex digits
of its WiFi MAC. The suffix means two gauges on one network cannot collide. The exact name
is shown on the settings page and in `GET /api/status`. An `_http._tcp` service record is
advertised on port 80.

## HTTP API

Served on port 80, at most four concurrent connections.

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/` | Management page, or the setup form while in setup mode |
| `GET` | `/api/status` | Firmware and IDF version, uptime, WiFi state, free and lowest internal heap, lowest free HTTP-server stack, the face on screen (`active_gauge`, empty for the built-in face), the panel's brightness as last set (`panel`, percent; `-1` before it is first set), storage state |
| `GET` | `/api/gauges` | `{"gauges":["boost","egt"],"max":12}` |
| `GET` | `/api/config/<id>` | Parses the stored config and returns a summary: channel, unit, range, warning count |
| `GET` | `/api/config/<id>.xml` | The stored XML exactly as written, for loading back into the face editor |
| `PUT` | `/api/config/<id>` | Upload gauge XML (body is the XML, max 16KB) |
| `DELETE` | `/api/config/<id>` | Remove a gauge config |
| `OPTIONS` | `/api/config/<id>` | CORS preflight, answered for loopback origins only (below) |
| `POST` | `/api/wifi` | Form-encoded `ssid` and `password`; used by the setup page |
| `POST` | `/api/ota` | Raw application image as the body, `application/octet-stream` with a `Content-Length`; see [OTA](#ota) |
| `GET` | `/api/sensors` | Sensor board state: per-input raw ADC code, pin voltage, reads/s and count; channel values; MAP volts at the connector (`map_v`), the reference boost is taken against (`zero_kpa`) and where it came from (`zero_src`: `display` for the beacon's `baro`, `auto`, `stored`); faults; EGT samples the plausibility gate held or refused since startup (`egt_rejected`); last I2C bus scan |
| `POST` | `/api/sensors/map-trim` | Form-encoded `scale` and `offset` (kPa): MAP reads `scale × MAP + offset` from now on, saved; only the MAP line and zero change. See [Trimming MAP](#the-obd-display-link) |
| `GET` | `/api/settings` | Every setting on the gauge's settings pages, one flat JSON object; see [Settings](#settings) |
| `POST` | `/api/settings` | Form-encoded, any subset of the same fields; all are checked before any changes, then applied and saved. See [Settings](#settings) |
| `POST` | `/api/restart` | Restart, as System's *Restart* (`202`, then restarts) |
| `GET` | `/api/update` | `{"state","running","latest","target","progress","message","repo"}`, see [Updates from GitHub](#updates-from-github); also follows a push to `/api/ota` |
| `POST` | `/api/update/check` | Look for a newer release now (`202`; `409` with no connection or while busy) |
| `POST` | `/api/update/install` | Install the release a check found (`202`; `409` if there is none) |
| `GET` | `/api/screenshot` | The screen as a 466×466 RGB565 BMP, see [Remote control](#remote-control) |
| `POST` | `/api/input` | Play a tap, long press or swipe (JSON body), see [Remote control](#remote-control) |
| `GET` | `/editor/` | The face editor, built into the firmware image |

`GET /api/config/<id>` returns a parsed summary; add `.xml` for the file itself. The file is
returned even if it no longer parses, so it can be fixed.

### Settings

`GET /api/settings` returns every setting the gauge's own settings pages hold, so the OBD Display
can show and change them ([ADR 0021](adr/0021-settings-over-http.md)). `POST /api/settings` takes
the same names, form-encoded, any subset of them. Every field is checked before anything changes:
a bad one is refused with `422` and `{"error":"<field>: ..."}`, and nothing is applied. Otherwise
the reply is `{"ok":true,"message":"Saved"}`, the changes show at once (as a tap on the gauge's
page would) and are saved. An open settings page on the gauge closes back to the settings home,
since its controls would show the old values. Code: `firmware/main/settings_api.c`.

| Field | Values | Gauge page |
|---|---|---|
| `brightness` | 10-100 (%); the day level while `dim_source` is `car` | Home arc |
| `rotation` | `"0"`, `"90"`, `"180"`, `"270"` | Display |
| `fps_cap` | `"30"`, `"45"`, `"60"`, `"off"` | Display |
| `pixel_shift` | `"off"`, `"1m"`, `"3m"`, `"10m"` | Display |
| `engine_off_screen` | bool | Display |
| `dim_source` | `"off"`, `"display"`, `"car"` | Display |
| `dim_level_dark`, `dim_level_bright` | 10-100 (%) | Car dimmer |
| `dim_read_dark`, `dim_read_bright` | 0-100 (%, 0.1 steps) | Car dimmer |
| `pressure_decimals` | `"auto"`, `"0"`, `"1"`, `"2"` | Faces |
| `temp_step` | `"1"`, `"10"` | Faces |
| `show_peak` | bool | Faces |
| `boost_alarm` | bool: show the display's boost alarm on a boost face | Faces |
| `trend` | `"30"`, `"60"`, `"120"` (s) | Faces |
| `show_fps` | bool | System |
| `map_v_lo`, `map_v_hi` | V at the range's ends | Calibrate |
| `map_p_lo_kpa`, `map_p_hi_kpa` | kPa at those ends | Calibrate |
| `map_gauge` | bool: the sensor reads gauge, not absolute | Calibrate |
| `ratiometric`, `auto_zero` | bool | Calibrate |
| `zero_kpa` | the stored zero, kPa | Calibrate |
| `boost_tau_ms`, `egt_tau_ms` | smoothing, ms | Calibrate |
| `egt_offset_c` | °C | Calibrate |
| `map_div`, `supply_div`, `ignition_div` | divider ratios | Calibrate |
| `face` | a stored face's id: show it. A stored face that will not load answers `{"ok":false,"message":...}` with the rest applied | Faces (swipe) |
| `reading` | a channel a stored face reads: show the face last used for it | Faces |
| `faces` | GET only: `[{"id","channel"}]`, the stored faces | |
| `zero_boost` | POST only, `1`: *Zero boost now*, after the rest. A refusal answers `{"ok":false,"message":...}` with the rest applied | Sensors |

Booleans are JSON booleans in the reply and `1`/`0` (or `true`/`false`) in a POST. Calibration
values are clamped by `sensor_hub_set_cal()` as the gauge's steppers are; the reply to the next GET
shows what was kept. A change to the MAP transfer function drops the zero in use back to the stored
one and runs the auto-zero again, as on the gauge. *Reset network* and *Factory reset* are not
offered: either takes the gauge off the network that the request came over.

### Browser access and the face editor

Decided in [ADR 0008](adr/0008-gauge-serves-face-editor.md); verified on hardware 2026-09-15.

- **The gauge serves the face editor at `/editor/`**, linked from the management page. The build
  gzips `tools/config-app` and the shipped faces into the application image
  (`editor_bundle.cmake`), and `editor_get()` sends each file from flash with
  `Content-Encoding: gzip`. The editor shares the API's origin, so the browser applies no CORS or
  mixed-content rules, and it updates with every OTA.
- **CORS is allowed for loopback origins only** (`http://localhost`, `127.0.0.1`, `[::1]`, any
  port), on status, the gauge list and config. That exists so the editor's dev server can talk to a
  real gauge. Any other origin gets no CORS headers, and a `403` preflight.
- GitHub Pages cannot reach a gauge at all (an HTTPS page calling a plain-HTTP device). Its editor
  links to the gauge's own copy instead.

### Config upload

`PUT /api/config/<id>`, handled by `gauge_store_save()`:

1. The body is **parsed and validated before anything is written**. A file that does not parse
   is rejected with a `400` naming the reason, and the existing config is untouched. So is a file
   whose `<gauge id>` differs from `<id>` in the URL, and a new id once 12 faces are stored;
   replacing an existing face is always allowed. Both rules keep every stored face listed, and
   addressed by one name.
2. It is written to `<id>.xml.tmp` and renamed into place, so an interrupted write cannot
   truncate the config already on the device.
3. If it is the gauge currently on screen, the face is rebuilt live, **without a reboot**.

Ids are restricted to letters, digits, `_` and `-`, so a request cannot escape the gauges
directory.

Deleting the face on screen switches the gauge to the first remaining face that loads, or to the
built-in face if none does, and makes it the selected gauge, as startup would. The settings page
says what happened.

### Security

**Unauthenticated and unencrypted.** Acceptable on a private network; not a considered security
posture. Stated plainly:

- No TLS.
- No authentication on config, WiFi or OTA endpoints.
- Anyone on the same network can replace configs or reflash the device.
- The setup network is **open** while the device is unprovisioned. Anyone in range during
  that window can join it and submit credentials.
- Web pages: CORS is echoed only to loopback origins, so another site cannot pass the preflight
  that a config `PUT` or `DELETE` needs. `POST /api/ota` and `POST /api/wifi` need no preflight,
  though, so a page on any site could send one to a gauge on the viewer's network without reading
  the reply, where the browser does not itself restrict public pages from calling private
  addresses. `esp_ota_end()` rejects an invalid image and the project-name check rejects another
  project's, but neither stops a valid ai-gauge image built by someone else.

Before exposure to any untrusted network this needs, at minimum, a shared secret on the
mutating endpoints and signature verification on OTA images.

## Telemetry ingest

A UDP listener on **port 5005** accepts channel values pushed from other devices. A value whose
channel matches the gauge on screen drives the needle through the same path a physical sensor
will use.

Frame format, one JSON object per datagram:

```json
{"ch": "boost", "v": 12.4}
```

| Field | Meaning |
|---|---|
| `ch` | Channel name, matching the gauge's `<source channel="...">` |
| `v` | Value in the channel's native unit |

Malformed datagrams are dropped silently, and so is a `v` that is not finite (`nan`, `inf`):
the renderer also treats a non-finite value as invalid, because NaN would otherwise stick in its
damping filter for good. UDP is deliberate: telemetry is a stream of perishable
values, so dropping a datagram is strictly better than delaying the stream to retransmit one.

A telemetry value drives the needle for one second (`TELEMETRY_FRESH_US` in `app_main.c`). After
that the face's channel falls back to the next source in `value_timer_cb()`: `sensor_hub` if the
channel is one of its own, otherwise the simulated sweep on a build that has it and no board yet,
otherwise invalid.

## The OBD Display link

Decided in [ADR 0015](adr/0015-obd-display-link.md), brightness from the car's dimmer in
[ADR 0018](adr/0018-brightness-from-car-dimmer.md), boost against the display's barometric pressure
in [ADR 0020](adr/0020-boost-against-display-baro.md). Code: `net_svc_telemetry.c` (the protocol),
`net_svc_frames.c` (parsing the frames; host-tested in `tools/host-tests/test_link.c`), `app_main.c`
(`on_link_beacon`, `link_report`, `link_timer_cb`), `app_settings_dim.c` (the brightness rule),
`app_ui.c` (applying it). The other
end is obd-display's `Services/Gauges/GaugeLinkService.cs` (its docs/desktop-app-architecture.md,
"The gauge link"). **This section is the normative description of the protocol: change both ends
and this section together.**

The OBD Display (the Pi in the dash) and every gauge on the same network share data both ways,
with nothing configured on either side:

- **The display's beacon**, once a second, broadcast to every IPv4 network the display is on and
  sent to each gauge it already knows, to the gauge's telemetry port (UDP 5005):

  ```json
  {"t":"obd","ver":1,"seq":7,"bright":62,"dimmer":41.5,"lights":true,"night":false,"baro":101.8,"boost_alarm":"over"}
  ```

  - `bright` is the display's own panel brightness, 0-100, and is left out when the display does
    not know it.
  - `dimmer` is the vehicle's dash illumination (instrument dimmer) reading, 0-100 %, one
    decimal, raw from the car (CAN `body.background_illumination`). It is left out when the
    display has had no reading for 10 s. At the wheel's brightest position it settles at 75.5 %
    and never reads above it; the BCM reports 0.0 for a moment at key-on before the real value.
  - `lights` is whether the headlamps are on (`true`/`false`), left out when unknown or stale.
  - `night` is the display's day/night decision (`true`/`false`), left out when unknown or stale.
    From MS-CAN `0x340` it is night only when the dash is in its night illumination
    (Illumination_Level_A is not 1024) and the deeper stage has been reached, where the head unit
    turns dark (Illumination_Level_B below 2047). The BCM needs the exterior lamps on and the light
    sensor reading dark, so with the auto-headlamps on in daylight `lights` is true and `night`
    false. Without a fresh `0x340` the display works it out from the lamps and the light sensor
    (lamps off is day; lamps on is night once the sensor has read dark for 10 s), and leaves `night`
    out rather than send the headlamps as night.
    [ADR 0022](adr/0022-brightness-follows-dash-day-night.md).
  - `baro` is the barometric pressure the display works boost out against, kPa absolute, one
    decimal: its `engine.barometric_pressure` (the PCM's broadcast on CAN `0x189`, or the fixed
    value set under the display's Settings → Vehicle → Barometric pressure), averaged over the last
    10 s. Left out when the display has had no reading for 10 s. A gauge takes 60-110 kPa and
    treats anything else as left out. While one has arrived in the last 5 s, an absolute MAP
    sensor's `boost` is `map` − `baro`; otherwise it is `map` − the gauge's zero (auto-zero or
    stored), as without a display. A gauge-reference sensor ignores it.
  - `boost_alarm` is the display's over/underboost alarm while it stands: `"over"` or `"under"`. Left
    out when there is none, or the alarm is switched off on the display. A gauge whose face reads
    boost shows a banner until a beacon comes without it, or 5 s after the last beacon, unless its
    own `boost_alarm` setting is off. [ADR 0024](adr/0024-boost-alarm-from-display.md).

  `dimmer` and `lights` were added to version 1 (2026-12-04), `baro` on 2026-12-09, `night` on
  2026-12-15, `boost_alarm` on 2026-12-28: they are optional, so a gauge that
  ignores them and a display that does not send them both still work. A receiver ignores keys it
  does not know, and treats a value it cannot read (out of range, wrong type) as left out. A change
  is sent at once (at most five beacons a second); for `baro` a change is 0.2 kPa or more.
- **The gauge's report**, to the beacon's source address and port (the display's UDP 5006), every
  100 ms while a beacon has arrived in the last 5 s:

  ```json
  {"t":"gauge","ver":1,"host":"ai-gauge-91e8","fw":"1.2.0","ms":812345,"face":"boost","want":"boost",
   "unit":"psi","boost":63.20,"map":164.53,"egt":452.10,"ignition":13.92,
   "sensor_supply":5.01,"cold_junction":31.20}
  ```

  `ms` is the gauge's uptime in milliseconds as the report is built (the readings are at most one
  10 ms sample older), so the display can put the readings on its own clock without Wi-Fi's
  jitter (below, *Trimming MAP*). It was added to version 1 on 2026-12-07; a display ignores it
  if absent.

  `face` is the stored face on screen ("" for the built-in one). `want` and `unit` are its
  `<source>` channel and unit. The sensor channels are `sensor_hub`'s, in its native units (kPa,
  kPa, C, V, V, C), each present only while it has a valid, fresh reading. A string value never
  contains a `"` or `\`: they are dropped from it, as is any byte outside printable ASCII, so a
  unit of `°C` is sent as `C`.
- **The display's values**: when `want` is one of the display's catalog ids (for example
  `engine.coolant_temp`, `engine.rpm`, `gauge.egt` from another gauge), the display sends it to
  this gauge, 20 times a second, as the ordinary telemetry frame above, converted to `unit` where
  it recognises both units (pressure, temperature, speed, voltage):

  ```json
  {"ch":"engine.coolant_temp","v":88.5}
  ```

  It stops when its own reading goes stale, and a second later the face falls back as for any
  lapsed feed (above). A `want` that is one of the gauge's own channels (`boost`, `egt`) is not a catalog id and
  gets nothing; the sensors drive that face as before. So a face shows a value from the vehicle by
  naming a catalog id in `<source channel>`: the ids are in obd-display's `signals.xml`.
- **Brightness** follows Settings → Display → *Dim with OBD Display* while beacons arrive
  (`app_settings_dim_level()`), never below `APP_SETTINGS_BRIGHTNESS_MIN`:
  - **Car** (the default): the gauge maps the car's dimmer itself, tuned on the gauge (Settings →
    Display → *Car dimmer levels*). While the dash is in day illumination (`night` false, or,
    with no `night`, `lights` false) the panel runs at the gauge's own brightness (the home
    screen's arc, *day brightness*), because in daylight the dimmer wheel sits wherever it was left
    for the night. Otherwise (`night` true, or no `night` and `lights` true or left out) a `dimmer` reading
    maps linearly between the gauge's level at the wheel's darkest reading (default 15 % at
    0.0 %) and at its brightest (default 50 % at 75.5 %), held at the end level beyond either end.
    A beacon with no `dimmer` (an older display, or one without MS-CAN) falls back to Display.
  - **Display**: the gauge's own brightness × `bright` / 100, so the arc is its level at the
    display's full brightness. With no `bright`, the gauge's own brightness.
  - **Off**: the gauge's own brightness.

  Five seconds after the last beacon the gauge's own setting returns. The engine-off screen runs
  at this level capped at 40 %, so at night it dims with the dial. The display's own map is
  dimmer 0 % → 25 % panel, 75 % → 100 %, with the same day/night rule; the gauge keeps its own levels because an AMOLED and the display's LCD backlight
  need different curves.
- **The gauge shows the link** on Settings → Network ("OBD Display 10.42.0.1", the last beacon's
  source, or "OBD Display not heard" after 5 s without one) and, with what the car sends, on the
  Car dimmer page. The dial shows nothing.

- **Trimming MAP** ([ADR 0019](adr/0019-map-trim-from-obd.md)): the display fits the report's
  `map` to the PCM's manifold pressure while driving and, when the user applies it, sends
  `POST /api/sensors/map-trim` (form-encoded `scale=1.987&offset=-2.4`, the trim in kPa absolute:
  MAP reads `scale × MAP + offset` from then on). The gauge moves its MAP line (the output voltages,
  keeping the sensor's pressure range; the pressures only if the voltages would leave 0-5 V) and
  carries the stored and in-use zero through the same trim, saves, and answers with the new line,
  `{"ok":true,"message":"MAP trimmed x1.987 -2.4 kPa","map_v_lo":0.0000,"map_v_hi":2.5163,
  "map_p_lo_kpa":0.00,"map_p_hi_kpa":1450.00,"map_gauge":false,"zero_kpa":101.20}`, or `422` with
  `{"error":...}` if the trim is outside 0.2-5, ±200 kPa or what the sensor's line can hold. Every
  other calibration value is untouched. For a gauge-reference sensor `offset` is ignored, since its
  zero takes any offset out. The display works out the time alignment: the report's `ms` against
  its arrival gives the gauge's clock (the smallest arrival-minus-uptime over ±20 s), and the lag
  between the gauge's smoothed MAP and the PCM's is where their rates of change correlate best.
  The fit uses steady readings only, binned by pressure; obd-display's
  docs/desktop-app-architecture.md "Calibrating a gauge's MAP" has the method.
- **Updates**: the display keeps the gauges on the latest release by pushing it to
  `POST /api/ota` (below, [OTA](#ota)), using the report's source address, `host` and `fw`. It
  compares the release's `version` with `fw` by the gauge's own rule (a `fw` that is not a plain
  `X.Y.Z` is older than any release), downloads and checks the image itself, posts it, and calls
  the update done only once the report comes back with the new `fw` and stays up past the gauge's
  15 s self-confirmation. The gauge shows the transfer full-screen
  ([ADR 0017](adr/0017-pushed-updates-with-progress-screen.md)). The link frames carry nothing
  for this.

The beacon is how the gauge finds the display: the report goes back to wherever it came from, so
neither side needs an address, mDNS or a fixed IP. The display runs a hotspot for the gauges in
its *USB upstream* Wi-Fi mode; provision every gauge onto it (`OBD-Display`), so they are on the
display's network in the car whatever else is in range. An old gauge drops beacons as malformed
telemetry, and a display without the link sends nothing a new gauge must answer, so either end
can be updated first.

The telemetry task's stack moved to PSRAM with this (4KB, was 3KB of internal RAM), like the
update task's: it never writes flash, and formatting the report's floats needs the room.

**Brightness from the car's dimmer, run on a board** (2026-12-04, firmware `2f59af5`, beacons
sent from a PC on the home network to UDP 5005 from port 5006, the panel's level read from
`/api/status`'s `panel`). Car mode at the default map gave 15 % at dimmer 0.0, 33 % at 37.75 and
50 % at 75.5 and at 90 (held at the end, `lights` left out); `lights` false gave the gauge's own
30 %; no `dimmer` with `bright` 50 gave 15 % (Display's rule); unknown keys were ignored; five
seconds after the last beacon the panel returned to 30 %. Display mode gave 18 % at `bright` 62,
Off 30 %. On the Car dimmer page a stepped level showed on the panel at once, and *Capture now*
took the live reading as the wheel's end (and said "No reading" with none). Network showed "OBD
Display 192.168.10.140" and, after the beacons stopped, "OBD Display not heard". With two displays
beaconing (the Pi was on the same network too) the gauge follows whichever beacon came last, so
the panel and the Car dimmer line alternate between them; in the car there is one. Owed: the real
display sending `dimmer`/`lights` from the car at night, and the boot log's largest DMA block.

**Run with a real gauge** (2026-12-02, firmware `61a8498`, against the display on the Pi), on a home
network and then on the display's hotspot: the beacon reached the gauge on both, its reports arrived
at the display about 8 times a second, the beacon's `bright` followed the dash dimmer, and a face
whose `<source channel>` was `engine.boost_pressure` showed a replayed drive's boost, sent at 20 a
second in psi (seen in `/api/screenshot`). `/api/status` read an internal heap minimum of 14,255
bytes after 20 minutes on the hotspot with the link running. Owed: the gauge's readings arriving in
the display's `gauge.*` signals and a capture's `.gauges.csv`, a face on a catalog id on the road,
the `dimmer`/`lights` fields from the real display (the Car dimmer mode itself is run, above),
and the boot log's largest DMA block against the last figures in [performance.md](performance.md).

## OTA

- Dual `ota_0` / `ota_1` app partitions, 4MB each ([../firmware/partitions.csv](../firmware/partitions.csv)).
- `POST /api/ota` streams the body into the inactive slot. `esp_ota_end()` validates the image
  before the boot partition is switched, so a corrupt upload is rejected rather than booted.
- **The reply:** `{"ok":true,"rebooting":true}` and a restart about a second later; otherwise
  `{"error":"..."}` with `400` (not an image for this project, a bad size, the upload interrupted,
  the image rejected), `409` (an update is already being installed) or `500`. The running firmware
  is untouched by any failure.
- **The OBD Display updates gauges this way**, pushing the latest GitHub release, because in the
  car a gauge on the display's hotspot may have no internet while the display does
  ([ADR 0017](adr/0017-pushed-updates-with-progress-screen.md); the link, above).
- **The gauge shows the transfer full-screen** once the image's head is accepted: a ring and the
  percentage of `Content-Length` received and written, "Receiving" and the image's version, then
  "Installing" while the image is checked and "Restarting..." before the restart. A failure shows
  "UPDATE FAILED" and the reason for 5 s, then the screen returns to the dial. The same screen
  shows a GitHub install ([settings-ui.md](settings-ui.md#the-update-screen)). `GET /api/update`
  follows a push too (`state` `receiving`, `progress`, `target`).
- An upload that stalls is given about 20 s (four of httpd's 5 s receive timeouts) before it is
  aborted.
- Before anything is erased, the image's app description must carry this firmware's
  `project_name`. A well-formed image for some other project would pass `esp_ota_end()`, and
  rollback only catches one that crashes before confirming.
- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` is on. A newly installed image confirms itself with
  `esp_ota_mark_app_valid_cancel_rollback()` only once **startup has finished and the gauge has
  stayed up for 15 seconds**. A crash anywhere in that window leaves the image unconfirmed, and
  the bootloader returns to the previous image on the next boot.
- Confirming straight after the UI was built proved too early. A test image that crashed a few
  hundred milliseconds later, during audio start-up, had already confirmed itself, so it was
  never rolled back and the board boot-looped until it was reflashed over USB.
- An image is also left **unconfirmed if networking fails to start**, since it could never be
  updated remotely again. A missing WiFi network does not count; only a failure of the stack to
  initialise does. Verified: a build whose WiFi could not initialise logged
  `not confirming this image: networking failed to start`. Before this, a build that lost WiFi
  confirmed itself 15s later and could only be recovered over USB.
- **The same goes for the HTTP server**, which takes the updates and can fail on its own, short of
  memory, with WiFi up. `app_main` tries it again every 3 s, up to 5 times (`net_svc_ensure_http()`),
  and leaves the image unconfirmed (`not confirming this image: the HTTP server failed to start`)
  if it never starts. Not seen on a board.
- **A failed start is retried** (2026-12-07): `app_main` calls `net_svc_start()` again every 3 s,
  up to 20 times, once the splash has handed over; each call repeats only the steps that failed
  (`esp_wifi_init()` frees what it took when it fails). Before this one failed start, usually
  `esp_wifi_init()` short of internal DMA memory at boot, left the gauge off the network until the
  next power cycle, its Network page showing a bare "off". The page now adds "WiFi did not start"
  and the error, and the log line `start failed at <step>` gives the internal free heap and largest
  DMA block at the time. The image confirms itself only if a retry succeeds.

## Updates from GitHub

Decided in [ADR 0010](adr/0010-github-release-updates.md). Code: `net_svc_update.c`.

- **Source:** the latest release of `CONFIG_AI_GAUGE_UPDATE_REPO` (default
  `JosephGarrone/ai-gauge`, which must stay public). `release.yml` attaches `ota.json`
  (`version`, `tag`, `size`, `sha256`) next to `ai-gauge.bin`.
- **Check:** `GET https://github.com/<repo>/releases/latest/download/ota.json`, following the
  redirect to GitHub's asset host by hand. Not the REST API: that is rate-limited to 60 requests an
  hour per address and returns tens of KB. A `404` means no release yet, which reads as up to date.
  A version that is not `X.Y.Z` (a local build's SHA, CI's `0.0.0-dev+<sha>`) counts as older than
  any release.
- **When:** automatically a minute after boot if on WiFi, then every 12 hours
  (`CONFIG_AI_GAUGE_UPDATE_AUTO_CHECK`), and on demand from the settings page or
  `POST /api/update/check`. A check never installs anything.
- **Install:** only on request, because it restarts the gauge: tap the Firmware card on
  Settings → System twice within 4s, or `POST /api/update/install`. The image is downloaded whole into
  PSRAM, must carry this project's name and exactly the version `ota.json` promised, and only then
  is written. So a failed download changes nothing.
- **The write runs on the HTTP server task**, via `httpd_queue_work()`. A flash write asserts that
  the calling task's stack is in internal RAM (`spi_flash/cache_utils.c`), and the update task's
  stack is in PSRAM. The HTTP task's 6KB internal stack already does the same writes for
  `POST /api/ota`.
- After that it is an ordinary OTA: `esp_ota_end()` validates the image and its hash, and the new
  firmware must confirm itself after 15s or the bootloader rolls back.
- **TLS** uses the ESP-IDF certificate bundle. mbedTLS allocates from PSRAM
  (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC`); a handshake does not fit in the internal RAM left once
  WiFi runs.

## Remote control

For driving and inspecting the UI without touching the gauge, by a person or an agent debugging it.
Built in with `CONFIG_AI_GAUGE_REMOTE_CONTROL` (default on). Client:
`tools/remote/gauge_remote.py HOST shot out.png | tap X Y | long X Y | swipe up | swipe X1 Y1 X2 Y2`.

- **`GET /api/screenshot`**: `lv_snapshot_take()` of the active screen (or of `lv_layer_top()` while the splash or engine-off screen covers it), rendered on the LVGL task
  (`app_ui_remote.c`) while the HTTP task waits. The result is sent as a top-down RGB565
  `BI_BITFIELDS` BMP, 434,378 bytes, in ~1 s. It costs one full-screen render, so don't poll it
  while measuring performance. It shows **what LVGL drew, not what reached the panel**: a
  flush or DMA fault, such as green-and-white noise, does not appear in it.
- **`POST /api/input`**, coordinates in screenshot pixels whatever the rotation:
  - `{"type":"tap","x":233,"y":233}` (80 ms)
  - `{"type":"long_press","x":233,"y":233,"ms":1000}`
  - `{"type":"swipe","dir":"up"}` (from the centre across 60% of the panel; `up` opens settings)
  - `{"type":"swipe","x1":233,"y1":400,"x2":233,"y2":100,"ms":300}`

  It is played through a second LVGL pointer device, the same path a finger takes, so scrolling
  and momentum behave as they would on the glass. It answers once the press is released; allow
  ~0.5 s more for a tile animation before a screenshot. `409` while another gesture is playing.
- A fast swipe flings a settings scroll. To move by a controlled amount, use a slow one
  (`ms` ≥ 1500).

## Memory constraints

Bringing WiFi up on this board is primarily a **memory** problem, not a CPU one. Internal SRAM
must hold the LVGL flush buffers, WiFi's static RX buffers, lwIP, and every task stack. The
configuration in `firmware/sdkconfig.defaults` that makes it fit, and what breaks without it,
is recorded in [performance.md](performance.md) and [display-pipeline.md](display-pipeline.md).

## Open items

- Expose the running OTA partition in `GET /api/status`, so update checks do not need a serial cable.
- Captive-portal DNS redirect for the setup network.
- Settings-page controls to disable WiFi and to forget credentials (`net_svc_forget_credentials()`
  exists but is not wired to the UI).
- Authentication, TLS and signed OTA images. Updates from GitHub are fetched over verified TLS,
  but the image itself is not signed: whoever can publish a release on the repository can update
  every gauge that installs it.
- The OBD Display link is unauthenticated like everything else here: anything on the network can
  send a beacon (and so set the gauge's brightness, within its own levels) or values for the
  face's channel, and receive the gauge's readings.
- `POST /api/settings` and `POST /api/restart` need no preflight (form-encoded), so any web page
  can change a gauge's settings, blind, or restart it, as `/api/sensors/map-trim` already could.
- Remote control lets anyone on the network see the screen and operate it, including settings
  and "Reset network". `POST /api/input` needs no preflight, so a web page can send gestures too,
  blind. Turn off `CONFIG_AI_GAUGE_REMOTE_CONTROL` for builds where that matters.
- `POST /api/update/install` needs no preflight either, so any web page can ask a gauge on the
  viewer's network to install the latest official release. That can only install what the
  repository published, and restarts the gauge.
