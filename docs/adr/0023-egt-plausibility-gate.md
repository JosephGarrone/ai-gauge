# ADR 0023: EGT plausibility gate

**Status:** accepted, 2026-12-21 (limit lowered to 200 °C/s the same day). Host tests pass; firmware built in CI; not yet run in the car or
through water.

## Context

After a water crossing the EGT gauge shows ridiculous readings. Water on the probe or in the
harness and connector makes leakage paths and galvanic EMFs on a microvolt-level signal, and J4's
T− is tied to board ground, so a wet harness to chassis lands straight on the input. The readings
mostly stay inside the existing range check (−40 to 1250 °C) and the "open" check, so they were
shown, smoothed only by the 300 ms filter.

## Decision

A gate on each raw EGT sample (10 Hz), after the offset and range check and before smoothing:
`sensor_math_egt_gate()` in `sensor_math.c`, host-tested.

1. **Slew limit.** A sample within 200 °C/s × time since the last accepted sample + 5 °C of that
   sample is accepted. 200 °C/s is Joseph's choice (21 Dec; first cut was 400). A diesel's EGT under
   hard throttle with a sheathed probe climbs around 100–200 °C/s, so the hardest real climbs sit
   at the limit and may be held briefly (point 3).
2. **Hold, then invalid.** A rejected sample shows the last accepted value, for at most 1 s. Past
   that `egt` goes invalid ("EGT erratic (wet probe?)"): dashes, needle parked, as every other
   fault does. Showing a wrong EGT is worse than showing none.
3. **Settle to come back.** A new level is taken up once 10 rejected samples (1 s) in a row each
   agree with the one before, within twice the slew allowance (45 °C a sample, 450 °C/s). A real
   step or climb faster than the limit therefore costs up to 0.9 s of held needle at a time (a
   climb shows as steps about a second apart) and is never invalid; wet-probe jumps of hundreds of
   degrees a sample never settle. Steady samples before a jump do not count towards settling.
4. **Faults and gaps distrust.** After a probe fault (open, no cold junction, out of range) or a
   1.5 s gap in conversions, readings must settle before any is shown, because a wet harness
   flickers between faults and garbage. A fault before anything was accepted (startup, no probe
   yet) costs nothing; the first reading after boot is trusted as before.
5. **Fixed constants, not settings.** A new calibration field would bump the cal blob version and
   wipe every stored value (the 27 Nov bump reset the EGT offset). The constants are in
   `sensor_math.h`.

## Alternatives rejected

- **Median filter.** Kills single spikes but passes a sustained wild reading, and adds delay to
  every real one.
- **Tighter range limits.** The wet readings sit in the real range.
- **Pure slew limiter (clamp the change instead of rejecting).** Would walk the needle towards the
  garbage at 200 °C/s instead of admitting the reading is bad.

## Consequences

- A wet probe that reads a steady wrong value (for example a short reading near ambient) settles
  and is shown after 1 s; the gate cannot tell that from a real reading.
- `/api/sensors` gains `egt_rejected`, the count of held or refused samples since startup, to see
  whether the gate is firing.
