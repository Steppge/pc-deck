#pragma once

// Two firmwares on the display, each in its own app slot of default_16MB.csv:
//   app0 (0x010000) CNC firmware of grblHAL-Plugin-Display, project name "grblhal-display-cnc"
//   app1 (0x650000) this Big-Deck firmware, project name "bigdeck-p4"
// The project name is in the image header (esp_app_desc_t), so each side checks the other slot before it
// switches. Switching writes otadata (esp_ota_set_boot_partition) and restarts; the bootloader then starts the
// other slot until the next switch. NVS and the file system are not touched.

#define APP_NAME        "bigdeck-p4"
#define APP_OTHER_NAME  "grblhal-display-cnc"

void app_console (const char *arg);     // console "app" (state of both slots), "app switch", "app switch force"
bool app_other_ok (void);               // the other slot holds a valid image of the CNC firmware
bool app_switch (bool force);           // to the other slot and restart; false (with a message) when not possible
