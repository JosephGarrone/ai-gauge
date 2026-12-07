# ADR 0019: MAP trimmed against the PCM by the OBD Display

**Status:** accepted, 2026-12-07. The trim arithmetic is tested on the host (`test_sensor_math`);
the display's fit was checked against simulated drives. **Not yet run on a board or in the car.**
The protocol is in [networking.md](../networking.md#the-obd-display-link).

## Context

The fitted MAP sensor (0-5 V, absolute, 14.5 bar) reads about 3 psi high near the top
of its use (27 psi boost on the gauge against 24 psi from the PCM, 7 Dec 2026), and setting its transfer function by hand from a few readings is slow and imprecise. The OBD Display
already has both numbers: the PCM's manifold pressure (polled about 19 times a second) and the
gauge's `map` in every link report (10 a second). The owner asked for the display to work out the
correction and put it on the gauge. An earlier calibration change (the cal blob's version bump on
27 Nov) wiped the stored EGT offset, so the trim must not touch anything else.

## Decision

1. **The display fits, the gauge only applies.** The gauge exposes one affine trim,
   `POST /api/sensors/map-trim` with `scale` and `offset`: MAP reads `scale × MAP + offset` from
   then on. The fit, its time alignment and its quality checks stay on the display, which has the
   CPU, both data streams and a screen to show them on.
2. **The trim rewrites the existing transfer function**, not a new calibration field. The pressure
   range stays as the sensor's label says, and the output voltages move, which is what the
   settings page already shows as a "Custom" output and "Output at min / max". If the voltages would
   leave 0-5 V (a sensor reading high by more than its headroom), the voltages stay and the
   pressures move. The cal blob keeps its layout and `CAL_VERSION`, so nothing stored is lost, and
   only `map_v_*`, `map_p_*` and `zero_kpa` change: the trim reads the calibration in use, changes
   those and writes it back.
3. **The zero goes through the same trim**, in use and stored, so boost does not jump and no
   auto-zero is needed (the engine is usually running when a trim is applied). Only the MAP
   filters restart. For a gauge-reference sensor only the scale is used: its zero absorbs any
   offset.
4. **The report carries the gauge's uptime (`ms`)**, an optional field in version 1, so the display
   can put the gauge's readings on its own clock without Wi-Fi's jitter.

## Alternatives rejected

- **A separate scale and offset in the calibration**: a new blob layout means a version bump, which
  discards every stored value (as it did the EGT offset), or a migration; and the settings page
  would show a transfer function that is not the one in use.
- **Fitting on the gauge**: the PCM's MAP would have to stream to the gauge at full rate, and the
  gauge has no internal RAM to spare for the buffers or a screen to explain a refused fit.
- **Raw volts in the report and the fit done in volts**: ties the display to the gauge's transfer
  function and reference choice; an affine trim of the reported pressure composes with whatever
  the gauge has, and a second fit after a first converges to 1×.
