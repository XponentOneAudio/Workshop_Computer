// Inkblot: state shared between the two cores.
//
// Core 0 (main.cpp): ProcessSample at 48 kHz. Reads the panel, handles the
//   Launchpad's pad/button events and drives the outputs. It is the only
//   writer of everything in SharedState except the fields marked "core 1".
// Core 1 (launchpad.cpp): USB host. Pushes pad/button events into gEvents
//   and reads SharedState to work out what every Launchpad LED should show.
//
// This follows the split used by 116_Butter_Knife, which is proven on
// hardware: cheap UI decisions on core 0, all USB and LED traffic on core 1.

#pragma once

#include <stdint.h>

// ── Milestone 1: hardware check ──────────────────────────────────────
// The grid is an XY pad: column -> X, row -> Y (both 0..7).
// See README.md for what each control does in this build.

struct SharedState {
    // Written by core 0
    uint8_t  selX, selY;          // last pad pressed (0..7, y = 0 bottom)
    uint8_t  selValid;            // a pad has been pressed since power-up
    uint8_t  powerTest;           // switch held down: light every LED
    uint8_t  brightness;          // Launchpad brightness level 0..7
    uint64_t heldPads;            // bit (y*8 + x) set while that pad is held
    uint32_t heldButtons;         // bit n: top row 0..7 (CC 91..98),
                                  //        side 8..15 (CC 89..19, top first)
    uint8_t  lastVelocity;        // velocity of the last pad press
    uint32_t beat;                // internal-clock beat counter (logo flash)
    uint8_t  gate2;               // Pulse Out 2 latch, toggled by Capture MIDI

    // Written by core 1
    uint8_t  lpConnected;         // a Launchpad is enumerated
    uint8_t  lpProgrammer;        // it has confirmed Programmer mode
};

extern volatile SharedState gS;

// Brightness levels offered by Up/Down (Launchpad scale 0..127).
static const uint8_t kBrightnessLevels[8] = {16, 32, 48, 64, 80, 96, 112, 127};
#define DEFAULT_BRIGHTNESS_LEVEL 5   // 96, as in Launchpad Life

// ── Launchpad -> core 0 event queue (single producer, single consumer) ──
enum EventType : uint8_t {
    EV_PAD        = 1,   // d1 = note 11..88, d2 = velocity (0 = release)
    EV_BUTTON     = 2,   // d1 = CC number,   d2 = value     (0 = release)
    EV_DISCONNECT = 3,   // Launchpad unplugged
};

#define EVENT_QUEUE_SIZE 128   // power of two

struct EventQueue {
    volatile uint32_t buf[EVENT_QUEUE_SIZE];
    volatile uint32_t head;   // written by core 1
    volatile uint32_t tail;   // written by core 0
};

extern EventQueue gEvents;

static inline uint32_t PackEvent(uint8_t type, uint8_t d1, uint8_t d2)
{
    return (uint32_t)type | ((uint32_t)d1 << 8) | ((uint32_t)d2 << 16);
}

// Launchpad button numbering (Programmer mode)
#define CC_UP       91
#define CC_DOWN     92
#define CC_LEFT     93
#define CC_RIGHT    94
#define CC_SESSION  95
#define CC_NOTE     96
#define CC_CUSTOM   97
#define CC_CAPTURE  98   // Shift in Inkblot
#define LOGO_LED    99

// Side buttons, top (index 0) to bottom (index 7): CC 89, 79, ... 19
static inline int SideIndexFromCC(int cc) { return 8 - cc / 10; }
static inline int SideCC(int i)            { return (8 - i) * 10 + 9; }

// Button CC -> bit in heldButtons, or -1
static inline int ButtonBit(int cc)
{
    if (cc >= 91 && cc <= 98) return cc - 91;
    if (cc % 10 == 9 && cc >= 19 && cc <= 89) return 8 + SideIndexFromCC(cc);
    return -1;
}
