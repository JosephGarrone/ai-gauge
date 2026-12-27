# Settings UI

The settings tile, redesigned 2026-10-01 ([ADR 0011](adr/0011-round-paged-settings.md)). Code:
`firmware/components/app_ui/app_ui_settings.c`. The screenshots below were taken from the gauge
with `tools/remote/gauge_remote.py`, masked to the round panel.

## Constraints it is designed for

- **A 466 px round panel.** The corners do not exist, and the top and bottom are narrow. Anything
  wide sits in the middle band, and anything at the top or bottom is short and centred.
- **Mounted at the base of the A-pillar,** glanced at while driving and touched mostly while
  parked. The dial must be one glance away, and nothing may need precision.
- **Night driving.** Large white areas glare, so there are none: true black (AMOLED pixels off),
  dark-grey controls, and one accent, the needle's cyan.
- **Internal RAM** is the board's binding constraint, and every LVGL widget is a small malloc in
  it (ADR 0009). Only one page exists at a time.

## Structure

| Home | Page (e.g. Display) |
|---|---|
| ![home](images/settings/home.png) | ![display](images/settings/display.png) |

- **Swipe up from the dial** for the settings home, and swipe down or tap **Done** to return.
- **Swipe left or right on the dial** to step to the next stored face that shows the same reading
  (boost to boost, EGT to EGT), wrapping round in the Faces list's order. The choice is saved, as a
  pick from Faces is. Nothing happens if no other face shows that reading.
- **Home:** brightness on an arc around the top rim, six round buttons, and **Done** at the bottom
  centre.
  - The arc is the setting used most in a car (day, dusk, night) and the biggest target on the
    screen. It only responds on the ring itself (`LV_OBJ_FLAG_ADV_HITTEST`), so taps inside it
    reach the buttons.
  - Brightness moves in 5% steps. It applies while dragging and is saved on release.
  - While *Dim with OBD Display* is on Car, the arc is labelled **DAY BRIGHTNESS**: it is the
    level while the dash is in day illumination (and with no OBD Display), and at night the Car dimmer page's
    levels apply instead ([ADR 0018](adr/0018-brightness-from-car-dimmer.md)).
- **Pages:** a title at the top and a floating **Back** pill at the bottom centre, where the circle
  is still wide. Every page is built when it opens and deleted when it closes.
- **Auto-return:** after 30 s with no touch on the settings tile, the gauge goes back to the dial
  (`SETTINGS_IDLE_MS`).
- Pages are sized to fit above the Back pill without scrolling, except Sensors in its raw view,
  Faces, Display and System, which scroll.
- **Sub-pages:** Car dimmer opens from Display, and its Back returns to Display, not home.

## Pages

