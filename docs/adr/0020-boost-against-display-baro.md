# ADR 0020: Boost against the OBD Display's barometric pressure

**Status:** accepted, 2026-12-09. The beacon parser is tested on the host and the firmware builds;
not yet run on a board or in the car. The protocol is in
[networking.md](../networking.md#the-obd-display-link).

## Context

The gauge's boost has been MAP minus a zero: atmosphere as the sensor read it at key-on
(auto-zero), or the stored zero ([ADR 0009](0009-sensor-hub-sampling-and-calibration.md)). The
OBD Display works out its own boost and boost target as the PCM's MAP minus the PCM's barometric
pressure, which the PCM broadcasts on CAN (`0x189`). The PX Ranger firmware analysis (its
`docs/signal-analysis/boost_pressure_absolute.md`, 2026-12-09) found the PCM works in absolute
pressure throughout and uses that live baro as its atmospheric reference; it has no fixed offset
beyond a 101.3 kPa fault substitute. The owner asked for the gauges to read boost against the
same baro, falling back to the gauge's own atmospheric figure when the display is not there.

## Decision

1. **The beacon gains an optional `baro`** (kPa absolute, one decimal; still `ver` 1): the
   display's barometric reference, averaged over 10 s as its own boost averages it. The display
   sends a change of 0.2 kPa or more at once, and the value rides every 1 s beacon.
2. **While a `baro` has arrived in the last 5 s, an absolute sensor's boost is MAP − baro.**
   Without one (no display, or a display that has no reading) boost is MAP − zero, exactly as
   before: the key-on auto-zero, or the stored zero. The auto-zero still runs and is kept, so the
   fallback is ready the moment the beacons stop.
3. **A gauge-reference sensor ignores `baro`**: it is vented to atmosphere already, and its zero is
   the sensor's own offset.
4. **`map` is unchanged**, so the MAP trim against the PCM ([ADR 0019](0019-map-trim-from-obd.md))
   still fits the same quantity.
5. **Shown where the zero is shown**: Calibrate's readout says "Zero 101.8 kPa (display)", and
   `/api/sensors` gains `zero_src` (`display`, `auto` or `stored`) beside `zero_kpa`.

## Consequences

- The gauge's boost and the display's agree on the reference, and stay right at altitude and as
  the weather moves during a drive, which a key-on zero does not.
- Boost at rest now shows any offset between the gauge's MAP sensor and the PCM's baro, which the
  auto-zero used to hide. The MAP trim (ADR 0019) is what takes that out.

## Alternatives rejected

- **Sending boost from the display instead of baro**: the gauge's sensor is faster than the PCM's
  polled MAP, and a lost datagram would freeze the needle. Baro changes slowly, so it is the only
  part worth borrowing.
- **A new message for baro**: the beacon already goes to every gauge once a second and already
  carries optional fields that an older gauge ignores.
