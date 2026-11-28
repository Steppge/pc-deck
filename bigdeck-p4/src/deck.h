#pragma once

#include <lvgl.h>

// The Big-Deck: deck of the PC-Deck app (F:\VisualCode\PC-Deck), same line protocol as Deck 1/2 over the console
// UART (USB-C "UART", CH340) and over the home network (TCP 5555, search UDP 5556).
// The console is read here as well: lines starting with a lower case letter go to the console handler.

enum deck_link_t { Link_None, Link_Usb, Link_Wifi };

void deck_begin (void (*console)(char *line));
void deck_poll (void);                  // protocol, network, encoder; from loop()
void deck_ui (lv_obj_t *root, int y);   // the deck page below the status bar, also sets the backlight
deck_link_t deck_link (void);           // how the PC-Deck app talks to the deck now
bool deck_dimmed (void);                // dimmed: the next touch only wakes
void deck_report (void);                // console "status": id, pairing, layout
