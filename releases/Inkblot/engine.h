// Inkblot: lane engines (DESIGN.md §6). Core 0.
//
// Every lane is evaluated from the scene position alone, so playback is
// fully deterministic: the same position always gives the same output,
// including the "random" shapes, which are seeded by scene, lane and cycle.

#pragma once

#include <stdint.h>

#include "scenes.h"
#include "pool.h"

#define OUT_MAX_MV 5000   // Rorschach CV inputs: 0-5 V

void EngineInit();   // builds the sine table

// Value of a CV lane at scenePosQ8 (ticks x 256), in mV, before the output
// stage. depthPercent scales LFO swing around the lane's centre (0..200).
int32_t EvalCvLane(const Lane& l, int scene, int laneIdx, uint32_t scenePosQ8,
                   int32_t depthPercent);

// State of a gate lane at scenePosQ8 (non-REC modes).
bool EvalGateLane(const Lane& l, uint32_t scenePosQ8);

// REC lanes: recorded CV, interpolated between ticks, with Depth scaling
// around the take's average.
int32_t EvalRecCv(const Lane& l, ChainReader& r, uint32_t scenePosQ8, int32_t depthPercent);

// REC gate lanes: a cursor makes forward playback cheap.
struct GateCursor {
    uint16_t head = POOL_NONE;
    uint32_t gen = 0;
    uint32_t index = 0;      // edges before 'tick'
    uint32_t tick = 0;
};
bool EvalRecGate(const Lane& l, ChainReader& r, GateCursor& c, uint32_t scenePosQ8);

// Snap to the centre of the nearest FORM band and clamp to 0..5 V.
static inline int32_t QuantiseForm(int32_t mv)
{
    int32_t band = mv / FORM_BAND_MV;
    if (band < 0) band = 0;
    if (band > FORM_PATTERNS - 1) band = FORM_PATTERNS - 1;
    return band * FORM_BAND_MV + FORM_BAND_MV / 2;
}

static inline int32_t ClampMv(int32_t mv)
{
    return mv < 0 ? 0 : mv > OUT_MAX_MV ? OUT_MAX_MV : mv;
}
