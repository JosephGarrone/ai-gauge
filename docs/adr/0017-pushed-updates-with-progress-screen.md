# ADR 0017: The OBD Display pushes updates; the gauge shows the transfer full-screen

**Status:** accepted, 2026-12-04. Run on a board from a PC (2026-12-04): pushed images were
accepted, the gauge restarted into them and was still confirmed past 15 s, and a truncated upload
was refused (`ESP_ERR_OTA_VALIDATE_FAILED`) with the amber failure screen and the running firmware
untouched. Not yet run with the OBD Display doing the push.

## Context

The OBD Display (the Pi in the dash, obd-display repository) is to show every gauge's firmware
version and update the gauges over Wi-Fi, as it already updates its own USB CAN adapters. It
already knows each gauge's address, host name and running version from the link report
([ADR 0015](0015-obd-display-link.md)). The owner asked that the gauge's own screen show the
transfer's progress while it is updated, then install and restart by itself.

Until now a gauge could be updated two ways ([ADR 0010](0010-github-release-updates.md)): it
downloads the latest GitHub release itself after two taps, or an image is posted to
`POST /api/ota`. The first showed a line of text on the settings page; the second showed nothing at
all and simply restarted.

## Decision

1. **The display pushes the release to the existing `POST /api/ota`.** It fetches
   `releases/latest/download/ota.json` and `ai-gauge.bin` itself, checks the size and sha256, posts
   the image with an exact `Content-Length`, reads the existing JSON reply, then waits for the
   gauge's link report to come back with `fw` equal to the new version and to stay up past the
   15 s self-confirmation window. Nothing about the endpoint's contract changed; a push while the
   gauge is already installing is refused with `409`.
2. **A pushed upload reports through the update status** `net_svc` already publishes for the
   GitHub install, with a new state, `receiving` (the upload, 0-100), then `installing` while the
   image is checked, then `rebooting`, or `failed` with the reason. The status gains `target`, the
   version being installed by either path, read from the image's app description as soon as its
   head is accepted.
3. **One full-screen update display for both paths** (`app_ui_show_update()` /
   `app_ui_hide_update()`, driven from `app_main.c`'s `update_screen_timer_cb` every 200 ms): a
   270° ring and the percentage, "UPDATING FIRMWARE" over it, the phase and the target version
   under it, on `lv_layer_top()` above even the engine-off screen, at the panel's normal
   brightness. A failure shows "UPDATE FAILED" and the reason in amber for 5 s, then the screen
   returns to what it covered. The HTTP task only writes the status; the LVGL task draws it.
4. **Built on demand, deleted after**: five LVGL objects (~1.5 KB of internal RAM) exist only while
   an update is on screen. At rest the cost is one LVGL timer and a few bytes of `.bss`.
5. **A stalled upload is tolerated for ~20 s** (four of httpd's 5 s receive timeouts) before it is
   aborted; any abort calls `esp_ota_abort()`, answers with the error and puts the failure on
   screen. The running firmware is untouched.

## Alternatives rejected

- **The display tells the gauge to update itself from GitHub** (e.g. `POST /api/update/install`).
  In the car the gauge is on the display's hotspot, which has no internet in the display's Onboard
  Wi-Fi mode, so the gauge often cannot reach GitHub when the display can. Pushing works on any
  network where the display can reach the gauge.
- **A new UDP control message on the link** to start or stream an update. `POST /api/ota` already
  exists, validates the image's project name before erasing, and is proven on hardware; UDP would
  need its own reliability and validation for no gain. The link frames are unchanged.
- **A progress line on the settings page only**, as the GitHub install had. Nobody is on the
  settings page when the display starts an update; a full-screen display tells whoever is looking
  at the gauge why the dial vanished and that it should not be unplugged.
- **A separate progress display for the push.** Two displays would drift apart; one fed by the one
  status covers both.
- **Pre-building the overlay at boot and hiding it.** It would hold ~1.5 KB of internal RAM for
  something used a few times a year.

## Consequences

- `GET /api/update` reports a push too (`state` `receiving`, `progress`, `target`), so a client
  can poll it, though the display does not depend on it.
- A check against GitHub that is under way when a push begins gives way to the push: its result is
  discarded rather than overwriting the push's state.
- A failed push leaves the update state `failed` until the next check, as a failed GitHub install
  does, so the settings page shows the reason.
- The HTTP server is busy for the whole upload (it has one task), so `/api/screenshot` cannot
  capture the update screen during a push.
