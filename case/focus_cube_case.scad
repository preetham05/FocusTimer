/*
 * Focus Cube ("Wuerfel") 3D-Printable Enclosure (OpenSCAD)
 *
 * Designed for:
 *   1. WeAct Studio 1.54" E-Paper Module (200x200, SSD1681)
 *      - PCB outline: 48.0 x 33.0 mm (with tolerance: 48.8 x 33.8 mm)
 *      - Active screen area: 27.6 x 27.6 mm (window: 28.6 x 28.6 mm)
 *      - M2 mounting holes: 43.0 x 28.0 mm spacing
 *   2. 2x R13-507 16mm Self-Resetting Pushbutton Switches
 *      - Thread: M16.0 x 1.0 (hole diameter: 16.2 mm)
 *      - Anti-rotation D-flat width: 15.0 mm (15.2 mm with print tolerance)
 *      - Bezel OD: 19.0 mm
 *      - Internal depth required: 13.5 mm body + 5.8 mm terminals = 19.3 mm
 *   3. GY-521 MPU-6050 6-DOF IMU Module
 *      - PCB outline: 21.2 x 16.4 mm, mounted flat on the bottom lid center
 *        so the Gyro Z-axis is vertical when the cube rests on a desk.
 *   4. ESP32-S3-DevKitC-1 (WROOM-1) Board
 *      - Mounted on the bottom lid with rear USB-C UART port cutout.
 *
 * Usage in OpenSCAD:
 *   - Set `part_to_render = "all"` to preview both parts side-by-side
 *   - Set `part_to_render = "body"` to export the main cube shell STL
 *   - Set `part_to_render = "lid"`  to export the bottom base lid STL
 */

$fn = 64;

/* ---------------- Render Selection ---------------- */
part_to_render = "all"; // "all", "body", or "lid"

/* ---------------- Main Cube Dimensions (mm) ---------------- */
cube_size       = 76.0; // Outer cube width/depth/height (mm)
wall            = 3.0;  // Wall thickness (mm)
corner_r        = 4.0;  // Rounded edge radius (mm)
lid_thick       = 3.0;  // Bottom lid thickness (mm)

/* ---------------- WeAct Studio 1.54" E-Paper Dimensions ---------------- */
epd_pcb_w       = 33.8; // 33.0 mm PCB width + 0.8 mm clearance
epd_pcb_h       = 48.8; // 48.0 mm PCB height + 0.8 mm clearance
epd_win_w       = 28.6; // 27.6 mm active area + 1.0 mm margin
epd_win_h       = 28.6;
epd_hole_dx     = 28.0; // M2 hole horizontal spacing
epd_hole_dy     = 43.0; // M2 hole vertical spacing
epd_front_wall  = 1.6;  // Thin wall in front of PCB so screen sits near surface

/* ---------------- R13-507 16mm Pushbutton Dimensions ---------------- */
btn_dia         = 16.3; // 16.0 mm thread + 0.3 mm print clearance
btn_flat_w      = 15.2; // 15.0 mm D-flat width + 0.2 mm print clearance
btn_spacing     = 28.0; // Center-to-center spacing for the 2 buttons (bezel is 19 mm)
btn_panel_thick = 2.4;  // Panel thickness at button nut area

/* ---------------- GY-521 MPU-6050 Dimensions ---------------- */
mpu_w           = 21.6; // 21.2 mm + clearance
mpu_d           = 16.8; // 16.4 mm + clearance
mpu_hole_dist   = 15.5; // 2x mounting holes along long edge

/* ---------------- ESP32-S3-DevKitC Dimensions ---------------- */
esp_w           = 26.0; // 25.4 mm + 0.6 mm clearance
esp_l           = 65.0; // Board length

/* ---------------- Battery & Charger Dimensions ---------------- */
bat_w           = 35.0; // 103450 / 803450 LiPo width (34 mm + 1.0 mm clearance)
bat_l           = 52.0; // 103450 LiPo length (50 mm + 2.0 mm clearance)
bat_wall_h      = 10.0; // Retention wall height for LiPo pouch
tp4056_w        = 17.6; // TP4056 / USB-C charger module width (17.2 mm + clearance)
tp4056_l        = 28.5; // TP4056 module length
sw_slot_w       = 9.4;  // Mini SPDT slide switch actuator slot width
sw_slot_h       = 4.4;  // Mini SPDT slide switch actuator slot height

/* ---------------- Helper Modules ---------------- */

// Rounded cube centered in X and Y, starting at Z = 0
module rounded_box(w, d, h, r) {
    hull() {
        for (x = [-w/2 + r, w/2 - r])
            for (y = [-d/2 + r, d/2 - r])
                translate([x, y, r]) {
                    sphere(r = r);
                    cylinder(r = r, h = h - 2*r);
                    translate([0, 0, h - 2*r]) sphere(r = r);
                }
    }
}

