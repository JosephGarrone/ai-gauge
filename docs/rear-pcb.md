# Rear PCB

A small round board soldered to the 8-pin expansion header on the back of the display. It takes
vehicle 12V, powers the display, carries the sensor front-end from
[sensor-frontend.md](sensor-frontend.md), and passes power on to the next gauge. One design
serves both the boost and the EGT gauge.

> **Status: v0.2 laid out, ready to order (2026-11-23).** v0.1 (JST XA connectors) was built; its
> I2C side works on the bench, but its power stage has never had 12V applied. Facts about the display
> board are marked with where they came from. Nothing is verified until the *Verification* list
> says so.

## Requirements

| # | Requirement |
|---|---|
| R1 | Fits inside a **45mm diameter circle** |
| R2 | Solders directly to the display's 8-pin header; no flying leads between the two boards |
| R3 | Powered from vehicle 12V through the JRP 4-wire power lead |
| R4 | Two identical power connectors, wired pin-for-pin, so gauges can be **daisy-chained** |
| R5 | The same board works as a boost gauge (3-pin MAP sensor) or an EGT gauge (2-pin K-type) |
| R6 | Boost or EGT selected per gauge. Met by the face config, not a switch — see [Mode selection](#mode-selection--no-switch-needed) |
| R7 | ~~Speaker~~ Out of scope: a speaker plugs straight into the display's H3 connector ([hardware-reference.md](hardware-reference.md)) |
| R8 | **Every board is identical and swappable** between boost and EGT gauges: no soldering, jumpers, switches or part variants |

## Block diagram

```
 JRP 4-wire in ──┬── J1 ──┐                            ┌── J3  boost MAP sensor (3-pin)
                 │        │ BATT, IGN, spare, GND      │
 JRP 4-wire out ─┴── J2 ──┘ paralleled pin-for-pin     │   ┌── J4  EGT thermocouple (2-pin)
                    │                                  │   │
                    IGN                                │   │
                    │                                  │   │
        fuse → TVS → reverse-polarity → 12V→5V buck ───┼── 5V sensor supply (current-limited)
                                          │            │   │
                                    reverse-block      │   │
                                          │         divider│
                                          ▼            │   │
                                   H2 pin 1 (VBUS)  ADS1115 TMP1075 ── I2C ── H2 pins 6/7/8
                                   H2 pin 2 (GND)      ▲
                                   H2 pin 3 (3V3) ─────┴── logic supply, I2C pull-ups
```

Both sensor chips share the one I2C bus; neither needs its own header pin.

## Interface to the display board

### The header

The header is **2.54mm pitch, 8 pins** (upstream `HARDWARE_REFERENCE.md` and Waveshare docs).

| Header pin | Display signal | ESP32-S3R8 pin | Rear PCB role |
|---|---|---|---|
| 1 | VBUS | — | 5V in, through the reverse-current block |
| 2 | GND | — | Ground |
| 3 | 3V3 | — | Logic supply for the sensor chips and pull-ups |
| 4, 5 | UART0 | — | Not connected. UART0 stays free for recovery; never drive it from this board |
| 6 | GPIO16 | 22 | I2C SDA |
| 7 | GPIO17 | 23 | I2C SCL |
| 8 | GPIO18 | 24 | ALERT / DRDY (open-drain, ADS1115) |

Pins 6–8 were confirmed by the project owner (2026-09-14). They match the upstream schematic's
header symbol (H2). Upstream `HARDWARE_REFERENCE.md` lists them as 17, 18, 16, which is wrong.
GPIO16 is the ESP32-S3's XTAL_32K_N pad; this board routes it to the header, not to a crystal.

Still to find out: the header's gender and its position relative to the display's centre.
Measure it, or take it from Waveshare's 3D model (listed under Resources on the Waveshare wiki).
Our board's outline and the placement of every part depend on it.

### Power the display through VBUS (pin 1), not 3V3

From the upstream schematic:

- **3V3 (pin 3)** is `VCC3V3`, the output of the AXP2101's DCDC1. Feeding a second supply into
  a regulator output makes the two fight each other. Use pin 3 only as a **supply** for this
  board's logic (ADS1115, TMP1075, I2C pull-ups), which draws a few mA.
- **VBUS (pin 1)** is the same net as the USB-C connector's VBUS and the AXP2101 VBUS input.
  Its only protection is a `LTVS16H5.0ET5G` TVS diode at the USB connector. There is no diode
  between USB and the header.

So the 5V from our buck goes to **pin 1**, with two conditions:

1. **Block reverse current.** Without it, plugging USB in with the car on pushes our 5V back
   into the laptop, and USB power flows backwards into our buck. Use an ideal-diode or
   reverse-blocking load switch, or a Schottky diode. A Schottky costs ~0.3–0.4V, which the
   AXP2101 should tolerate, but that needs confirming against its datasheet.
2. **Regulate to 5.0V, not higher.** The USB TVS is rated for 5.0V. A buck set to 5.3V "to
   make up for the diode drop" would make that TVS conduct.

The display's current draw has **not been measured**. We know only that a front-panel USB port
could not supply it once WiFi started ([build-and-flash.md](build-and-flash.md)). **Design target: 1.5A
at 5V** (project owner). U1 delivers 2A; U2's absolute-maximum continuous rating is 1.5A, so that
is the ceiling.

## Power input and daisy chain

### JRP power lead

4-wire, left to right as supplied:

| Position | Colour | Function | Use on this board |
|---|---|---|---|
| 1 | Red | 12V battery (permanent) | Passed through J1↔J2. Not used locally (see below) |
| 2 | White | 12V ignition | Passed through, **and feeds this board's supply** |
| 3 | Yellow | Unused | Passed through, otherwise unconnected |
| 4 | Black | Ground | Passed through, board ground |

**"Left to right" is defined** (project owner): looking from the plug side as it is pushed into
the socket, with the locating tabs facing up, position 1 is the leftmost wire. The same definition
applies to J3 and J4. Which JST pin number position 1 lands on is checked once with a real PA
header, which carries JST's circuit-1 mark, during the Q3 measurement. The footprint follows that check.

**Connector family: JST PA (2.0mm pitch), top entry** (project owner, 2026-11-02), replacing the
XA (2.5mm) headers the v0.1 board was laid out with. Parts: **B04B-PASK(LF)(SN)**,
**B03B-PASK(LF)(SN)** and **B02B-PASK(LF)(SN)**, all without the locating boss. In JST's PA naming
`B…B-PASK` is the top-entry header, `S…B-PASK-2` the side-entry one, and `-1` adds a boss that needs
a 1.1mm hole. KiCad ships no PA footprints; the stock **JST PH** vertical footprints are used
because their copper matches JST's PA layout (2.0mm pitch, φ0.7 holes). Their outline is 0.8mm
shallower than a PA body (4.5 vs 5.3mm), so leave that margin behind J1–J4 when moving parts.
Do not fit the `-1` (bossed) variants: the PH footprints have no boss hole. Mating housing:
PAP-0nV-S, contacts SPHD-001T-P0.5 (AWG#26–22).

### Daisy chain

J1 and J2 are the same connector, wired **pin-for-pin in parallel**. Either can be the input.
All pass-through current flows through board-level copper and connector contacts:

- The first board in a chain carries **the current of every gauge after it**. JST's catalogue
  rates PA contacts at 3A with AWG#22 wire; the chain stays budgeted at 2A, which the Chain_12V
  traces are sized for. Keep the chain's total under that, and fuse the vehicle feed at or
  below it. At the full 1.5A-at-5V target, each gauge draws about 0.74A from 12V, so one chain
  carries about two gauges at full load. More fit at typical loads.
- Pass-through copper traces are sized for the full chain current, not one gauge.
- Each board **fuses only its own supply branch** (after the tap from the chain). A shorted
  buck then blows its own fuse, not the whole chain.

### Ignition vs battery

The board runs **only from ignition**, so it cannot flatten the battery. Battery 12V is passed
through untouched. It has no job yet. Possible later uses, none planned:

- Battery-voltage readout. No ADS1115 channel is free any more (AIN0–3: MAP, sensor supply,
  ignition, thermocouple), so this would need a second ADC.
- A deliberate shutdown, e.g. saving min/max to flash when ignition drops. This would need a
  battery-fed supply with very low quiescent current, and is out of scope for v1.

### Protection chain

From [sensor-frontend.md](sensor-frontend.md#power-and-automotive-protection), in order along
the IGN branch:

1. **Fuse** — resettable PTC on this board's branch.
2. **Transient / load-dump TVS** — bidirectional, placed before the reverse-polarity diode, so
   it clamps both polarities and protects that diode. Standoff above normal charging voltage
   (~14.4V); clamp below the buck's absolute maximum.
3. **Reverse polarity** — a series Schottky diode. Its ~0.5V drop is irrelevant ahead of a
   buck, and it is simpler than a P-channel MOSFET.
4. **12V → 5V buck** — wide input range, ≥1A, small: this dominates the board area.
5. **Input/output filtering** — keep buck switching noise off the 5V sensor supply and the
   ADS1115 ground.

Chosen parts, pinouts and wiring diagrams: [rear-pcb-parts.md](rear-pcb-parts.md).

## Sensor connectors

Both front-ends are fitted on every board. The circuit and the scaling are in
[sensor-frontend.md](sensor-frontend.md); this section covers only what the PCB adds.

### J3 — boost MAP sensor, 3-pin

| Position (left to right) | Colour | Function |
|---|---|---|
| 1 | Black | GND |
| 2 | White | Signal, 0–5V |
| 3 | Red | 5V supply |

"Left to right" as defined for the power lead. The colours come from the harness; the JRP
manual has not been checked for this ([sensor-frontend.md](sensor-frontend.md) verification list).

- **5V sensor supply** comes from the buck through a **current limit** (resistor, polyfuse or
  load switch). A pinched sensor harness must not brown out the display.
- **Signal input**: the 2:1 divider from sensor-frontend.md, plus a series resistor and clamp
  on the ADS1115 side. The divider protects against 5V, but not against the signal wire
  shorting to 12V: 12V ÷ 2 = 6V, beyond the ADS1115 absolute maximum at 3.3V.
- **Ground**: the sensor ground returns directly to the ADS1115 ground (star point), not through
  the buck's switching current path.

### J4 — EGT K-type thermocouple, 2-pin

**Polarity does matter.** A thermocouple is a voltage source. Reversed, the firmware sees
temperature rises as *falls*: at idle it reads below ambient, and it goes further wrong as the
exhaust heats. The pins must be marked `T+` / `T−` on the silkscreen, and the probe's leads
identified. Common colour codes: ANSI yellow `+` / red `−`; IEC green `+` / white `−`. Confirm
against the probe actually fitted rather than assuming a standard. Two ways to identify the leads
on the probe itself: in a type K thermocouple the negative (alumel) conductor is magnetic, so a
magnet picks it out; or warm the tip and read the millivolt sign on a meter.

The copper connector here is the thermocouple's **cold junction**. That is correct, provided
the connector sits at the same temperature as the TMP1075 (U6), which measures that
temperature:

- Place J4 **immediately beside** U6, sharing a solid ground pour, away from the buck
  and its inductor.
- Everything upstream of J4 (probe to connector) stays K-type extension wire, as
  sensor-frontend.md already requires.
- Probe type is **unknown**: grounded (tip welded to its sheath) or insulated. A grounded probe
  bonds the thermocouple to the exhaust, and therefore to chassis ground, which adds a
  ground-offset path. Find out before finalising the input filtering.

## Mode selection — no switch needed

The original idea was a DIP switch choosing which sensor's value reaches the ESP32. With this
architecture there is nothing to switch:

- **Both sensors share one I2C bus** on header pins 6/7, at different addresses (ADS1115 `0x48`,
  TMP1075 `0x49` by design; the assembled board answers at `0x4F`). The firmware reads both on every cycle over the same two wires.
- **The ALERT line** (pin 8) is open-drain and driven only by the ADS1115.
- **Which value the gauge shows is already configuration**: `<source channel="boost">` or
  `<source channel="egt">` in the face XML ([gauge-config-schema.md](gauge-config-schema.md)).

So the same board becomes a boost or EGT gauge by loading a different face. Both channels stay
live, so a gauge can also send the other channel over telemetry, or show it on a second face.

A switch would be justified only if each sensor used its own analogue wire, like an internal ADC
pin, which [ADR 0001](adr/0001-external-i2c-sensor-frontend.md) rules out.

**Decided: J3 is always powered**, through its current limit, on every board (R8). An EGT gauge
simply leaves J3 unplugged. The PA header's pins sit inside a plastic shroud, and a short on the
sensor 5V trips the limit, not the display supply. So a live, unused connector costs nothing,
where a jumper would make boards non-identical.

Rear boards are therefore fully interchangeable. What makes a unit a boost or EGT gauge is the
face config stored on the display, which does not change when the rear board is swapped. If a
hardware role selector is ever wanted anyway, **no GPIO is left to read it with**, and all four
ADS1115 inputs are now in use.

## Board outline and layout

| Quantity | Value |
|---|---|
| Outline | Circle, 45mm diameter |
| Area | ≈1590mm² per side |
| Largest square inside it | ≈31.8mm × 31.8mm |
| Stack-up | 2-layer, 1.6mm (proposal) |

JST PA top-entry header bodies are `2.0mm × (pins − 1) + 4mm` wide, 5.3mm deep and 7.7mm tall
above the board (JST PA catalogue, p.8):

| Part | Width | Qty |
|---|---|---|
| 4-pin (J1, J2) | 10mm | 2 |
| 3-pin (J3) | 8mm | 1 |
| 2-pin (J4) | 6mm | 1 |

Four connectors total ~34mm of edge. The circumference is ~141mm, so they fit around the edge
with the wires leaving outward. Top-entry vs side-entry depends on how much depth there is behind
the display in the housing.

Layout priorities:

1. **Header position first** — everything else is placed around wherever the display's header
   actually is.
2. **Keep clear of the display board's rim features**: USB-C, buttons, the microSD slot and the
   battery connector must stay reachable, or at least not be crushed.
3. **Split noisy and quiet**: buck and inductor on one side; ADS1115, TMP1075 and J4 on the other.
4. **Strain relief**: harness pulls must not go into the 8-pin header's solder joints. Add a
   cable-tie slot or adhesive standoff.
5. **Assembly order**: the rear PCB is soldered to a board with a display on it. Keep tall and
   hot-to-solder parts where an iron can reach, or assemble the PCB first and solder the header
   last.

### 3D renders

KiCad 10 renders (`kicad-cli pcb render --quality high --floor`). Top and bottom are v0.2
(2026-11-23); the iso views are from 2026-11-03 and predate the test pads and C19:
[iso](rear-pcb/render-iso.png), [top](rear-pcb/render-top.png),
[bottom](rear-pcb/render-bottom.png), [underside iso](rear-pcb/render-iso-bottom.png). J6, the
8-pin header, is soldered from the underside with its body below the board, so its footprint stays
on F.Cu (the pinout is correct as placed) and only its 3D model is flipped (offset z −1.6mm,
rotated 180° about Y). L1 renders as bare pads because KiCad has no model for the
Bourns SRP7028A. U1 uses the stock `HSOP-8-1EP_3.9x4.9mm_P1.27mm_EP2.41x3.1mm.step`, because the
stock footprint's own model path names a file that doesn't exist.

![Rear PCB, iso view](rear-pcb/render-iso.png)

### Net classes

Defined in the KiCad project and assigned by net-name patterns. Widths are for JLCPCB 2-layer
1oz outer copper at about a 10°C rise (IPC-2152). Extra rules live in `map-and-egt-daughterboard.kicad_dru`.

| Class | Nets | Track | Clearance | Via | Why |
|---|---|---|---|---|---|
| Default | I2C, ALERT, FB, RT, ILIM, BOOT, dividers | 0.2 | 0.2 | 0.6/0.3 | Signal |
| Chain_12V | `Net-(J1-Pin_1..3)`: battery, ignition, spare pass-through | 1.0 | 0.3 | 0.8/0.4 | Whole daisy chain, up to 2A |
| Power_12V | `/IGN` (after the fuse), `/VIN_P` | 0.8 | 0.3 | 0.8/0.4 | ~0.9A, 3A until the fuse trips; sees surges |
| SW | `/SW` | 1.0 | 0.3 | none (rule) | ~3.8A peak; keep it short and on one layer |
| Power_5V | `/+5V` | 0.8 | 0.2 | 0.8/0.4 | 1.5A display feed |
| Power_5V_Smaller | `/+5V_ESP` | 0.5 | 0.2 | 0.8/0.4 | Same current, but has to fit U2's SC-70 pins; runs are a few mm |
| Power_Low | `/+3V3`, `/+5V_SNS` | 0.4 | 0.2 | 0.6/0.3 | ≤150mA |
| Analog | `/TC+`, `/TC_IN`, `Net-(U4-AIN?)` | 0.25 | 0.2 | 0.6/0.3 | Kept ≥1.5mm from `SW` (rule) |

GND stays in Default and is carried by fills on both layers, stitched with vias. Use two or more
vias wherever a power net changes layer.

### Routing review (2026-11-02)

Changes made, DRC clean afterwards (the two J6 silk-clipped-by-edge warnings were there before):

- **B.Cu GND pour added.** Only F.Cu had one, so the bottom layer was bare and every B.Cu signal
  (FB, AIN0, AIN1, TC_IN, +3V3, +5V) had no reference plane; the TVS and connector returns had to
  wind around the chain tracks through the F.Cu pour. 47 new stitching vias tie the pours together
  on a 3mm grid, kept out of courtyards, plus vias at C1/C2, C4/C5, C6 and D1 grounds.
- **U1 exposed pad**: six 0.6/0.3 thermal vias and a solid (not thermal-relief) zone connection;
  D1's ground pad is solid too, so a surge has a low-inductance path to both planes.
- **Chain GND**: a 1.0mm track now joins J1.4 and J2.4 like the other three chain pins, instead
  of relying on thermal spokes in the pour.
- **+5V layer changes** now use two 0.8/0.4 vias at each end of the B.Cu run, as the rule above says.

Part moves (2026-11-02, second pass), DRC: no errors, nothing unconnected:

- **H2 centred on the ESP header** (x = 166.5, the midpoint of J6 pins 1 and 8).
- **U6 and its decoupler C18 moved beside J4**, so the cold-junction sensor shares J4's corner and
  ground; a via under U6 ties its ground pins to the plane. R9/R10 moved to where R2/R3 were.
- **FB divider R2/R3 beside U1** (FB node ~8mm, was ~27mm); R2 senses +5V from the B.Cu trunk.
  R6 and D3 shifted to make room.
- **C11 at U4's AIN0 pin**; the I2C pull-ups R14-R16 shifted 2mm left for it.
- **Ignition tap** now runs J1.2 straight under J1.1 to TH1 instead of looping over J2.
- I2C, ALERT, 3V3, AIN0, AIN1 and the divider nets were rerouted by script; the bottom-layer
  ground pour's duplicate UUID from the first pass was fixed.
- **Silkscreen tidied (2026-11-03).** References and the `EGT` label moved clear of pads, other
  silk and the board edge; the crowded R2-R6 and U6 refs are 0.8mm text (the board minimum).
  DRC's only warnings are the two J6 outline segments clipped by the edge, as before.
- **Zone fill fixed (2026-11-03).** The previous pass refilled the pours without the project's
  netclasses, so 12V, chain and SW copper sat 0.2mm from ground instead of 0.3mm (53 DRC
  errors), and the +5V sense via was 0.6/0.3 instead of 0.8/0.4. Both corrected; refill from
  KiCad or with the project loaded, never from a scratch copy.

### Pre-order review (2026-11-23, v0.2)

DRC with schematic parity: no errors, nothing unconnected, no parity issues; the only warnings are
the two J6 silk segments clipped by the edge. ERC: no errors and one accepted warning (U2's ST
pin, an open-collector output, is tied to GND as its datasheet says, and the GND net carries a
PWR_FLAG; the project's pin map rates that pair a warning rather than an error).

- **Silkscreen:** `V0.2` and the date; `B I G` between J1 and J2 (battery, ignition, ground, at
  pins 1, 2 and 4); `+` and `-` over J4's T+ and T− pins; a pin legend on the bottom side.
- **C19** (100nF 0603) beside U4, feeding pin 8 through a via onto the B.Cu 3V3 track. C16 stays
  where 3V3 enters from J6; it had been U4's only decoupler, about 8mm of track away.
- **Test pads TP1–TP6** (IGN, +5V, 3V3, SDA, SCL, GND), labelled. TP3–TP6 double as the I2C
  expansion point ([rear-pcb-parts.md](rear-pcb-parts.md#test-pads-and-i2c-expansion)).
- **U6:** a track joins A1 (pad 6) to A2 (pad 5), so A1 no longer relies on the pour alone. v0.1
  answers at 0x4F, as if A1 and A2 were not grounded; check continuity from those pads to GND on
  a v0.1 board.
- **PWR_FLAGs** on GND, +3V3 and +5V, which cleared ERC's three "power pin not driven" errors.
- **Not changed:** C1/C2 stay 4–5mm from U1's VIN pin. Moving them closer means moving H1.
- **Production files** regenerated with the Fabrication Toolkit (`production/` is gitignored, so
  they exist only where they were generated). J1–J4 and J6 stay hand-soldered and out of the BOM;
  the LCSC numbers to have JLCPCB fit the PA headers are in [rear-pcb-parts.md](rear-pcb-parts.md#bill-of-materials).
- **Assembly rotation:** U1 and U6 carry an `FT Rotation Offset` field (270 and 90) because the
  toolkit's rotation table gave U1 no correction and matched U6 (VSSOP-8 3×3) to the wrong rule;
  JLCPCB's placement preview showed both 90° out. Regenerated `positions.csv` gives both 270°.
- **L1** changed to Sunltech SLO0630H150MTT (LCSC C182182, 15µH, Isat 5A) because the SRP7028A-150M
  was out of stock at JLCPCB (2026-12-07). The SRP7028A footprint is kept; check the pad fit
  against the SLO0630H drawing in JLCPCB's placement preview before paying.

## Open questions

| # | Question | Blocks |
|---|---|---|
| Q1 | ~~Header pin order~~ **Resolved:** pins 6/7/8 = GPIO16/17/18 | — |
| Q3 | ~~JRP connector family~~ **Resolved:** JST PA, top entry (owner, 2026-11-02) | — |
| Q4 | ~~"Left to right"~~ **Resolved:** leftmost wire, looking from the plug side while inserting, locating tabs up | — |
| Q5 | ~~EGT probe polarity~~ **Not a PCB question:** J4 is marked + and −; the probe's leads are identified when the harness is made (see *Verification*) | — |
| Q6 | ~~Display current~~ **Resolved:** design target 1.5A at 5V (owner); U2's rating is the ceiling | — |

No open questions remain. Q2 (header gender and position) and Q8 (depth behind the display) are
handled directly by the project owner during layout. Q7 (speaker) is out of scope: see requirement R7.

## Verification

- [x] Q1: header pins 6/7/8 = GPIO16/17/18 (confirmed by project owner; matches the upstream schematic)
- [x] The JRP leads use JST PA plugs (project owner, 2026-11-23)
- [x] Pin 1 orientation: v0.1 (XA) wired correctly in the car, and the PA/PH footprints keep its
  placement and rotation (180°) with pin 1 in the same spot, so v0.2 inherits it (owner, 2026-11-27)
- [ ] Mounting holes H1–H3 have not been checked against the display or housing; the owner adapts
  the 3D-printed parts to the board (2026-11-27)
- [ ] Before ordering, ideally: 12V from a current-limited bench supply on a v0.1 board. Its power
  stage (fuse, TVS, reverse-polarity diode, buck, U2) is the same circuit as v0.2's
- [ ] Harness: identify the EGT probe's + and − leads (type K negative is magnetic) and wire them to
  J4's + and −. Optionally check for tip-to-sheath continuity (grounded probe → consider fitting C16)
- [ ] Daisy chain: two boards, measure the drop across the first board at full chain current
- [ ] Reverse-polarity and over-voltage tests on the bench before any vehicle connection
