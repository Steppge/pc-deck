#pragma once

#include <lvgl.h>

// Bar at the top (STATUS_H): name and connection to the app on the left; WiFi, battery and clock on the right;
// at the right edge the key "CNC": held CNC_HOLD_MS it starts the CNC firmware in the other app slot.
void statusbar_create (lv_obj_t *root);
void statusbar_update (void);       // from loop(), redraws only what changed (at most once a second)