// R13-507 16mm panel cutout with 15mm double-D anti-rotation flats
module r13_507_cutout(h_cut) {
    intersection() {
        cylinder(d = btn_dia, h = h_cut, center = true);
        cube([btn_dia + 2, btn_flat_w, h_cut + 2], center = true);
    }
}

/* ---------------- 1. Main Cube Shell ---------------- */
module focus_cube_body() {
    difference() {
        // Outer shell
        rounded_box(cube_size, cube_size, cube_size, corner_r);

        // Hollow interior (open at the bottom Z = 0 for the lid)
        translate([0, 0, -0.1])
            cube([cube_size - 2*wall, cube_size - 2*wall, cube_size - wall + 0.1], center = false)
            ; // replaced below with centered translate
        translate([-(cube_size - 2*wall)/2, -(cube_size - 2*wall)/2, -0.1])
            cube([cube_size - 2*wall, cube_size - 2*wall, cube_size - wall + 0.1]);

        // Bottom lip recess for flush lid
        translate([-(cube_size - 2*wall + 2.4)/2, -(cube_size - 2*wall + 2.4)/2, -0.1])
            cube([cube_size - 2*wall + 2.4, cube_size - 2*wall + 2.4, lid_thick + 0.1]);

        /* --- Front Face (-Y): WeAct 1.54" E-Paper Window & PCB Pocket --- */
        // Active viewing window (28.6 x 28.6 mm) with outer chamfer
        translate([0, -cube_size/2, cube_size/2 + 3])
            rotate([90, 0, 0]) {
                cube([epd_win_w, epd_win_h, wall * 3], center = true);
                // 45-degree front bezel chamfer
                translate([0, 0, wall/2])
                    hull() {
                        cube([epd_win_w, epd_win_h, 0.1], center = true);
                        translate([0, 0, 1.8])
                            cube([epd_win_w + 3.6, epd_win_h + 3.6, 0.1], center = true);
                    }
            }

        // Internal pocket so WeAct PCB sits 1.6 mm behind the front face
        translate([-epd_pcb_w/2, -cube_size/2 + epd_front_wall, cube_size/2 + 3 - epd_pcb_h/2])
            cube([epd_pcb_w, wall + 1.0, epd_pcb_h]);

        /* --- Top Face (+Z): 2x R13-507 16mm Pushbutton Cutouts --- */
        for (bx = [-btn_spacing/2, btn_spacing/2]) {
            translate([bx, 0, cube_size - wall/2])
                r13_507_cutout(wall + 4);

            // Internal nut counterbore (thins wall to 2.4 mm for M16 nut)
            translate([bx, 0, cube_size - wall - 0.1])
                cylinder(d = 22.0, h = (wall - btn_panel_thick) + 0.1);
        }

        /* --- Rear Face (+Y): USB-C Port Slots, Power Slide Switch & Status LED --- */
        // ESP32-S3 USB-C UART cutout (left rear)
        translate([-24, cube_size/2 - wall - 1, lid_thick + 4.5])
            cube([12.0, wall + 3, 6.5]);

        // TP4056 Battery Charger USB-C cutout (right rear)
        translate([9, cube_size/2 - wall - 1, lid_thick + 3.5])
            cube([11.0, wall + 3, 6.0]);

        // Power On/Off SPDT slide switch slot (center rear)
        translate([-sw_slot_w/2, cube_size/2 - wall - 1, lid_thick + 14.0])
            cube([sw_slot_w, wall + 3, sw_slot_h]);

        // 3.2 mm hole for status LED
        translate([22, cube_size/2, lid_thick + 16])
            rotate([90, 0, 0])
                cylinder(d = 3.4, h = wall * 3, center = true);
    }

    /* --- Internal M2 Standoffs on Front Wall for WeAct 1.54" E-Paper PCB --- */
    for (sx = [-epd_hole_dx/2, epd_hole_dx/2])
        for (sz = [-epd_hole_dy/2, epd_hole_dy/2])
            translate([sx, -cube_size/2 + wall, cube_size/2 + 3 + sz])
                rotate([-90, 0, 0])
                    difference() {
                        cylinder(d = 4.6, h = 2.5);
                        translate([0, 0, -0.1]) cylinder(d = 1.8, h = 2.8); // M2 self-tap
                    }

    /* --- 4x Corner M3 Screw Bosses for the Bottom Lid --- */
    boss_offset = cube_size/2 - wall - 3.5;
    for (cx = [-boss_offset, boss_offset])
        for (cy = [-boss_offset, boss_offset])
            translate([cx, cy, lid_thick])
                difference() {
                    cylinder(d = 7.0, h = 10.0);
                    translate([0, 0, -0.1]) cylinder(d = 2.7, h = 8.5); // M3 self-tap
                }
}

