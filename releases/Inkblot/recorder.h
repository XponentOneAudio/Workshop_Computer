// Inkblot: recording takes (DESIGN.md §7). Core 0, once per sample.
//
// A take records the armed lanes of one scene. Time is in master clock
// ticks (48 per beat), so a recording stays locked to the clock: tick n of
// the take is tick n of the scene, whatever the tempo.
//
//  - CV lanes store the AVERAGE input over each tick (a box filter), so
//    fast wiggles are smoothed rather than aliased.
//  - Gate lanes store, for each tick, whether the gate was high at any
//    point during it, so short pulses are never lost to the tick grid.
//  - Overdub (Y knob > 0) mixes the new input with the lane's existing
//    recording, like a looper's feedback control; gates are OR-ed.
//
// One level of undo: the scene as it was before the last take or clear is
// kept (its pool blocks are not freed) until the next take or clear.
// Undo swaps it back in, and pressing Undo again redoes.

#pragma once

#include <stdint.h>

#include "scenes.h"
#include "pool.h"
#include "engine.h"

enum RecState : uint8_t { RS_IDLE = 0, RS_ARMED, RS_RECORDING };

enum RecStart : uint8_t { RST_IMMEDIATE = 0, RST_BEAT, RST_BAR, RST_GATE, RST_COUNT };

// Record lengths for the Main knob (DESIGN.md §7.2). 0 = free.
#define NUM_REC_LENGTHS 6
static const uint8_t kRecLengthBars[NUM_REC_LENGTHS] = {0, 1, 2, 4, 8, 16};

class Recorder
{
public:
    RecState state = RS_IDLE;
    int      scene = -1;
    uint8_t  armMask = 0;          // lanes in this take
    bool     poolFull = false;     // the last take was cut short by memory

    // Arm a take on 'scene'. Starts now (Immediate) or at the next beat/
    // bar, or at the next Pulse In 1 rising edge. lengthBars 0 = free.
    void Arm(int scene, uint8_t mask, uint8_t start, uint8_t lengthBars,
             uint8_t overdub, uint32_t tickNow);

    // Stop a take at the nearest whole beat (it may run on a little to
    // reach it). Cancels an armed take that hasn't started.
    void RequestStop(uint32_t tickNow);

    // Throw the take away (used when the scene is cleared mid-take).
    void Abort();
    // Forget everything (factory reset): the pool is re-initialised by the
    // caller, so nothing is freed here.
    void Reset();

    // Call every sample. mv[4] = calibrated inputs A-D in mV, gates[2] =
    // G1/G2 sources. Returns true on the sample a take starts, so the
    // caller can launch the scene from its beginning.
    bool Process(uint32_t tickNow, const int32_t mv[4], const bool gates[2], bool gate1Rising);

    // Ticks recorded so far, and the take's target length (0 = free)
    uint32_t Written() const { return written; }
    uint32_t Target() const { return target; }

    // Undo / redo the last take or clear. Returns the scene changed, or -1.
    int  Undo();
    bool CanUndo() const { return undoValid; }

    // Clear a scene, keeping it for undo.
    void Clear(int scene);

    // Blocks a new take of 'ticks' would need for the lanes in 'mask'.
    static uint32_t BlocksNeeded(uint8_t mask, uint32_t ticks);

private:
    uint32_t startTick = 0;
    uint8_t  startMode = RST_IMMEDIATE;
    uint32_t written = 0;          // ticks written
    uint32_t target = 0;           // stop after this many ticks
    bool     stopRequested = false;
    uint8_t  overdubAmt = 0;       // 0..255 (0 = replace)
    uint8_t  overdubMask = 0;      // lanes actually overdubbing

    ChainWriter writer[NUM_LANES];
    ChainReader oldReader[NUM_LANES];
    GateCursor  oldCursor[2];
    uint16_t    edgeCount[2] = {0, 0};
    bool        lastLevel[2] = {false, false};

    int32_t  sum[NUM_CV_LANES] = {0, 0, 0, 0};
    int32_t  lastAvg[NUM_CV_LANES] = {0, 0, 0, 0};
    uint32_t count = 0;
    bool     gateHigh[2] = {false, false};
    bool     gateNow[2] = {false, false};
    int64_t  meanSum[NUM_CV_LANES] = {0, 0, 0, 0};

    bool  undoValid = false;
    int   undoScene = -1;
    Scene undoCopy;

    void Begin(uint32_t tickNow);
    bool WriteTick(uint32_t i);
    void Finish();
    void FreeWriters();
    void PushUndo(int scene);
    void FreeUndo();
};
