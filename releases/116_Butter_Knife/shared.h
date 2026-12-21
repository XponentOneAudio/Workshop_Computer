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
    PAGE_PATTERN = 2, // pattern select, length, save / reload
    PAGE_SONG   = 5,  // pattern chain
    PAGE_SCALE  = 3,  // scale + root
    PAGE_MIX    = 4,  // volume, pan, reverb, bend range ... (MIDI CCs)
};

// ── Trig conditions (Elektron style) ─────────────────────────────────
// Every drum step and every melodic step has a condition. Index 0 means
// "always". The picker shows them in this order, eight per row.
enum CondType : uint8_t {
    COND_PROB,     // a = percent chance
    COND_RATIO,    // plays on loop a of every b
    COND_FILL,     // only while Fill is held
    COND_NFILL,    // only while Fill is not held
    COND_FIRST,    // only on the first loop after Play
    COND_NFIRST,   // every loop except the first
    COND_PRE,      // same result as the previous condition on this track
    COND_NPRE,     // opposite result to the previous condition
};

struct TrigCond {
    uint8_t type, a, b;
};

static const TrigCond kConds[] = {
    // Value row 1: probability
    {COND_PROB, 100, 0}, {COND_PROB, 88, 0}, {COND_PROB, 75, 0}, {COND_PROB, 63, 0},
    {COND_PROB, 50, 0},  {COND_PROB, 38, 0}, {COND_PROB, 25, 0}, {COND_PROB, 13, 0},
    // Value row 2: ratios
    {COND_RATIO, 1, 2}, {COND_RATIO, 2, 2}, {COND_RATIO, 1, 3}, {COND_RATIO, 2, 3},
    {COND_RATIO, 3, 3}, {COND_RATIO, 1, 4}, {COND_RATIO, 2, 4}, {COND_RATIO, 3, 4},
    // Value row 3
    {COND_RATIO, 4, 4}, {COND_RATIO, 1, 8}, {COND_FILL, 0, 0}, {COND_NFILL, 0, 0},
    {COND_FIRST, 0, 0}, {COND_NFIRST, 0, 0}, {COND_PRE, 0, 0}, {COND_NPRE, 0, 0},
};

#define NUM_CONDS ((int)(sizeof(kConds) / sizeof(kConds[0])))

// ── Parameter locks (Elektron style) ─────────────────────────────────
// Every drum step and every melodic step carries one of these. Each field
// is an index into the value list for that parameter; the defaults mean
// "no lock" (use the normal velocity, length, timing, no retrig).
struct StepLocks {
    uint8_t cond;    // kConds index, 0 = always
    uint8_t vel;     // 0 = default, 1..23 = locked velocity
    uint8_t len;     // 0 = default, else kLenEighths index
    uint8_t micro;   // 0..22, 11 = on the step; offset = (micro-11)/24 of a step
    uint8_t rprob;   // retrig chance: 0 = off, 1..23 → ~4..100 %
    uint8_t rnum;    // retrig triggers in total = rnum + 2
    uint8_t rrate;   // kRetrigRates index
};

// Tabs along the top row of the lock editor.
enum LockTab : uint8_t {
    LT_COND = 0, LT_VEL, LT_LEN, LT_MICRO, LT_RPROB, LT_RNUM, LT_RRATE, LT_CLEAR,
};

#define MICRO_ZERO      11
#define RNUM_DEFAULT    2      // 4 triggers
#define RRATE_DEFAULT   12     // 1/32 notes

// Note length in eighths of a step (a step is a 16th note).
static const uint16_t kLenEighths[24] = {
    0, 1, 2, 3, 4, 5, 6, 7,              // default, 1/8 .. 7/8 step
    8, 10, 12, 14, 16, 20, 24, 32,       // 1, 1.25, 1.5, 1.75, 2, 2.5, 3, 4 steps
    40, 48, 64, 96, 128, 192, 256, 384,  // 5, 6, 8, 12, 16, 24, 32, 48 steps
};

