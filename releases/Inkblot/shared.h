// Inkblot: state shared between the two cores.
//
// Core 0 (main.cpp): ProcessSample at 48 kHz. Reads the panel, handles the
//   Launchpad's pad/button events, runs the clock and scenes, and drives the
//   outputs. It is the only writer of everything in SharedState except the
//   fields marked "core 1".
// Core 1 (launchpad.cpp): USB host. Pushes pad/button events into gEvents
//   and reads SharedState (and gScenes) to work out every Launchpad LED.
//
// This follows the split used by 116_Butter_Knife, which is proven on
// hardware: cheap UI decisions on core 0, all USB and LED traffic on core 1.

#pragma once

#include <stdint.h>

enum View : uint8_t { VIEW_SCENES = 0, VIEW_SETTINGS = 1 };

enum ClockState : uint8_t { CLK_INTERNAL = 0, CLK_EXTERNAL = 1, CLK_FROZEN = 2 };

enum Pulse1Role : uint8_t { P1_RESET = 0, P1_NEXT = 1, P1_RANDOM = 2 };

// Launch quantise options (DESIGN.md §8.1)
enum Quantise : uint8_t {
    Q_IMMEDIATE = 0, Q_BEAT, Q_2BEATS, Q_BAR, Q_2BARS, Q_4BARS, Q_END_OF_SCENE,
    Q_COUNT
};

#define NUM_TEMPO_PRESETS 8
static const uint16_t kTempoPresets[NUM_TEMPO_PRESETS] = {60, 80, 90, 100, 110, 120, 130, 140};

struct SharedState {
    // ── Written by core 0 ────────────────────────────────────────────
    uint8_t  view;               // View
    int8_t   playing;            // scene playing, -1 = stopped
    int8_t   queued;             // scene waiting to launch, -1 = none
    uint8_t  mutes;              // bit per lane (A B C D G1 G2)
    uint8_t  gates;              // bit 0 = G1 output high, bit 1 = G2
    uint8_t  shift;              // Capture MIDI held
    uint8_t  recordMode;         // switch up
    uint8_t  downHeld;           // switch held down (Down + pad = clear)
    uint8_t  review;             // a take just finished: all lanes play back
    uint8_t  armMask;            // lanes armed for recording (bit per lane)
    uint8_t  recState;           // RecState (recorder.h)
    int8_t   recScene;           // scene being armed / recorded
    uint8_t  canUndo;
    uint8_t  poolFull;           // the last take was cut short by memory
    uint8_t  poolPercent;        // recording memory in use, 0..100
    uint8_t  capacity;           // more takes of the current length that fit
    uint8_t  recLenIdx;          // Main knob in Record mode (kRecLengthBars)
    uint8_t  recStartIdx;        // X knob in Record mode (RecStart)
    uint8_t  overdubLevel;       // Y knob in Record mode, 0..7
    uint8_t  saveState;          // SaveState: written by core 0 (request) and core 1
    uint8_t  saveProgress;       // 0..100 while saving
    uint8_t  loadedSave;         // a save was loaded at power-up
    uint8_t  overlay;            // knob overlay on the top row: 0 none,
                                 // 1 length, 2 start, 3 overdub
    uint32_t heldButtons;        // bit n: top row 0..7 (CC 91..98),
                                 //        side 8..15 (CC 89..19, top first)
    uint64_t heldPads;           // bit (y*8 + x) set while that pad is held
    uint8_t  beatTick;           // 0..47 within the current beat
    uint8_t  clockState;         // ClockState

    // Settings (shown on the Settings view)
    uint8_t  clockSource;        // ClockSourceSetting (clock.h)
    uint8_t  ppqnIdx;            // index into kPpqnOptions
    uint8_t  quantise;           // Quantise
    uint8_t  tracking;           // Tracking
    uint8_t  stopMode;           // StopMode
    uint8_t  pulse1Role;         // Pulse1Role
    int8_t   tempoPreset;        // index into kTempoPresets, -1 = other
    uint8_t  brightness;         // Launchpad brightness level 0..7
    uint8_t  cvOutsCalibrated;   // EEPROM calibration present (Settings row 7)
    uint8_t  inputsCalibrated;

    // ── Written by core 1 ────────────────────────────────────────────
    uint8_t  lpConnected;        // a Launchpad is enumerated
    uint8_t  lpProgrammer;       // it has confirmed Programmer mode
};

extern volatile SharedState gS;

// Brightness levels (Launchpad scale 0..127).
static const uint8_t kBrightnessLevels[8] = {16, 32, 48, 64, 80, 96, 112, 127};
#define DEFAULT_BRIGHTNESS_LEVEL 7   // full: confirmed stable on Rev 1.1 (M1 test)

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
#define CC_UP       91   // tap tempo     (Shift: tempo +1)
#define CC_DOWN     92   // restart scene (Shift: tempo -1)
#define CC_LEFT     93   // previous scene
#define CC_RIGHT    94   // next scene
#define CC_SESSION  95   // Scenes view
#define CC_NOTE     96   // Lane Edit view (milestone 6)
#define CC_CUSTOM   97   // Settings view
#define CC_CAPTURE  98   // Shift
#define LOGO_LED    99

// Side buttons, top (index 0) to bottom (index 7): CC 89, 79, ... 19
// 0..5 = lanes A B C D G1 G2, 6 = STOP, 7 = UNDO
#define SIDE_STOP 6
#define SIDE_UNDO 7

// Save to flash (DESIGN.md §9). Core 0 sets REQUESTED; core 1 takes it
// to RUNNING, then OK or FAILED, and back to IDLE after showing the result.
enum SaveState : uint8_t { SAVE_IDLE = 0, SAVE_REQUESTED, SAVE_RUNNING, SAVE_OK, SAVE_FAILED };
static inline int SideIndexFromCC(int cc) { return 8 - cc / 10; }
static inline int SideCC(int i)            { return (8 - i) * 10 + 9; }

// Button CC -> bit in heldButtons, or -1
static inline int ButtonBit(int cc)
{
    if (cc >= 91 && cc <= 98) return cc - 91;
    if (cc % 10 == 9 && cc >= 19 && cc <= 89) return 8 + SideIndexFromCC(cc);
    return -1;
}
