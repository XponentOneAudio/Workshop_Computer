// Inkblot: scene and lane data model (DESIGN.md §5, §6) and the built-in
// test scenes used until recording arrives in milestone 3.
//
// Time is musical: positions are in TICKS at 48 per beat (quarter note).
// A 4/4 bar is 192 ticks.

#pragma once

#include <stdint.h>

#define TICKS_PER_BEAT  48
#define TICKS_PER_BAR   (TICKS_PER_BEAT * 4)
#define NUM_SCENES      64
#define NUM_LANES       6      // A B C D (CV), G1 G2 (gate)
#define NUM_CV_LANES    4
#define FAMILY_RECORDED 8

#define FORM_PATTERNS   25     // Rorschach FORM: 25 patterns over 0-5 V
#define FORM_BAND_MV    200    // 5000 / 25 (until FORM calibration exists)

enum LaneMode : uint8_t {
    LM_OFF = 0, LM_REC, LM_SEQ, LM_LFO, LM_RND, LM_HOLD, LM_THRU, LM_COUNT
};

enum Shape : uint8_t {
    SH_SINE = 0, SH_TRI, SH_SAW_UP, SH_SAW_DOWN, SH_SQUARE,
    SH_SAMPLE_HOLD, SH_SMOOTH_RANDOM, SH_EXP,
};

enum OutType : uint8_t { OT_CONTINUOUS = 0, OT_FORM = 1 };

struct Lane {
    uint8_t  mode;        // LaneMode
    uint8_t  shape;       // Shape (LFO)
    uint8_t  outType;     // OutType (CV lanes)
    uint8_t  width;       // gate lanes: % of the cycle that is high
    uint16_t cycleTicks;  // LFO: length of one cycle in ticks
    uint16_t phase;       // LFO: start phase, 0..65535 = 0..360 degrees
    int16_t  offsetMv;    // centre (LFO) or value (HOLD), in mV
    int16_t  ampMv;       // LFO: half the peak-to-peak swing, in mV
    // REC lanes (milestone 3). For REC, offsetMv holds the take's average,
    // the centre that Depth scales around.
    uint16_t data;        // pool chain head (POOL_NONE = no data)
    uint16_t recLen;      // length of the recording in ticks
    uint16_t edges;       // gate lanes: number of edges stored
};

#define MAX_GATE_EDGES 1024

struct Scene {
    uint16_t lengthTicks; // loop length
    uint8_t  family;      // colour group on the Launchpad (0..7 test families,
                          // FAMILY_RECORDED once a take is recorded)
    uint8_t  used;        // has content
    Lane     lane[NUM_LANES];
};

extern Scene gScenes[NUM_SCENES];

// FORM pattern number (0..24) -> centre of its voltage band, in mV
static inline int16_t FormPatternMv(int p)
{
    if (p < 0) p = 0;
    if (p > FORM_PATTERNS - 1) p = FORM_PATTERNS - 1;
    return (int16_t)(p * FORM_BAND_MV + FORM_BAND_MV / 2);
}

// Scene index <-> Launchpad pad. Scenes are numbered in reading order:
// scene 0 is the top-left pad, scene 63 the bottom-right.
static inline int SceneFromPad(int x, int y) { return (7 - y) * 8 + x; }
static inline int ScenePadX(int s)           { return s % 8; }
static inline int ScenePadY(int s)           { return 7 - s / 8; }

void BuildTestScenes();          // factory layout: demo scenes in the top 4 rows
void ClearScene(Scene& sc);      // empty scene, no pool data (caller frees chains)
