# AGENTS.md — AI-Gauge

Firmware for a customisable automotive dial gauge on the Waveshare
**ESP32-S3-Touch-AMOLED-1.75** (466×466 round AMOLED). Replaces physical boost and EGT gauges,
re-using the existing vehicle sensors through an external signal-conditioning front-end.

---

## Instructions for all agents

**These instructions are binding on every agent that works on this repository, including
future sessions. Propagate them — do not let them decay.**

1. **Record decisions here.** Any significant technical decision goes in this file, with the
   detailed reasoning in `docs/adr/`. If you make a choice a future reader might reasonably
   question, write it down with the alternatives you rejected and why.
2. **Keep `AGENTS.md` lean.** This file is loaded into every agent's context, so it pays for
   its size in tokens on every single session. It holds decisions, constraints and pointers —
   never tutorials, never long explanations, never generated output. Detail belongs in
   `docs/`. If a section here grows past a few paragraphs, move the body to `docs/` and leave
   a one-line pointer.
3. **Update the docs in the same change as the code.** A decision that isn't written down did
   not happen. Docs drifting from code is treated as a bug.
4. **The 60fps requirement is a hard constraint, not an aspiration.** See
   [docs/display-pipeline.md](docs/display-pipeline.md) for the frame budget and the rules
   that protect it. Any change that could plausibly affect render cost must be measured, and
   the numbers recorded in [docs/performance.md](docs/performance.md).
5. **Verify, don't assume.** Build before claiming a change works. If you cannot test
   something (no board attached, no sensor wired), say so explicitly rather than implying it
   was verified.
6. **Never invent hardware facts.** Pin assignments, I2C addresses and register maps come
   from [docs/hardware-reference.md](docs/hardware-reference.md) or an upstream source you
   actually read. Getting these wrong can destroy hardware.

---

## Documentation map

