# ADR 0018: Brightness from the car's dash dimmer, tuned on each gauge

**Status:** accepted, 2026-12-04. The parser and the brightness rule are tested on the host, and
the modes, the Car dimmer page and the Network line were run on a board with beacons sent from a PC
([networking.md](../networking.md#the-obd-display-link) has the results). Not yet run with the real
display sending the car's dimmer. The protocol is in
[networking.md](../networking.md#the-obd-display-link).

## Context

Since [ADR 0015](0015-obd-display-link.md) the OBD Display's beacon carries `bright`, its own
panel level, and the gauge scaled its brightness by it. The display's level is the display's map
of the car's dash dimmer through the display's own curve (dimmer 0 % → 25 % panel, 75 % → 100 %,
headlamps off → 100 %), tuned for its LCD backlight. The gauge's AMOLED does not look the same at
the same percentage, and every gauge in the car may want a different night level. The owner asked
for each gauge to work out its brightness from the car's dimmer itself, tuned on the gauge.

## Decision

1. **The beacon gains two optional fields in version 1**: `dimmer` (the car's dimmer reading,
   0-100 %, one decimal, raw) and `lights` (headlamps on). Each is left out when the display has
   no fresh reading. `bright` stays, for old gauges and as a fallback. Optional fields need no
   version bump: the gauge's parser looks keys up and ignores the rest, and treats a value it
   cannot read as left out.
2. **The gauge applies the display's model with its own numbers**: headlamps off → the gauge's own
   brightness (the day level); otherwise a two-point linear map from the dimmer's reading at the
   wheel's darkest and brightest ends to the gauge's levels there, held beyond the ends; never
   below `APP_SETTINGS_BRIGHTNESS_MIN`. A beacon without `dimmer` falls back to scaling by
   `bright`. Five seconds without a beacon, the gauge's own brightness, as before.
3. **A mode, Off / Display / Car, default Car**, replaces the on/off *Dim with OBD Display*. A
   stored Off carries across; a stored On becomes Car. Display is the ADR 0015 behaviour.
4. **The day level is the existing brightness setting** (the home arc), labelled *DAY BRIGHTNESS*
   while the mode is Car. Headlamps off and no display at all both mean daylight or no
   information, so they share one level; a separate day setting would leave the arc controlling
   only the no-display case.
5. **Tuned on a sub-page of Display, Car dimmer**, with Calibrate's picker: ‹ › over five values
   (day level, the two night levels, the two dimmer ends), − / + to step, saved on each tap or
   on release of a hold, and *Capture now* on a dimmer end, which takes the live reading. A level
   that is stepped is shown on the panel until another value is picked or the page closes, so night levels can be judged
   in daylight. The page shows what the car is sending and the resulting level.
6. **Defaults**: dimmer ends 0.0 % and 75.5 % (where the dimmer settles at its brightest in the
   display's captures), levels 15 % and 50 %: what the gauge did before by default (50 % × the
   display's 25-100 %), on the 5 % grid.
7. **The link is shown on Settings → Network** ("OBD Display 10.42.0.1" or "OBD Display not
   heard") and on the Car dimmer page, **not on the dial**.
8. **The parsing and the rule are pure C** (`net_svc_frames.c`, `app_settings_dim.c`) so
   `tools/host-tests/test_link.c` checks them against the display's frames.

## Alternatives rejected

- **Keep scaling by the display's panel level.** The display's curve suits its LCD, not an
  AMOLED, and it is the display's to tune; a gauge could only scale it, not shape it, and every
  gauge would follow one curve.
- **Tune the gauges from the display.** One screen for all of them, but the level has to be judged
  on the gauge's own panel, beside it, and the display would have to know and store each gauge.
- **A version 2 beacon.** Nothing an old gauge does with the new fields is wrong (it ignores them),
  so a version bump would only make old gauges drop the beacon.
- **A row per value on the Display page.** About 30 widgets on one page; a row per value cost
  24 KB of internal RAM once ([ADR 0009](0009-sensor-hub-sampling-and-calibration.md)). A
  sub-page with one picker is about Calibrate's size and exists only while open.
- **A separate day level.** See decision 4.
- **Filtering the BCM's 0.0 at key-on on the gauge.** It would need a rule for telling it from a
  wheel genuinely at its darkest. At night it costs about a second at the dark level, the same as
  the display's own panel; the display is the better place to drop it (it knows the BCM).
- **A mark on the dial while unlinked.** Static artwork burns into the AMOLED, and a gauge with no
  display is a normal state, not a fault.

## Consequences

- Each gauge's night levels are its own and survive updates (NVS keys `dimsrc`, `dimlo`, `dimhi`,
  `lvldark`, `lvlbright`; the old `follow` is read once to carry an Off across).
- The home arc no longer changes the panel at night with the headlamps on in Car mode; its label
  says so.
- Old displays keep working (fallback to `bright`); old gauges keep scaling by `bright`.
