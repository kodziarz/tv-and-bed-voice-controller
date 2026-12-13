/*
 * bed.h - bed solenoids via 4x LR7843 MOSFET modules.
 * Each move runs for a fixed time and switches off automatically.
 * Opposite directions of one axis are never energised together.
 */
#pragma once

#include <stdint.h>

typedef enum { BED_AXIS_BED = 0, BED_AXIS_BACK = 1 } bed_axis_t;
typedef enum { BED_DIR_UP = 0, BED_DIR_DOWN = 1 } bed_dir_t;

/* Drive all MOSFET gates low. Call first thing in app_main. */
void bed_outputs_safe(void);
void bed_init(void);
void bed_move(bed_axis_t axis, bed_dir_t dir, uint32_t seconds);
void bed_move_ms(bed_axis_t axis, bed_dir_t dir, uint32_t ms);
const char *bed_output_name(bed_axis_t axis, bed_dir_t dir);
void bed_stop_all(void);
/* bit0 bed up, bit1 bed down, bit2 back up, bit3 back down */
int bed_active_mask(void);
