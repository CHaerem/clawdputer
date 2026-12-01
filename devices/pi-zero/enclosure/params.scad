// Parametric dimensions for the pi-zero "mini GBA" enclosure.
//
// Single source of truth — components.scad and enclosure.scad both
// include this. Values tagged // VERIFY are nominal/derived and must be
// confirmed against the physical boards + bought buttons before printing.
// Nothing here is final until the RMA Whisplay panel and the MCP23017 +
// tactile switches are in hand and measured.

// ---------------------------------------------------------------------------
// PCB footprints (Pi Zero family share 65 x 30 with the same hole pattern)
// ---------------------------------------------------------------------------
pcb_w        = 65;     // long edge (X)
pcb_d        = 30;     // short edge (Y)
pi_pcb_t     = 1.4;    // Pi Zero 2 W board thickness
whisplay_t   = 1.6;    // VERIFY
pisugar_t    = 1.6;    // PiSugar 3 board thickness // VERIFY

// Pi Zero mounting holes: 58 x 23 grid, 3.5 mm inset, M2.5
hole_dx      = 58;
hole_dy      = 23;
hole_inset   = 3.5;
hole_d       = 2.75;   // M2.5 clearance

// ---------------------------------------------------------------------------
// Vertical stack (Z). PiSugar (with battery) is below the Pi; Whisplay sits
// above on the 40-pin header.
// ---------------------------------------------------------------------------
battery_t    = 9;      // VERIFY — 1200 mAh pouch under the PiSugar board
header_gap   = 8.5;    // 40-pin stacking header height (Pi top -> Whisplay bottom)
disp_glass_t = 2.5;    // display module height above the Whisplay PCB // VERIFY

// ---------------------------------------------------------------------------
// Display (Whisplay 1.69" ST7789P3, 240x280). Active area derived from a
// 1.69" diagonal at 6:7 aspect — VERIFY against the real panel.
// Board coords: active area runs disp_aw along Y (board width) and disp_ah
// along X (board length), sitting at one END of the 65 mm board.
// ---------------------------------------------------------------------------
disp_aw      = 28.8;   // VERIFY
disp_ah      = 33.6;   // VERIFY
disp_x_from_end = 4;   // VERIFY — gap from the board's "top" end to glass
disp_y_inset = (pcb_d - disp_aw) / 2;  // centered across the board width

// ---------------------------------------------------------------------------
// Enclosure (landscape GBA). The face is wider than the 65 mm board so the
// screen can sit centered with a D-pad zone left and A/B zone right. The
// board is placed so its screen lands at face center (board_x_off).
// ---------------------------------------------------------------------------
wall         = 2.0;    // shell wall thickness
floor_t      = 2.0;
corner_r     = 4;      // rounded corners
clearance    = 0.6;    // gap around boards inside the shell

button_zone_w = 26;    // width of each side button cluster (D-pad / A-B)
face_margin_y = 4;     // top/bottom margin around the board height

// derived interior + exterior
inner_w = pcb_w + 2*button_zone_w;          // D-pad | board(screen) | A-B
inner_d = pcb_d + 2*face_margin_y;
stack_h = battery_t + pisugar_t + pi_pcb_t + header_gap + whisplay_t + disp_glass_t;
inner_h = stack_h + 2*clearance;

ext_w = inner_w + 2*wall;
ext_d = inner_d + 2*wall;
ext_h = inner_h + 2*floor_t;

// board origin inside the shell (so the screen centers on the face)
board_x_off = button_zone_w;   // D-pad zone to the left of the board
board_y_off = face_margin_y;

// ---------------------------------------------------------------------------
// Buttons (PLACEHOLDER positions/sizes — re-fit when real switches arrive).
// All driven from an MCP23017 I2C expander, so positions are free of GPIO.
// 6 mm tactile through a printed cap: hole = cap shaft clearance.
// ---------------------------------------------------------------------------
btn_hole_d   = 4.0;    // printed button-cap shaft clearance // VERIFY
dpad_arm     = 6;      // d-pad cross arm length
dpad_gap     = 9;      // center-to-button spacing
ab_d         = 7;      // A/B cap diameter hole // VERIFY
ab_gap       = 13;     // A to B spacing

// face-relative centers of the two clusters
dpad_cx = wall + button_zone_w/2;
ab_cx   = ext_w - wall - button_zone_w/2;
cluster_cy = ext_d/2;

// rendering quality
$fa = 2;
$fs = 0.5;
