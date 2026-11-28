#pragma once

// Big-Deck firmware (app1). The board settings (encoder, battery, clock, time zone, console speed) come from
// display_config.h of the display project through pins.h, own values there in my_display_config.h.
//
// FW_VERSION counts this firmware; the deck protocol version for the app is DECK_FW in deck.cpp (43).
//   1.001  first stand-alone Big-Deck firmware, split off the display firmware at protocol 43 (2d18068)

#include "pins.h"

#define FW_NAME     "Big-Deck P4"
#define FW_VERSION  "1.001"

#define STATUS_H    60      // status bar at the top, the deck below (as in the display firmware)
