// SPDX-License-Identifier: GPL-3.0-or-later
// The settings overlay: a panel that slides in from the right of the GamePad's picture while a stream runs.
// It is drawn into the picture here, before the GamePad encode (while video plays the pad's own screen belongs to its
// decoder, so nothing can be drawn on the pad then), and it takes the GamePad's buttons while it is open (the console
// gets a controller at rest). Open and close: L3 + R3 + ZL + ZR held for half a second; B closes it too.
// One overlay, used from two threads: input and actions from the session's, drawing from the video thread.
#ifndef WUP_PS5_OVERLAY_H
#define WUP_PS5_OVERLAY_H
#include <stdint.h>
#include "config.h"

// cfg: the live settings (the overlay changes them in place); path: config.ini, for "Save as default".
void overlay_init(wup_config *cfg, const char *path);
// The GamePad's buttons now (WUPSTREAM_*). 1: the overlay has them (send the console a controller at rest).
int overlay_input(uint32_t buttons, double now);
// What has changed since the last call, for the session to apply.
typedef struct { int quality, sync, capture, gyro, encoder; } overlay_changes;   // (gyro: recalibrate; encoder: reopen it)
void overlay_take_changes(overlay_changes *out, double now);
// Two short status lines shown at the top of the panel.
void overlay_set_info(const char *line1, const char *line2);
// The gyro's calibration, for its row: 0 default axes, 1 calibrated, 2 calibrating.
void overlay_set_gyro(int state);
// Into an 854x480 I420 picture, if the overlay shows (call it for every picture that goes to the GamePad).
void overlay_draw(uint8_t *const planes[3], const int strides[3], double now);
int overlay_visible(double now);

#endif
