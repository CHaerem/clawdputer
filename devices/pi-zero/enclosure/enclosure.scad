// Mini-Game-Boy-Color enclosure — MINIMAL portrait, hugging the stack.
//
// Priority: smallest possible body over exact GBC proportions. The body
// hugs the 65x30 PCB stack (the hard floor) + walls, so the near-square
// panel fills most of the face width — which actually reads more "GBC screen
// fills the face" while being tiny. ~37 x 74 x 25 mm (vs original 78x133.5).
//
// Views: closed | product | shell
include <params.scad>

view = "product";

// ---- minimal body: board 65x30 + clearance + walls ----------------------
wall2   = 2.0;
clear   = 0.6;
gbc_w   = pcb_d + 2*clear + 2*wall2 + 0.4;   // ~ 30 + hug  -> ~37.6
gbc_h   = pcb_w + 2*clear + 2*wall2 + 0.4;   // ~ 65 + hug  -> ~72.6
gbc_dep = 25;
edge_r  = 3;
top_r   = 6;
bot_r   = 10;
face_t  = 2.2;

// ---- screen: bezel hugs the panel; LCD centred, fills most of the width --
lcd_w = disp_aw;  lcd_h = disp_ah;            // ~28.8 x 33.6
bz_w = lcd_w + 3;  bz_h = lcd_h + 3;  bz_r = 2.5;  bz_recess = 1.0;
bz_cx = gbc_w/2;  bz_cy = gbc_h*0.655;
bz_x = bz_cx - bz_w/2;  bz_y = bz_cy - bz_h/2;
lcd_x = bz_cx - lcd_w/2;  lcd_y = bz_cy - lcd_h/2;

// ---- controls (lower face), scaled down for the tiny body ----------------
dpad_pos = [gbc_w*0.28, gbc_h*0.28];
a_pos    = [gbc_w*0.73, gbc_h*0.31];
b_pos    = [gbc_w*0.58, gbc_h*0.24];
ss_l     = [gbc_w/2 - 6, gbc_h*0.145];
ss_r     = [gbc_w/2 + 6, gbc_h*0.145];
spk_org  = [gbc_w*0.70, gbc_h*0.07];

// ---- body solid ---------------------------------------------------------
module gbc_sil() hull() {
    translate([bot_r,         bot_r        ]) circle(bot_r);
    translate([gbc_w - bot_r, bot_r        ]) circle(bot_r);
    translate([top_r,         gbc_h - top_r]) circle(top_r);
    translate([gbc_w - top_r, gbc_h - top_r]) circle(top_r);
}
module rrect(w, h, r) hull() for (x=[r,w-r]) for (y=[r,h-r]) translate([x,y]) circle(r);
module gbc_body() translate([0,0,edge_r]) minkowski() {
    linear_extrude(gbc_dep - 2*edge_r) offset(-edge_r) gbc_sil();
    sphere(r = edge_r, $fn = 16);
}

// ---- cutouts ------------------------------------------------------------
zc = gbc_dep + 2;  cut_h = face_t + 6;
module thru(p, d) translate([p[0],p[1],zc]) rotate([180,0,0]) cylinder(h=cut_h, d=d);
module dpad_cut(p) translate([p[0],p[1],zc]) rotate([180,0,0]) linear_extrude(cut_h) {
    square([10,3.4],center=true); square([3.4,10],center=true); }
module pill(p,a) translate([p[0],p[1], gbc_dep - face_t - 1]) rotate([0,0,a])
    linear_extrude(cut_h) hull() for (s=[-1,1]) translate([s*2.2,0]) circle(d=2.6);
module speaker(p) for (r=[0:2]) for (c=[0:2])
    thru([p[0] + c*2.2 + (r%2)*1.1, p[1] + r*2.2], 1.1);
module screen_recess() translate([bz_x, bz_y, gbc_dep - bz_recess])
    linear_extrude(bz_recess + 1) rrect(bz_w, bz_h, bz_r);

module face_cuts() {
    translate([lcd_x, lcd_y, gbc_dep - face_t - 1]) cube([lcd_w, lcd_h, cut_h]);
    dpad_cut(dpad_pos);
    thru(a_pos, 6); thru(b_pos, 6);
    pill(ss_l, -25); pill(ss_r, -25);
    speaker(spk_org);
    translate([gbc_w*0.30, gbc_h - 1.2, gbc_dep - 6]) cube([8, 4, 5], center=true);
}

module front_housing() difference() {
    gbc_body();
    translate([0,0,-1]) linear_extrude(gbc_dep - face_t + 1) offset(-wall2) gbc_sil();
    screen_recess();
    face_cuts();
}

// ---- cosmetic product render --------------------------------------------
fz = gbc_dep;
module cap(p,d,col) translate([p[0],p[1],fz-1]) color(col) cylinder(h=2.4, d=d);
module dpad_cap(col) translate([dpad_pos[0],dpad_pos[1],fz-1]) color(col)
    linear_extrude(2.4) { square([10.4,3.8],center=true); square([3.8,10.4],center=true); }
module pill_cap(p,col) translate([p[0],p[1],fz-1]) rotate([0,0,-25]) color(col)
    linear_extrude(2.0) hull() for (s=[-1,1]) translate([s*2.2,0]) circle(d=3.2);

module product() {
    color("#c9c9cf") front_housing();
    translate([bz_x, bz_y, fz - bz_recess])
        color("#0a0a0c") linear_extrude(bz_recess) rrect(bz_w, bz_h, bz_r);
    translate([lcd_x, lcd_y, fz - 0.4]) color("#3a4a40") cube([lcd_w, lcd_h, 1.0]);
    dpad_cap("#181818");
    cap(a_pos, 6.6, "#7a2f6e"); cap(b_pos, 6.6, "#7a2f6e");
    pill_cap(ss_l, "#4a4a4a"); pill_cap(ss_r, "#4a4a4a");
}

if (view == "closed") color("#c9c9cf") front_housing();
else if (view == "product") product();
else if (view == "shell") front_housing();

echo(str("BODY  W=", gbc_w, "  H=", gbc_h, "  D=", gbc_dep, " mm"));
