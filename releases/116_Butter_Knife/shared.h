#pragma once

// State shared between the two RP2040 cores.
//
//   Core 0 (ProcessSample, 48 kHz) owns ALL writes to gS. It runs the
//   clock, the sequencer and the UI logic, and transmits DIN/TRS MIDI.
//
//   Core 1 (USB host loop) talks to the Launchpad. It pushes raw pad and
//   button events into gEvents, and reads gS to work out which colour
//   each Launchpad LED should be.
//
// Because only core 0 writes gS, there is never a read-modify-write
// race. Core 1 may read a half-updated frame, but the LED renderer runs
// every few milliseconds, so a stale LED is corrected almost at once.

#include <stdint.h>

#define MAX_STEPS   32
#define NUM_LANES   16

enum Mode : uint8_t {
    MODE_SEQ   = 0,   // melodic step sequencer (piano roll)
    MODE_LIVE  = 1,   // live keyboard, notes sent at once
    MODE_LIVEQ = 2,   // live keyboard, notes quantised to the step grid
    MODE_DRUM  = 3,   // drum step sequencer + drum pads
};

enum Page : uint8_t {
    PAGE_NONE   = 0,
    PAGE_SOUND  = 1,  // program (instrument / kit) picker
    PAGE_LENGTH = 2,  // pattern length
    PAGE_SCALE  = 3,  // scale + root
};

struct SharedState {
    // ── Pattern ──────────────────────────────────────────────────────
    uint32_t seqNotes[MAX_STEPS][4];   // 128-bit note mask per step
    uint8_t  seqVel[MAX_STEPS];        // velocity per step
    uint32_t drumSteps[NUM_LANES];     // one bit per step
    uint32_t drumAccent[NUM_LANES];    // one bit per step
    uint16_t drumMute;                 // one bit per lane

    // ── Transport ────────────────────────────────────────────────────
    uint8_t  length;       // 1..32
    uint8_t  step;         // step currently playing
    uint8_t  playing;
    uint8_t  rec;
    uint8_t  extClock;     // 1 while following Pulse In 1

    // ── UI ───────────────────────────────────────────────────────────
    uint8_t  mode;         // Mode
    uint8_t  page;         // Page overlay
    uint8_t  seqPage;      // 0..3, eight steps per page
    uint8_t  drumPage;     // 0..1, sixteen steps per page
    int16_t  seqRowOffset; // scale degree shown on the bottom row
    int16_t  liveBase;     // MIDI note of bottom-left live pad
    uint8_t  scale;        // index into kScales
    uint8_t  root;         // 0..11
    uint8_t  melProgram;   // 0..127, channel 1
    uint8_t  drumProgram;  // 0..127, channel 10
    uint8_t  soundBank;    // 0..1, which half of the 128 programs is shown
    uint8_t  drumLane;     // selected lane 0..15
    uint8_t  clearHeld;

    // ── Activity, for lighting ───────────────────────────────────────
    uint32_t melSounding[4];   // melodic notes currently on (any source)
    uint16_t drumFlash;        // lanes currently sounding

    uint8_t  lpConnected;      // written by core 1
};

extern volatile SharedState gS;

// ── Launchpad → core 0 event queue (single producer, single consumer) ──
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

// ── Scales ───────────────────────────────────────────────────────────
struct Scale {
    uint8_t n;
    uint8_t deg[12];
};

static const Scale kScales[8] = {
    { 7, {0, 2, 4, 5, 7, 9, 11} },               // Major
    { 7, {0, 2, 3, 5, 7, 8, 10} },               // Natural minor
    { 7, {0, 2, 3, 5, 7, 9, 10} },               // Dorian
    { 7, {0, 2, 4, 5, 7, 9, 10} },               // Mixolydian
    { 7, {0, 2, 3, 5, 7, 8, 11} },               // Harmonic minor
    { 5, {0, 2, 4, 7, 9} },                      // Major pentatonic
    { 5, {0, 3, 5, 7, 10} },                     // Minor pentatonic
    { 12, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11} }, // Chromatic
};

// MIDI note for a scale degree (may fall outside 0..127; callers check).
static inline int DegreeToNote(int degree, int scale, int root)
{
    const Scale& s = kScales[scale];
    int oct = degree / s.n;
    int idx = degree % s.n;
    if (idx < 0) { idx += s.n; oct--; }
    return oct * 12 + s.deg[idx] + root;
}

static inline bool NoteInScale(int note, int scale, int root)
{
    const Scale& s = kScales[scale];
    int pc = ((note - root) % 12 + 12) % 12;
    for (int i = 0; i < s.n; i++)
        if (s.deg[i] == pc) return true;
    return false;
}

static inline bool MaskTest(const volatile uint32_t* m, int note)
{
    return (m[note >> 5] >> (note & 31)) & 1u;
}

// General MIDI percussion notes, one per drum lane. Lanes 0-3 sit on
// the bottom row of the 4x4 drum pad block.
static const uint8_t kDrumNotes[NUM_LANES] = {
    36, // Kick
    38, // Snare
    42, // Closed hat
    46, // Open hat
    39, // Clap
    37, // Rim / side stick
    41, // Low tom
    45, // Mid tom
    48, // Hi-mid tom
    50, // High tom
    49, // Crash
    51, // Ride
    44, // Pedal hat
    56, // Cowbell
    54, // Tambourine
    70, // Maracas
};

#define MEL_CHANNEL   0   // MIDI channel 1
#define DRUM_CHANNEL  9   // MIDI channel 10