| | |
|---|---|
| ![faces](images/settings/faces.png) **Faces**: *Gauge shows* picks the reading (Boost, EGT, or any other channel a stored face reads), and each reading comes back with the face last shown for it (NVS `face_boost`, `face_egt`; other channels take their first face). Swipe the dial left or right for that reading's other faces (2026-11-28; it was one button per face); below it *Boost decimals*, *EGT rounded to*, *Peak figure*, *Boost alarm* (the OBD Display's over/underboost banner, [ADR 0024](adr/0024-boost-alarm-from-display.md)) and *Trend history*, which apply to every face ([ADR 0014](adr/0014-glanceable-burn-in-aware-dial.md)) | ![sensors](images/settings/sensors.png) **Sensors**: live readings in native units. Tap the readout for the raw view |
| ![sensors raw](images/settings/sensors-raw.png) **Sensors, raw**: ADC codes, pin volts, reads per second, bus scan ([sensor-frontend.md](sensor-frontend.md)) | ![calibrate](images/settings/calibrate.png) **Calibrate**: ‹ › picks the parameter, − and + either side of the value (a tap saved at once, hold to repeat and saved on release), and *Zero boost now*, which reads *Units: bar / psi / kPa* on the pressure range |
| ![network](images/settings/network.png) **Network**: connection details on separate lines (state, SSID, IP, hostname, then the OBD Display link: "OBD Display 10.42.0.1", the beacon's source, or "OBD Display not heard"), and *Reset network*, which takes two taps within 4 s | ![system](images/settings/system.png) **System**: firmware card (tap to check for updates, twice to install), FPS counter, frame rate, memory, and at the foot *Restart* and *Factory reset*, each two taps within 4 s. Factory reset erases the NVS partition (settings, calibration, face picks, WiFi) and restarts; faces on LittleFS are kept |

**Display** has rotation, the frame-rate limit, *Pixel shift, every* (Off / 1m / 3m / 10m), *Dark
when engine off*, *Dim with OBD Display* (Off / Display / Car, default Car;
[networking.md](networking.md#the-obd-display-link)) and a *Car dimmer levels ›* button. The FPS
counter moved to System, beside the numbers it explains.

**Car dimmer** (from Display; [ADR 0018](adr/0018-brightness-from-car-dimmer.md)) tunes how this
gauge follows the car's dash dimmer, the way Calibrate tunes the sensors: ‹ › picks one of five
values, − and + step it (a tap saved at once, hold to repeat and saved on release, applied at
once):

| Value | Default | Step |
|---|---|---|
| *Day: dash in day*, the panel while the dash is in day illumination; the same setting as the home arc | 50 % | 5 % |
| *Night: wheel darkest*, the panel at the dimmer's darkest reading | 15 % | 5 % |
| *Night: wheel brightest*, the panel at its brightest reading | 50 % | 5 % |
| *Wheel darkest reads*, the dimmer reading at the wheel's darkest end | 0.0 % | 0.5 % |
| *Wheel brightest reads*, the reading at its brightest end | 75.5 % | 0.5 % |

- On a reading, the button under − / + is **Capture now**: turn the car's wheel to that end and
  tap, and the live reading becomes the end. With no reading it says "No reading".
- **A level stepped is shown on the panel** until another value is picked or the page closes, so
  the night levels can be judged in daylight.
- Above the picker, on one line, what the car is sending and the level it gives: "20.0%, lamps
  on: level 24%" ("No dimmer" or "lamps ?" for a field left out), "…: not in Car" when the mode is
  not Car, or "OBD Display not heard". One line, because two pushed *Capture now* under the Back
  pill.
- Not on the dial: the link's state is on Network and here, never a mark on the dial (burn-in,
  and most of the time there is nothing wrong).

| ![car dimmer](images/settings/car-dimmer.png) **Car dimmer** on *Wheel darkest reads*, with a beacon of dimmer 20.0 % and the headlamps on | ![display](images/settings/display.png) **Display**, scrolled to its foot: *Dim with OBD Display* and *Car dimmer levels ›* |
|---|---|

The Display, Network and Car dimmer screenshots are from a board on 2026-12-04 (firmware
`2f59af5`). The Faces one predates the settings added on 2026-11-27.

## The update screen

While firmware is being installed, by either path, the whole panel shows the update instead of
the dial or settings ([ADR 0017](adr/0017-pushed-updates-with-progress-screen.md)): a 270° ring
filling with the percentage, "UPDATING FIRMWARE" above it and the phase and version under it
("Receiving" an image pushed to `POST /api/ota`, as the OBD Display does; "Downloading" from
GitHub; "Installing"; "Restarting..."). It sits on `lv_layer_top()` above the engine-off screen,
at the normal brightness, and swallows taps. A failure turns it amber with "UPDATE FAILED" and the
reason for 5 s, then whatever it covered returns. Code: `app_ui_show_update()` in `app_ui.c`,
driven by `update_screen_timer_cb` in `app_main.c` from `net_svc_update_get_status()`. It is
built when an update starts and deleted after, so it holds no RAM at rest. **No screenshot yet**:
`/api/screenshot` cannot run during a push (the HTTP task is busy with the upload); take one on
the glass, or during a GitHub install.

## Rules for changing it

- **Check it on the glass.** Take screenshots with `gauge_remote.py HOST shot out.png`: they are
  masked to the circle, so clipping shows. Drive it with `tap`/`swipe`.
- **Keep every control at least 64 px** (`CONTROL_H`), text at least 18 px, and body text 24 px.
- **Add widgets to pages, not to the home screen.** Home widgets live for as long as the gauge runs.
- **Use shared styles** (`st.*`), not per-object `lv_obj_set_style_*`, where a style repeats.
  Local styles cost internal RAM on every object.
- **Buttons do not scroll on focus** (`button()` clears it). Pages have a tall bottom padding for
  the Back pill, and scroll-on-focus scrolled a page, and cut off its title, whenever a button in
  that band was tapped.
- Several choices cost one widget as a buttonmatrix (`segmented()`). Prefer it to separate buttons.
- **A new setting also goes in `GET`/`POST /api/settings`** ([networking.md](networking.md#settings),
  `firmware/main/settings_api.c`), so the OBD Display can reach it. A change made from there closes
  any open page back to the settings home.
- Anything disruptive (dropping WiFi, restarting, erasing) is a `confirm_button()`: the first tap turns it red with "Tap again to ...", and only a second tap within `CONFIRM_MS` (4 s) acts. One is armed at a time.

## Measured

On hardware, 2026-10-01: internal RAM free after startup rose from 15,051 B to **22,503 B**
(largest DMA block 7,424 B to **14,336 B**) against the old single scrolling page, because page
widgets exist only while their page is open. The lowest internal free after exercising every page
was 13,711 B. The dial is unchanged: 47.6 fps at the 45 fps cap, 2.2 ms render.