| Document | Contents |
|---|---|
| [docs/hardware-reference.md](docs/hardware-reference.md) | GPIO map, I2C addresses, pin-usage warnings |
| [docs/roadmap.md](docs/roadmap.md) | Milestones, ordering and exit criteria |
| [docs/architecture.md](docs/architecture.md) | Components, task model, data flow |
| [docs/display-pipeline.md](docs/display-pipeline.md) | Frame budget, LVGL/DMA/TE strategy, render rules |
| [docs/gauge-config-schema.md](docs/gauge-config-schema.md) | The gauge XML schema (normative) |
| [docs/gauge-faces.md](docs/gauge-faces.md) | The shipped faces: PX Ranger and Modern (arc) styles, their sources, generators (`tools/faces/px_faces.py`, `modern_faces.py`) |
| [docs/gauge-xml-interface.md](docs/gauge-xml-interface.md) | Authoring guide for the web app: format, rendering model, upload API. Update with the schema |
| [docs/boot-splash.md](docs/boot-splash.md) | The boot splash (obd-display's, recut round): generator `tools/splash/make_splash.py`, timing, costs |
| [docs/settings-ui.md](docs/settings-ui.md) | The on-device settings UI: round layout, pages, rules for changing it, screenshots |
| [docs/config-app.md](docs/config-app.md) | The face editor (M7): structure, firmware parity testing, Pages publishing, device-upload status |
| [docs/sensor-frontend.md](docs/sensor-frontend.md) | ADS1115/TMP1075 wiring, scaling and thermocouple maths, 12V conditioning |
| [docs/rear-pcb.md](docs/rear-pcb.md) | Rear PCB plan (planning only): 12V input and daisy chain, sensor connectors, 45mm outline |
| [docs/rear-pcb-parts.md](docs/rear-pcb-parts.md) | Rear PCB parts: BOM, KiCad symbols/footprints, per-pin nets, SVG wiring sheets in `docs/rear-pcb/` |
| [docs/networking.md](docs/networking.md) | Provisioning, HTTP API, telemetry ingest, OTA |
| [docs/build-and-flash.md](docs/build-and-flash.md) | Local toolchain, build and flash |
| [docs/ci-release.md](docs/ci-release.md) | CI pipeline, versioning, browser flashing |
| [docs/performance.md](docs/performance.md) | Measurement method and recorded results |
| [docs/adr/](docs/adr/) | One file per significant decision |

---

## Hardware constraints that shape everything

Full detail in [docs/hardware-reference.md](docs/hardware-reference.md). The two that drive
the architecture:

- **No internal ADC is usable.** ESP32-S3 ADC1 is GPIO1–10, all of which are consumed by the
  microSD slot, the QSPI display data lanes and the audio codecs. The only solder-free spare
  pins (GPIO16/17/18, on the 8-pin header) are **ADC2**, which ESP32-S3 cannot use while WiFi
  is active. Sensors therefore connect over a **second I2C bus** — see
  [ADR 0001](docs/adr/0001-external-i2c-sensor-frontend.md).
- **A full-frame display blit costs ~11ms of the 16.6ms frame budget.** Redrawing the whole
  screen every frame cannot hit 60fps. The renderer is built so the steady-state dirty region
  stays small — see [ADR 0003](docs/adr/0003-static-background-plus-needle-sprite.md).

---

## Key decisions

| # | Decision | Rationale |
|---|---|---|
| [0001](docs/adr/0001-external-i2c-sensor-frontend.md) | Sensors on external I2C (ADS1115 + TMP1075; MCP9600 dropped on cost) on `I2C_NUM_0`, SDA GPIO16 / SCL GPIO17, alert GPIO18 | No usable internal ADC; a thermocouple needs a µV-resolution ADC plus cold-junction sensing |
| [0002](docs/adr/0002-custom-gauge-xml-schema.md) | Custom domain-specific gauge XML, not LVGL's generic XML UI format | Keeps a general layout engine out of the 16ms render path |
| [0003](docs/adr/0003-static-background-plus-needle-sprite.md) | Pre-render the dial face once to PSRAM; animate only a needle sprite | Bounds the per-frame dirty region, which is what makes 60fps reachable |
| [0004](docs/adr/0004-retain-sd-and-audio.md) | Keep the microSD slot; audio **dropped** 2026-09-22 (no speaker will be fitted; `chime` is parsed but ignored) | SD pins are not connector-accessible anyway; the chime's RAM went to the sensor driver |
| [0005](docs/adr/0005-consume-waveshare-bsp.md) | Use the upstream `waveshare/esp32_s3_touch_amoled_1_75` BSP | Maintained CO5300/CST9217 drivers; effort goes into rendering instead |
| [0006](docs/adr/0006-custom-shapes-as-polygons.md) | Custom tick/needle/hub shapes are SVG-style polygons and circles, filled by our own anti-aliased rasteriser (`gauge_shape`) | Keeps the needle's tight dirty box; LVGL triangles seam, rotated images blow the budget |
| [0007](docs/adr/0007-face-editor-static-app-with-parser-port.md) | The face editor is a dependency-free static web app carrying a line-for-line JS port of the gauge XML parser, held to the C by a differential test in CI | Its device verdict must follow the firmware's forgiving rules exactly; no JS toolchain in a C repository |
| [0008](docs/adr/0008-gauge-serves-face-editor.md) | The firmware embeds the gzipped editor and serves it at `/editor/`; CORS only for loopback origins | Same origin avoids CORS and mixed content; embedded, not on LittleFS, so OTA keeps editor and parser in step; a wildcard origin would let any site replace faces |
| [0009](docs/adr/0009-sensor-hub-sampling-and-calibration.md) | `sensor_hub`: single-shot ADS1115 multiplexing (MAP 100 Hz, others 10 Hz) woken by ALERT/RDY; ratiometric boost; key-on auto-zero; type K via numerically inverted NIST reference function; calibration in NVS, edited through one picker in settings | The BSP owns `I2C_NUM_1`; a row per calibration value cost 24KB of internal RAM and stopped WiFi |
| [0011](docs/adr/0011-round-paged-settings.md) | Settings as a round home screen (brightness arc, 3×2 buttons) plus one page per topic, built on open and deleted on close; night-safe palette; back to the dial after 30 s idle | Pages that exist only while open saved ~7KB of internal RAM; a long scrolling list suited neither a round panel nor an A-pillar |
| [0010](docs/adr/0010-github-release-updates.md) | Self-update from GitHub Releases: check `releases/latest/download/ota.json` automatically, install only on a confirmed tap; download whole to PSRAM, write on the HTTP task; mbedTLS in PSRAM | Flash writes need an internal-RAM stack and there is no room for another; the REST API is rate-limited; a gauge should not restart unasked |
| [0012](docs/adr/0012-boot-splash.md) | Boot splash is a generated RGB565 image in flash on `lv_layer_top()`, underline swept under the tag line, handed to the dial by a panel-brightness dip once WiFi has initialised and the ADC reads; panel kept dark until the first frame (`main/panel_gate.c`) | An opacity fade measured ~13 fps; embedded data costs PSRAM (~440 KB) because `.rodata` is XIP-copied there; the BSP turns the panel on before anything is drawn |
| [0013](docs/adr/0013-selectable-map-sensor-types.md) | MAP sensor described by output (0.5–4.5 / 0–5V), reference (absolute / gauge) and a range stepped in a chosen unit (bar / psi / kPa); zero and open-circuit check follow the sensor; default 0–5V, 0–8 bar abs | The fitted sensor measured 0–5V, not the assumed 0.5–4.5V; others use gauge or compound sensors |
| [0014](docs/adr/0014-glanceable-burn-in-aware-dial.md) | Glance-sized, burn-in-aware dial: user number format over the face (per-unit decimals, EGT to 10°), 80 px digits-only readout font, `<trend>` sparkline element (window is a setting), peak figure and fps badge off, dimmed static artwork, pixel shift, engine-off screen from ignition volts | Read from the A-pillar at a glance; the AMOLED wears where artwork never moves |
| [0015](docs/adr/0015-obd-display-link.md) | OBD Display link: the display's 1 Hz UDP beacon (brightness) on 5005; the gauge answers its source on 5006 every 100 ms with its face's channel and sensor readings; the display feeds a catalog-id channel as ordinary telemetry. JSON, no configuration. Telemetry task stack in PSRAM | Discovery without mDNS or addresses; one socket and task, no new internal RAM; old and new ends coexist |
| [0016](docs/adr/0016-arc-fill-faces.md) | Modern faces: an `<arc>` element (lit fill, glow, head bar, lit ticks), `needle style="none"`, negative sweep, `radius` on bands and ticks. The fill is drawn into the face buffer from per-pixel PSRAM planes, repainting only the slice the value moved through; the fade is fixed to the scale; a zone recolours the whole fill at most 4×/s | A filled arc's box is the whole dial; LVGL arcs per frame or a head-relative fade would redraw most of the screen every frame |
| [0017](docs/adr/0017-pushed-updates-with-progress-screen.md) | The OBD Display updates gauges by pushing the latest release to the existing `POST /api/ota`; a push reports through the update status (`receiving`), and one full-screen update display (ring, percent, phase, version; built on demand on `lv_layer_top()`) shows it and the GitHub install | In the car the gauge may have no internet on the display's hotspot; HTTP OTA already validates; a UDP control message would add nothing |
| [0018](docs/adr/0018-brightness-from-car-dimmer.md) | Brightness from the car's dash dimmer: the beacon gains optional `dimmer` and `lights` (still `ver` 1); the gauge maps them itself (headlamps off → its own brightness, the day level; else a two-point dimmer map, tuned and captured on Settings → Display → Car dimmer), falling back to scaling by `bright`. Mode Off / Display / Car, default Car. Link state on Network, not on the dial | The AMOLED and the display's LCD need different curves, and each gauge is tuned on itself; a picker sub-page keeps internal RAM as Calibrate's |
| [0019](docs/adr/0019-map-trim-from-obd.md) | MAP trimmed against the PCM by the OBD Display: `POST /api/sensors/map-trim` (`scale`, `offset`) rewrites the existing MAP line (voltages first, keeping the pressure range) and carries the zero through; report gains `ms` (uptime) for time alignment. The display fits; the gauge only applies | No new cal field, so no blob version bump wiping other values (as the 27 Nov bump did to the EGT offset); the display has both streams and a screen to explain a refused fit |
| [0020](docs/adr/0020-boost-against-display-baro.md) | Boost against the OBD Display's barometric pressure: the beacon gains optional `baro` (kPa abs, 10 s mean of the PCM's broadcast or the display's fixed value; sent at once on a 0.2 kPa change). An absolute sensor's boost is MAP − baro while one arrived in the last 5 s, else MAP − zero (auto or stored) as before. Gauge sensors ignore it; `map` is unchanged | The PCM's own reference is its live baro; the display's boost uses it too, so both agree and track altitude and weather. Baro is slow, so a lost beacon costs nothing |
| [0021](docs/adr/0021-settings-over-http.md) | Every setting over HTTP: `GET`/`POST /api/settings` (one flat object; the same names form-encoded; all fields checked before any applies; applied as the pages do and saved; an open page closes) and `POST /api/restart`, for the OBD Display. Reset network and Factory reset stay on the gauge | The gauges are at the A-pillar; the display already speaks HTTP to them. Driving `/api/input` would be blind and layout-bound |
| [0022](docs/adr/0022-brightness-follows-dash-day-night.md) | Car-mode brightness follows the dash's own day/night (beacon `night`, the BCM's MS-CAN 0x340 Illumination_Level_A) over the headlamps; `lights` only stands in without it | The BCM keeps the dash in day with the auto-headlamps on in daylight, so the headlamps dimmed the gauges too early |
| [0023](docs/adr/0023-egt-plausibility-gate.md) | EGT plausibility gate before smoothing: a raw sample more than 200 °C/s × elapsed + 5 °C off the last accepted one is held over (≤1 s), then `egt` goes invalid ("EGT erratic"); a new level is taken once 10 rejected samples in a row agree (within 2× the rate); after a probe fault readings must settle. Fixed constants in `sensor_math.h` | Water at a crossing makes wild readings inside the range check; showing none beats showing a wrong one; a cal field would bump the blob and wipe stored cal |
| [0024](docs/adr/0024-boost-alarm-from-display.md) | Over/underboost alarm decided on the OBD Display (the PCM's stock P0234/P0299 rule) and sent in the beacon as `boost_alarm`; a boost face shows a solid banner over its icon. Settings → Faces → Boost alarm hides it | The rule needs the PCM's boost target, rpm and torque, which the gauge does not have; one copy of the rule |

---

## Conventions

- **Language:** C (C11). C++ only where a dependency requires it.
- **ESP-IDF v5.5.1** — the BSP requires ≥5.5. CI pins the same version.
- **Namespacing:** each component prefixes its public symbols with its own name
  (`gauge_config_*`, `sensor_hub_*`, `net_svc_*`). Nothing reaches into another component's
  private headers.
- **Error handling:** return `esp_err_t` and use `ESP_RETURN_ON_ERROR` / `ESP_GOTO_ON_ERROR`.
  A failure that a user could plausibly hit at runtime (bad config file, missing sensor)
  degrades gracefully and surfaces on the settings screen; it never aborts the render loop.
- **Logging:** one `static const char *TAG` per file, matching the component name.
- **LVGL thread safety:** LVGL is touched **only** from the LVGL task, or under
  `bsp_display_lock()`. `sensor_hub` and `net_svc` publish data through snapshots and never
  call LVGL directly. See [docs/architecture.md](docs/architecture.md).
- **No hard-coded panel geometry.** Anything that would otherwise say `466` reads from
  `board_profile` instead, so other panels remain a config change.
- **Commit messages:** imperative mood, explain *why* in the body when it isn't obvious.

---

## Layout

```
docs/          Design documentation and ADRs
firmware/      The ESP-IDF project
  main/        Entry point and screen wiring
  components/  board_profile, gauge_config, gauge_shape, gauge_render, sensor_hub, app_settings, net_svc
  assets/      Contents of the LittleFS storage partition
tools/         Host-side tooling: host tests, web installer, config-app (the face editor), remote (screenshots/gestures), splash
.github/       CI: build artifacts on every push, releases + browser flashing on tags
```

## Status and roadmap

Full plan, ordering and exit criteria: **[docs/roadmap.md](docs/roadmap.md)**. Update it when
a milestone starts or finishes; a milestone is done when its exit criteria are *verified*, not
when the code compiles.

| | Milestone | State |
|---|---|---|
| M1 | Foundation: docs, build, parser, CI, display bring-up | complete |
| M2 | Renderer and screens; 60fps gate | complete |
| M3 | Configuration from LittleFS, gauge switching | complete |
| M4 | Networking: provisioning, HTTP API, telemetry, OTA | complete |
| **M5** | **Sensors: ADS1115 + TMP1075 front-end** | **firmware done; board at fab, untested** |
| M6 | Alerts, peak-hold, datalogging (chime dropped) | in progress |
| M7 | Configuration web app | in progress |
| M8 | Portability: a second board profile | |

**Frame rate is a user setting** (30 / 45 / 60 / Off, default 60): `apply_fps_cap()` in `app_ui.c` sets LVGL's refresh period, 1ms under the target frame time because the real interval runs ~1ms long. Measure the gate at the default. See [docs/performance.md](docs/performance.md).

**Verified on hardware** (ESP32-S3 rev v0.2): **66.6 fps**, 13.2% dirty, 5.9ms render per
15ms period, with the needle sweeping continuously. The swipe transition costs ~33 fps, a
documented and accepted trade. Numbers and the two designs that failed first are in
[docs/performance.md](docs/performance.md).

**Shipped faces are generated**: PX Ranger by `tools/faces/px_faces.py`, Modern (`boost_modern`, `egt_modern`, lit arcs after the obd-display Modern dashboard) by `tools/faces/modern_faces.py`; edit those, not the XML ([docs/gauge-faces.md](docs/gauge-faces.md)). The Modern faces run at 66.6 fps (2.4% dirty) and hold 326 KB of PSRAM for the fill ([ADR 0016](docs/adr/0016-arc-fill-faces.md)). The PX boost face runs at 61.5 fps. **`boost_custom` measures ~56 fps, below the 60fps gate**, because its shaped needle is bigger than the built-in footprint (20 × 180 px) the budget was measured at; keep shaped needles within it.

**The face editor (`tools/config-app`) is built into the firmware and served by the gauge at `/editor/`**, which is where it uploads from; GitHub Pages cannot reach a gauge, and its deploy has not run yet. Its parser is a port of `gauge_config.c`: change both in the same commit, or CI's differential test fails. Every editor file ships in the app image (`net_svc/editor_bundle.cmake`), so editor changes need a firmware build. See [docs/config-app.md](docs/config-app.md).

Faces load from `/storage/gauges/*.xml` on LittleFS, falling back to the next available
config and then to the compiled-in face. All three paths are verified on hardware.

**M4 verified on hardware:** provisioning, mDNS, all HTTP endpoints (17 checks), live config reload, OTA over WiFi, boot-time rollback of an image that aborts before confirming itself, and telemetry driving the needle at 58.6 fps.

**Bench power:** once WiFi starts, a front-panel USB port or hub can cut power to the board (dial flashes, goes black, COM port vanishes). Use a rear motherboard port.

**Internal RAM is the binding constraint, not CPU.** After WiFi starts, ~15KB of internal heap remains (largest DMA block ~7.9KB), and that is only since lwIP/WiFi `.bss` moved to PSRAM (`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`). Before that it was ~3KB, and adding TLS dropped the largest DMA block to 448 B, which broke the panel at power-on (green/white noise). **Watch the largest DMA block in the boot log (`app_main: running`), not just the total.** The LVGL flush buffers are deliberately in internal DMA memory (`retarget_draw_buffers()` in `app_main.c`) because the BSP's PSRAM buffers forced a bounce copy on every flush and broke the display once WiFi ran. `DRAW_BUF_LINES` and the memory settings in `sdkconfig.defaults` are load-bearing: change them only with a hardware measurement. See [docs/performance.md](docs/performance.md).

Two ways internal RAM leaks away unnoticed:
- **Task stacks are internal RAM.** That includes LVGL's draw threads, the HTTP server and every `xTaskCreate()`. Size them from a measured high-water mark, not a default. WiFi's own startup needs ~48KB of internal DMA memory, and shrinking the draw-thread stacks is what made room for 6 static RX buffers.
- **Plain `malloc()` of under 4KB is internal RAM too** (`SPIRAM_MALLOC_ALWAYSINTERNAL`). Allocate buffers and large structs, such as a 2.3KB `gauge_config_t`, with `heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`. Never put them on a task stack or in a static.

**Never call the BSP's audio init** (`bsp_audio_init()`, `bsp_audio_codec_*_init()`). It
allocates speaker and microphone buffers that do not fit once WiFi runs, and the BSP aborts on
the failure, boot-looping the board. OTA images confirm themselves 15s after startup, so a
crash in that window rolls back rather than looping.

**WiFi starts 1s after the UI** (`NET_START_SETTLE_MS`). Starting it while the first frames are
still rendering intermittently leaves it short of RX buffers. Keep the pause.

**LVGL widgets cost internal RAM**, about 300 B each, because they are small `malloc`s. Count
widgets before adding settings rows ([ADR 0009](docs/adr/0009-sensor-hub-sampling-and-calibration.md)).

**Sensors:** `sensor_hub` drives the rear board on `I2C_NUM_0` (the BSP's bus is `I2C_NUM_1`).
Until a board answers, the needle shows the simulated sweep (`CONFIG_AI_GAUGE_SIMULATED_SOURCE`);
after that, faults show as dashes. **Settings → Sensors, then tap the readout, for raw ADC codes,
pin volts, reads/s and a bus scan** (also `GET /api/sensors`); that view is how a board is brought
up. Bench status of the first assembled board: [docs/sensor-frontend.md](docs/sensor-frontend.md#verification).

**Seeing and driving the UI without hands:** `tools/remote/gauge_remote.py HOST shot out.png`, then
`tap X Y`, `long X Y` or `swipe up|down|X1 Y1 X2 Y2` in screenshot pixels
([networking.md](docs/networking.md#remote-control)). Screenshots show what LVGL drew, not the
panel, so a flush fault (green/white noise) needs the serial log. A screenshot drops a frame, so
don't take them while measuring.

**Updates:** a `v*` tag publishes a release that every gauge on WiFi will offer to install
([ADR 0010](docs/adr/0010-github-release-updates.md)), and that the OBD Display pushes to every
gauge it links with ([ADR 0017](docs/adr/0017-pushed-updates-with-progress-screen.md)). Tag only
builds that have booted on a board. Keep `POST /api/ota`'s reply and the link report's `fw`
stable: the display depends on both.

### Measuring performance

`CONFIG_AI_GAUGE_BENCH_TRANSITION=y` flips tiles continuously so the transition is a
repeatable input. Turn it off afterwards -- it makes the display unusable.

**Measure with nobody touching the screen.** Interaction pollutes the numbers badly: sitting
on the settings tile reports single-digit fps simply because nothing is being redrawn, which
looks like a stall and is not one.