// Retrig rate as a note value: 1/1, 1/2 ... 1/80 (as on Elektron boxes).
static const uint8_t kRetrigRates[17] = {
    1, 2, 3, 4, 5, 6, 8, 10, 12, 16, 20, 24, 32, 40, 48, 64, 80,
};

static inline int LockTabCount(int tab)
{
    switch (tab) {
        case LT_COND:  return NUM_CONDS;
        case LT_MICRO: return 23;
        case LT_RRATE: return 17;
        case LT_CLEAR: return 0;
        default:       return 24;
    }
}

static inline int LockGet(const volatile StepLocks& l, int tab)
{
    switch (tab) {
        case LT_COND:  return l.cond;
        case LT_VEL:   return l.vel;
        case LT_LEN:   return l.len;
        case LT_MICRO: return l.micro;
        case LT_RPROB: return l.rprob;
        case LT_RNUM:  return l.rnum;
        case LT_RRATE: return l.rrate;
        default:       return 0;
    }
}

static inline void LockSet(volatile StepLocks& l, int tab, int v)
{
    uint8_t b = (uint8_t)v;
    switch (tab) {
        case LT_COND:  l.cond  = b; break;
        case LT_VEL:   l.vel   = b; break;
        case LT_LEN:   l.len   = b; break;
        case LT_MICRO: l.micro = b; break;
        case LT_RPROB: l.rprob = b; break;
        case LT_RNUM:  l.rnum  = b; break;
        case LT_RRATE: l.rrate = b; break;
        default: break;
    }
}

static inline void LockReset(volatile StepLocks& l)
{
    l.cond = 0; l.vel = 0; l.len = 0; l.micro = MICRO_ZERO;
    l.rprob = 0; l.rnum = RNUM_DEFAULT; l.rrate = RRATE_DEFAULT;
}

static inline bool LockAny(const volatile StepLocks& l)
{
    return l.cond || l.vel || l.len || l.micro != MICRO_ZERO || l.rprob;
}

static inline uint8_t LockVelocity(int idx) { return (uint8_t)((idx * 127 + 11) / 23); }
static inline int     LockRetrigPercent(int idx) { return (idx * 100 + 11) / 23; }

// ── MIX page ─────────────────────────────────────────────────────────
// Faders are 7 pads tall (rows 1-7); the top row holds switches/actions.
enum MixParam : uint8_t {
    MIX_VOLUME = 0,   // CC 7,   per channel
    MIX_PAN,          // CC 10,  per channel
    MIX_EXPRESSION,   // CC 11,  per channel
    MIX_REVERB,       // CC 91,  per channel (reverb send level)
    MIX_DECAY,        // CC 12,  global reverb decay
    MIX_BEND,         // RPN 0,  per channel, semitones
    MIX_TUNE,         // RPN 2,  per channel, semitones (signed)
    MIX_MASTER,       // SysEx device control: master volume, global
    MIX_NUM
};

struct ChanMix {
    uint8_t vol, pan, expr, rev, bend;
    int8_t  tune;
    uint8_t hold, sost;
};

// Seven fader positions per parameter (bottom → top).
static const int16_t kMixLevels[MIX_NUM][7] = {
    {0, 21, 42, 64, 85, 106, 127},   // volume
    {0, 21, 42, 64, 85, 106, 127},   // pan (centre = row 4)
    {0, 21, 42, 64, 85, 106, 127},   // expression
    {0, 21, 42, 64, 85, 106, 127},   // reverb send
    {0, 21, 42, 64, 85, 106, 127},   // reverb decay
    {0, 1, 2, 4, 7, 12, 24},         // bend range
    {-12, -7, -5, 0, 5, 7, 12},      // coarse tune (centre = row 4)
    {0, 21, 42, 64, 85, 106, 127},   // master volume
};

// ── Patterns ─────────────────────────────────────────────────────────
#define NUM_PATTERNS   16
#define SONG_MAX       32

struct Pattern {
    uint32_t  seqNotes[MAX_STEPS][4];        // 128-bit note mask per step
    uint8_t   seqVel[MAX_STEPS];             // velocity per step
    StepLocks seqLock[MAX_STEPS];
    uint32_t  drumSteps[NUM_LANES];          // one bit per step
    uint32_t  drumAccent[NUM_LANES];         // one bit per step
    StepLocks drumLock[NUM_LANES][MAX_STEPS];
    uint8_t   length;                        // 1..32
    uint8_t   reserved[3];
};