/* ---------------- 2. Bottom Base Lid (Holds MPU-6050 & ESP32-S3) ---------------- */
module focus_cube_lid() {
    lid_w = cube_size - 2*wall + 2.0; // 0.2 mm per side clearance in lip recess

    difference() {
        union() {
            // Base plate
            translate([-lid_w/2, -lid_w/2, 0])
                cube([lid_w, lid_w, lid_thick]);

            // Inner alignment lip
            inner_w = cube_size - 2*wall - 0.4;
            difference() {
                translate([-inner_w/2, -inner_w/2, lid_thick])
                    cube([inner_w, inner_w, 2.5]);
                translate([-(inner_w - 4)/2, -(inner_w - 4)/2, lid_thick - 0.1])
                    cube([inner_w - 4, inner_w - 4, 2.7]);
                // Cut corner reliefs for the 4 screw bosses
                boss_offset = cube_size/2 - wall - 3.5;
                for (cx = [-boss_offset, boss_offset])
                    for (cy = [-boss_offset, boss_offset])
                        translate([cx, cy, lid_thick - 0.1])
                            cylinder(d = 9.0, h = 3.0);
            }

            /* --- Center Flat Cradle for GY-521 MPU-6050 (Gyro Z Vertical) --- */
            // Raised 3 mm standoffs + perimeter retention frame at (0, 5)
            translate([0, 6, lid_thick]) {
                difference() {
                    translate([-(mpu_w + 3)/2, -(mpu_d + 3)/2, 0])
                        cube([mpu_w + 3, mpu_d + 3, 4.0]);
                    translate([-mpu_w/2, -mpu_d/2, 1.5])
                        cube([mpu_w, mpu_d, 3.0]);
                    // Pin header clearance trough
                    translate([-mpu_w/2 + 1, -mpu_d/2 + 1, -0.1])
                        cube([mpu_w - 2, 4.0, 2.0]);
                }
                // 2x M2.5 mounting posts for GY-521 holes
                for (mx = [-mpu_hole_dist/2, mpu_hole_dist/2])
                    translate([mx, mpu_d/2 - 2.5, 0])
                        difference() {
                            cylinder(d = 4.5, h = 3.0);
                            translate([0, 0, -0.1]) cylinder(d = 2.2, h = 3.2);
                        }
            }

            /* --- Side Rails for ESP32-S3-DevKitC-1 (Left Side) --- */
            translate([-18, -lid_w/2 + 4, lid_thick]) {
                // Left rail
                translate([-esp_w/2 - 2, 0, 0]) cube([2.0, esp_l, 5.0]);
                // Right rail
                translate([esp_w/2, 0, 0])      cube([2.0, esp_l, 5.0]);
            }

            /* --- 3.7V LiPo Battery Tray (103450 / 803450, Right-Front) --- */
            translate([13, -lid_w/2 + 4, lid_thick]) {
                difference() {
                    translate([-(bat_w/2 + 1.8), 0, 0])
                        cube([bat_w + 3.6, bat_l + 2.0, bat_wall_h]);
                    // Inner battery pocket
                    translate([-bat_w/2, 1.6, -0.1])
                        cube([bat_w, bat_l, bat_wall_h + 0.5]);
                    // Wire exit & strap relief slots
                    translate([-bat_w/2 - 2.5, bat_l - 8, 2.0])
                        cube([4.0, 8.0, bat_wall_h]);
                }
            }

            /* --- TP4056 USB-C Charger + Boost Module Cradle (Right-Rear) --- */
            translate([14.5, lid_w/2 - tp4056_l - 2.5, lid_thick]) {
                difference() {
                    translate([-(tp4056_w/2 + 1.6), 0, 0])
                        cube([tp4056_w + 3.2, tp4056_l, 4.5]);
                    translate([-tp4056_w/2, -0.1, 1.2])
                        cube([tp4056_w, tp4056_l + 0.5, 4.0]);
                }
            }
        }

        // 4x M3 clearance holes in corners
        boss_offset = cube_size/2 - wall - 3.5;
        for (cx = [-boss_offset, boss_offset])
            for (cy = [-boss_offset, boss_offset]) {
                translate([cx, cy, -0.1]) cylinder(d = 3.4, h = lid_thick + 3.0);
                translate([cx, cy, -0.1]) cylinder(d1 = 6.5, d2 = 3.4, h = 1.8); // countersink
            }
    }
}

/* ---------------- Render Output ---------------- */
if (part_to_render == "body") {
    // Print upside-down (top face on build plate) for zero supports!
    translate([0, 0, cube_size]) rotate([180, 0, 0]) focus_cube_body();
} else if (part_to_render == "lid") {
    focus_cube_lid();
} else {
    focus_cube_body();
    translate([cube_size + 15, 0, 0]) focus_cube_lid();
}
