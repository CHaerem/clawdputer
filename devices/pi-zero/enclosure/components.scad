// Mock models of the components we already have, for fit-checking the
// enclosure. Simplified to footprint + the features that drive clearances
// (mounting holes, 40-pin header, display block, battery block, USB nubs).
// Not electrically/visually exact — dimensional references only.

include <params.scad>

module mounting_holes(t) {
    for (x = [hole_inset, pcb_w - hole_inset])
        for (y = [hole_inset, pcb_d - hole_inset])
            translate([x, y, -0.1]) cylinder(h = t + 0.2, d = hole_d);
}

module pcb_blank(t, col) {
    color(col) difference() {
        cube([pcb_w, pcb_d, t]);
        mounting_holes(t);
    }
}

// 40-pin 2x20 header footprint along the long edge nearest y=0
module header_block(h) {
    hdr_l = 20 * 2.54;
    color("#222") translate([(pcb_w - hdr_l)/2, 1.5, 0])
        cube([hdr_l, 5, h]);
}

// --- Pi Zero 2 W -----------------------------------------------------------
module pi_zero_2w() {
    pcb_blank(pi_pcb_t, "#2e7d32");
    // micro-USB + mini-HDMI nubs on the long edge at y=pcb_d (illustrative)
    color("#888") translate([12, pcb_d - 0.5, 0]) cube([8, 3, 3]);
    color("#888") translate([34, pcb_d - 0.5, 0]) cube([8, 3, 3]);
    header_block(2.5);   // soldered header base on top
}

// --- PiSugar 3 (board + 1200 mAh battery underneath) -----------------------
module pisugar3() {
    translate([0, 0, battery_t]) pcb_blank(pisugar_t, "#5e35b1");
    // battery pouch hanging below the board
    color("#c62828")
        translate([(pcb_w-58)/2, (pcb_d-26)/2, 0]) cube([58, 26, battery_t]);
}

// --- Whisplay HAT (board + display module on top) --------------------------
module whisplay_hat() {
    pcb_blank(whisplay_t, "#1a1a1a");
    // display module sitting at one END of the board (board "top")
    color("#0b0b3a")
        translate([pcb_w - disp_x_from_end - disp_ah, disp_y_inset, whisplay_t])
            cube([disp_ah, disp_aw, disp_glass_t]);
}

// --- Assembled stack -------------------------------------------------------
// z = 0 at the bottom of the battery. Returns nothing; draws in place.
function pisugar_top() = battery_t + pisugar_t;
function pi_bottom()   = pisugar_top() + 0.8;          // pogo-pin gap
function pi_top()      = pi_bottom() + pi_pcb_t;
function whisplay_bot()= pi_top() + header_gap;

module pcb_stack() {
    pisugar3();
    translate([0, 0, pi_bottom()])    pi_zero_2w();
    translate([0, 0, whisplay_bot()]) whisplay_hat();
}

// screen-window center in board coords (for the enclosure face cutout)
function screen_cx() = pcb_w - disp_x_from_end - disp_ah/2;
function screen_cy() = pcb_d/2;

// standalone preview when opened directly
pcb_stack();