struct SongEntry {
    uint8_t pattern;   // 0..15
    uint8_t repeats;   // 1..64 loops of that pattern
};

// The pattern being played and edited.
static_assert(sizeof(Pattern) % 4 == 0, "patterns are copied a word at a time");
extern volatile Pattern gPat[NUM_PATTERNS];
#define PAT (gPat[gS.curPat])

// Work that core 0 hands to core 1 because it is slow (flash) or bulky
// (whole-pattern copies), so it never runs inside the 48 kHz interrupt.
enum JobType : uint8_t {
    JOB_NONE = 0,
    JOB_SAVE,          // write project to flash
    JOB_LOAD,          // read project from flash
    JOB_COPY,          // a = source pattern, b = destination
    JOB_CLEAR,         // a = pattern
};

// ── MIDI files ───────────────────────────────────────────────────────
// Four slots of 128 KB, just below the project area at the top of flash.
// The web editor converts a Standard MIDI File into a list of timed
// events (24 ticks per sequencer step = 96 per quarter note) and uploads
// it; the card plays it from flash in time with its own clock.
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (2u * 1024 * 1024)
#endif
#define PROJECT_REGION_SIZE (128u * 1024)
#define PROJECT_OFFSET      (PICO_FLASH_SIZE_BYTES - PROJECT_REGION_SIZE)
#define FILE_SLOTS          4
#define FILE_SLOT_SIZE      (128u * 1024)
#define FILE_BASE_OFFSET    (PROJECT_OFFSET - FILE_SLOTS * FILE_SLOT_SIZE)
#define FILE_MAGIC          0x31464B42u      // "BKF1"
#define FILE_TICKS_PER_STEP 24

struct FileHeader {
    uint32_t magic;
    uint32_t count;      // events
    uint32_t length;     // loop length in ticks (a whole number of steps)
    uint32_t checksum;   // FNV-1a over the events
    char     name[16];
};
struct FileEvent {
    uint32_t tick;
    uint8_t  status, d1, d2, pad;
};
static_assert(sizeof(FileHeader) == 32 && sizeof(FileEvent) == 8, "file layout");
#define FILE_MAX_EVENTS ((FILE_SLOT_SIZE - sizeof(FileHeader)) / sizeof(FileEvent))

struct SharedState {
    uint16_t drumMute;     // one bit per lane (global, not per pattern)

    // ── Transport ────────────────────────────────────────────────────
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
    uint8_t  fillHeld;

    // ── Drum sounds ──────────────────────────────────────────────────
    uint8_t  laneNote[NUM_LANES];              // MIDI note each drum lane plays

    // ── Patterns and song ────────────────────────────────────────────
    uint8_t  curPat;          // pattern playing / being edited
    int8_t   queuedPat;       // switch at the end of this loop (-1 = none)
    uint8_t  patHeld;         // pattern pad held on the Pattern page (+1, 0 = none)
    uint16_t patUsed;         // bit per pattern with any trigs (for the LEDs)
    SongEntry song[SONG_MAX];
    uint8_t  songLen;         // entries in use
    uint8_t  songPos;         // entry playing
    uint8_t  songRep;         // loops of that entry played so far
    uint8_t  songCursor;      // entry selected on the Song page (== songLen: append)
    uint8_t  songMode;        // 1 = play the chain
    uint8_t  songLoop;        // 1 = loop the chain, 0 = stop at the end

    // ── Flash ────────────────────────────────────────────────────────
    volatile uint8_t job;     // JobType, set by core 0, cleared by core 1
    uint8_t  jobA, jobB;
    uint8_t  saveArmed;       // first press of Save / Reload arms it
    uint8_t  loadArmed;
    uint8_t  flashResult;     // 0 = none, 1 = saved/loaded OK, 2 = failed (for LEDs)
    uint8_t  projectLoaded;   // settings came from flash: resend mix on init
    volatile uint8_t loadDone; // set by core 1 after a load, cleared by core 0

