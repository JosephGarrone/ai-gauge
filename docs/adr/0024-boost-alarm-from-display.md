# ADR 0024: The boost alarm is decided on the display

**Status:** accepted, 2026-12-28. Host tests pass; not yet run on a gauge or in the car.

## Context

The truck's tune switched off the PCM's own overboost and underboost faults (P0234, P0299). The
owner wants that warning back, on the OBD Display and on the boost gauge, with an on/off.

The PCM's rule compares manifold pressure with its live boost target, above a certain rpm and
torque, for about 5 s. The gauge has its own MAP sensor but not the target, rpm or torque.

## Decision

1. **The display runs the rule** on the PCM's own readings (obd-display `BoostAlarm`, whose comments
   hold the limits) and puts the result in the beacon: `"boost_alarm":"over"` or `"under"`, left out
   when there is none. Still `ver` 1.
2. **The gauge shows it as a solid banner on a face that reads boost**, over the icon between the
   numerals and the readout: OVERBOOST in red, UNDERBOOST in amber. It clears with the alarm, or
   5 s after the last beacon.
3. **Settings → Faces → Boost alarm** (`boost_alarm` over HTTP) hides it on this gauge. On by
   default. The display's own switch stops the alarm everywhere.

## Rejected

- **A rule on the gauge from its own MAP.** Without the target it could only be a fixed number, and
  the faces' alert at 26 psi already is one.
- **Sending target, rpm and torque to the gauge.** Two copies of the rule would drift apart, and the
  gauge's MAP reads differently from the PCM's until it is trimmed (ADR 0019).
- **Flashing the readout**, as a face's alert does. Above 26 psi it already flashes, so an alarm
  drawn the same way would not be told apart from it.

## Consequences

- No display, no alarm: the gauge alone cannot raise it.
- One label, created when the alarm shows and deleted when it clears, so no RAM is held at rest.
