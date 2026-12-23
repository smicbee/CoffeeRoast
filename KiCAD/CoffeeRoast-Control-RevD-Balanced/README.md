# CoffeeRoast Control RevD Balanced — final routed candidate

> **Warning: back silkscreen of RevD Balanced boards made before this fix is wrong.**
> Affected: every board made from the Gerbers up to and including release package
> `jlcpcb-returned/..._Y15.zip` (the ordered batch). On the **back side**, the pin order inside each
> connector label is reversed. **Wire by the front silkscreen or the table below, never by the old back text,
> and check polarity with a meter.** The 24 V input J1 has **no series reverse-polarity protection**.
>
> | Connector | Pin 1 → last pin (front view, left → right) |
> |---|---|
> | J4 thermocouple | TC+, TC- |
> | J3 SSR | 3V3, SSR- |
> | J6 ESC | 24V, GND, PWM (GPIO10), GND |
> | J2 fan | 24V, FAN- |
> | J1 24 V input | 24V, GND |
>
> Seen from the back, the left-to-right order is mirrored. The current sources print one label per pad on
> both sides (`tools/terminal_labels.py --check`). Boards made from them have not been manufactured or inspected yet.

RevD is a **separate final routed candidate** derived from the exact RevC UltraCompact circuit and footprints. It keeps the **96 × 60 mm, two-layer** board outline but distributes the functional blocks more evenly over the usable area.

The proven RevC project remains untouched.

## What changed

- Thermocouple/MAX6675 block moved upward and opened out.
- SSR and fan-driver support parts use more of the centre-left area instead of crowding the bottom edge.
- RESET/BOOT controls and probes have clearer service access.
- USB-C remains on the top edge. J5 is rotated 180° so the XKB `Product Edge`/mating face is exactly at board `y = 0`; the fine SMT tail row is inboard at `y = 7.345 mm`. Field wiring remains grouped along the bottom edge.
- ESP32-S3-WROOM-1 moved to the top edge; the physical antenna front is exactly flush with `y = 0`.
- The on-board antenna keepout is now **48 × 6.2 mm**: Espressif's 18 × 6.2 mm antenna area plus conservative 15 mm side clearances; forward clearance lies outside the PCB.
- Buck converter moved upward into the recovered right-hand area.
- SSR, ESC/PWM, fan and 24 V field pads are distributed farther apart along the bottom edge.
- Front and back silkscreen identify the functional blocks, including USB/ESD, MAX6675 thermocouple front-end, SSR driver, 10 V gate supply, fan driver/MOSFET, ESP32-S3, antenna keepout and 24 V-to-3.3 V buck stage.
- Three compact, unpopulated 1.27 mm headers reserve the future local user interface without changing firmware:
  - `J7` digital microphone: 3V3, GND, BCLK, WS, DATA, SEL;
  - `J8` I2C LCD: 3V3, GND, SDA, SCL, INT, RST;
  - `J9` four-button panel: GND, BTN1, BTN2, BTN3, BTN4, optional 3V3.
- All three future UI connectors are explicitly 3.3 V interfaces. They are hardware reservations only; pin initialization, I2S/I2C drivers, pull-ups and button handling are not implemented in software yet.
- J7–J9 now use horizontal pad rows. Every pin function is printed immediately beside its pad with 90-degree text on both board sides, and each complete MIC/LCD/BUTTONS group is enclosed by its own silkscreen frame.
- Board remains SELV/low voltage only; 230 VAC stays outside the PCB.

## Final verification state

RevD is fully routed as a reproducible two-layer manufacturing candidate:

- board outline: **96 × 60 mm**
- copper layers: **F.Cu + B.Cu only**
- full routed DRC: **0 violations**
- unconnected items: **0**
- schematic ERC: **0 violations**
- schematic/PCB parity: **0 issues**
- orientation/polarity audit: **PASS, 32 functional references asserted**
- routing angle audit: **0 non-45°/90° segments**
- `+24V_RAW` and `FAN_NEG`: **1.0 mm throughout, no vias**
- USB D+/D- total-length skew: **5.694 mm** (short USB Full-Speed path; electrically negligible timing skew)
- top/bottom/combined routing renders: `render/final-routing/`
- detailed audit: `docs/orientation_and_mechanical_audit.md`

The local fabrication package is generated under `production/partial-smd-pcba/` and contains Gerber, drill, BOM, CPL, DNP/HAND lists and zero-finding QA reports. It is locally order-ready, but checkout remains blocked until the live assembler preview confirms package identity, Pin 1/polarity, placement, current stock and enclosure fit.

## Reproduce and verify the final route

From this directory with KiCad/pcbnew 9.0.8:

```bash
python3 -m pip install -r tools/requirements.txt
python3 tools/add_ui_connectors_to_schematic.py
/usr/bin/python3 tools/build_balanced_revd.py
/usr/bin/python3 tools/finalize_routing.py
/usr/bin/python3 tools/audit_orientation_sensitive_parts.py
/usr/bin/python3 tools/audit_final_routing.py
kicad-cli pcb drc --severity-all --format json \
  --all-track-errors --schematic-parity \
  -o qa/placement-ui-parity-drc.json CoffeeRoast-Control-RevD-Balanced.kicad_pcb
kicad-cli sch erc --format json \
  -o qa/erc-ui.json CoffeeRoast-Control-RevD-Balanced.kicad_sch
/usr/bin/python3 tools/render_routing_preview.py
/usr/bin/python3 tools/prepare_partial_pcba_package.py
```

The final-routing script is idempotent by default once revision `D-FINAL` is present. Pass `--force` only for a deliberate full regeneration. It uses the SHA-256-pinned Freerouting 2.2.4 engine, pre-routes the fine-pitch USB VBUS and MCU-side D+ constraints, preserves 1.0 mm critical-current classes, removes exact SES duplicates, adds both GND planes and marks the result `D-FINAL`.

The detailed UI pin map, including physical pad coordinates, is in `docs/ui_expansion_connectors.csv`. The 1.27 mm headers remain `HAND/DNP` placeholders until the display, microphone module and enclosure cable scheme are selected.

## Electrical simulation

A reproducible block-level electrical simulation is in `sim/`. It covers the 24 V-to-3.3 V buck power stage, feedback corners, fan MOSFET loss, 10 V gate-supply budget, 24 V PSU loading, input bulk capacitance, USB CC current and an external SSR-input sweep. See `sim/README.md` for results and explicit model limits.
