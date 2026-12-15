# ADR 0021: Every setting over HTTP, for the OBD Display

**Status:** accepted, 2026-12-15. The firmware builds in CI; not yet run on a board or in the car.
The API is in [networking.md](../networking.md#settings).

## Context

The gauges sit at the base of the A-pillar, where their settings pages are a reach and a squint
from the driver's seat. The owner asked for every gauge setting to be viewable and editable from
the OBD Display, which already talks to the gauges over HTTP (OTA, MAP trim) and UDP (the link).
Until now the only setting reachable over the network was the MAP trim.

## Decision

1. **One flat JSON object at `GET /api/settings`, and the same names form-encoded in
   `POST /api/settings`.** Every value from the settings pages: the home arc, Display, Car dimmer,
   Faces (the reading, the face, and the readout preferences), System's FPS counter, and every
   Calibrate parameter. Enumerations are strings named by what the gauge shows (`"90"`, `"3m"`,
   `"car"`), not enum indexes, so a reordering on the gauge cannot silently change their meaning.
2. **All or nothing.** Every field is checked before any is applied; a bad one answers `422`
   naming it. The display shows that message.
3. **Applied as the pages apply them** (`app_ui_settings_changed()`, under the display lock), and
   saved outside the lock. An open settings page closes back to the home, rather than each page
   learning to refresh its controls.
4. **Actions:** `zero_boost` in the same POST (after the settings), and `POST /api/restart`.
   *Reset network* and *Factory reset* are left on the gauge: both take it off the network the
   request came over, and getting it back needs the gauge's own screen anyway.
5. **The face is picked by id or by reading**, through the same handlers as the Faces page and the
   swipe, so the remembered face per reading still works.

## Alternatives rejected

- **Driving the settings pages with `POST /api/input`.** Already possible, but blind, slow, tied
  to the layout, and off in builds without remote control.
- **One endpoint per page.** More routes (each costs a handler slot) for no gain: the display
  reads all of it at once anyway.
- **JSON in the POST.** The firmware already parses forms (`net_svc_form_field()`), and a form
  needs no CORS preflight from the display's HTTP client either.

## Consequences

- Anything on the network can change the settings, as with every other endpoint here
  (networking.md, Open items).
- A new setting on the gauge needs a field here too, or the display cannot reach it. The table in
  networking.md is the list.
