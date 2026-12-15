# ADR 0022: Brightness follows the dash's own day/night

**Status:** accepted, 2026-12-15. Host tests pass and the firmware builds in CI; not yet run in the
car. Refines [ADR 0018](0018-brightness-from-car-dimmer.md).

## Context

In Car mode the gauge used the headlamps as its day/night switch: headlamps off meant day, so the
panel ran at its own (day) brightness, and headlamps on meant the dimmer map. On the PX Ranger the
dash does not work that way. The BCM decides day or night, and goes to night only with the exterior
lamps on (the park lamps alone are enough) **and** the light sensor reading dark. The
auto-headlamps come on at a lower darkness than that, so at dusk and in daylight with the lamps on
the dash stays at full brightness while the gauges dimmed to the wheel's map, too dark to read.

The BCM broadcasts its decision on MS-CAN `0x340` Illumination_Level_A: 1024 is day, any other value
a night level. The OBD Display decodes it (obd-display `body.dash_night`, found in the
px-ranger-firmware captures, 2026-12-15) and its own backlight follows it.

## Decision

1. **The beacon gains an optional `night`** (`true`/`false`, still `ver` 1), left out when the
   display has no fresh reading.
2. **Car mode takes `night` over `lights` when it is there.** Day is the gauge's own brightness;
   night is the dimmer map. With no `night` (an older display, no MS-CAN) `lights` stands in as
   before.
3. **Display mode is unchanged**: `bright` already follows the dash's day/night on the display.
4. The Car dimmer page's status names what Car mode is following: "dash day"/"dash night", else
   "lamps on"/"lamps off".

## Consequences

- The gauges, the display and the cluster now change between day and night at the same moment.
- With the park lamps on at night and the headlamps off, the gauges now dim, as the dash does.
- A gauge older than this ignores `night` and keeps following the headlamps.