    // A step pad being held: the lock editor is shown over the half of
    // the grid that the held pad isn't in.
    uint8_t  holdActive;
    uint8_t  holdPickerLow;   // 1 = editor on rows 1-4, 0 = rows 5-8
    StepLocks holdLock;       // copy of the held step's locks, for the LEDs
    uint8_t  lockTab;         // LockTab shown in the editor

    // ── MIX page ─────────────────────────────────────────────────────
    ChanMix  mix[2];          // 0 = melodic (ch 1), 1 = drums (ch 10)
    uint8_t  mixTarget;       // which of mix[] the faders show
    uint8_t  revDecay;
    uint8_t  masterVol;
    uint8_t  mixLast;         // last fader touched (Left/Right fine-tune it)

    // ── Activity, for lighting ───────────────────────────────────────
    uint32_t melSounding[4];   // melodic notes currently on (any source)
    uint16_t drumFlash;        // lanes currently sounding

    uint8_t  lpConnected;      // written by core 1 (link mode: computer connected)

    // ── MIDI file player ─────────────────────────────────────────────
    uint8_t  fileSel;          // 0 = none, 1..4 = slot playing with the patterns
    uint8_t  fileLoop;         // 1 = loop the file, 0 = play it once
    uint8_t  fileValid;        // bit per slot holding a valid file (core 1 / boot)
    uint32_t fileCount[FILE_SLOTS];
    uint32_t fileLen[FILE_SLOTS];
    char     fileName[FILE_SLOTS][16];
    uint8_t  fileActive;       // a file is sounding right now (for LEDs)

    // ── Flash access handshake ───────────────────────────────────────
    // Core 0 reads MIDI files straight from flash, so before core 1 erases
    // or programs anything it raises flashBusy, bumps flashReq, and waits
    // until core 0 echoes flashReq into flashAck at the start of a sample
    // in which it saw flashBusy (and so stays off flash).
    volatile uint8_t flashBusy;
    volatile uint8_t flashReq;
    volatile uint8_t flashAck;

    uint8_t  linkMode;         // 1 = USB device for the web editor (no Launchpad)
    uint8_t  switchDown;       // panel switch held down (core 0 → core 1)
};

extern volatile SharedState gS;

static inline void PatternReset(volatile Pattern& p)
{
    for (int st = 0; st < MAX_STEPS; st++) {
        for (int w = 0; w < 4; w++) p.seqNotes[st][w] = 0;
        p.seqVel[st] = 100;
        LockReset(p.seqLock[st]);
        for (int l = 0; l < NUM_LANES; l++) LockReset(p.drumLock[l][st]);
    }
    for (int l = 0; l < NUM_LANES; l++) { p.drumSteps[l] = 0; p.drumAccent[l] = 0; }
    p.length = 16;
}

static inline bool PatternUsed(const volatile Pattern& p)
{
    for (int l = 0; l < NUM_LANES; l++) if (p.drumSteps[l]) return true;
    for (int st = 0; st < MAX_STEPS; st++)
        if (p.seqNotes[st][0] | p.seqNotes[st][1] | p.seqNotes[st][2] | p.seqNotes[st][3]) return true;
    return false;
}

// ── Launchpad → core 0 event queue (single producer, single consumer) ──
enum EventType : uint8_t {
    EV_PAD        = 1,   // d1 = note 11..88, d2 = velocity (0 = release)
    EV_BUTTON     = 2,   // d1 = CC number,   d2 = value     (0 = release)
    EV_DISCONNECT = 3,   // Launchpad unplugged
    EV_TRANSPORT  = 4,   // d1 = 0 stop, 1 play          (web editor)
    EV_FILE       = 5,   // d1 = 0..4 file, d2 = loop    (web editor)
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

// Default General MIDI percussion notes, one per drum lane (each lane can
// be changed by holding its pad and pressing Up / Down). Lanes 0-3 sit on
// the bottom row of the 4x4 drum pad block.
static const uint8_t kDefaultDrumNotes[NUM_LANES] = {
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
