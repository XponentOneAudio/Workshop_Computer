// Inkblot: built-in test scenes (milestone 2).
//
// Until recording exists (milestone 3), every pad holds a generated scene
// so the clock, launching and outputs can be tried on a real Rorschach.
// They follow the recommended patch (DESIGN.md §3a):
//   A = CV Out 1 -> FORM       B = CV Out 2 -> RANDOM
//   C = Audio 1  -> H-POSITION D = Audio 2  -> V-POSITION
//   G1 = Pulse 1 -> CLR SC     G2 = Pulse 2 -> H-MIRROR
//
// Rows (top to bottom) are families; columns are variations.

#include "scenes.h"
#include "pool.h"

#include <string.h>

Scene gScenes[NUM_SCENES];

// The first pattern of each Rorschach FORM family (0-based):
// Blocks, Grids, Dust, Fibonacci, Lissajous, Meandering, Wormholes, Mosaic
static const uint8_t kFormByColumn[8] = {0, 4, 7, 11, 15, 16, 17, 20};

static void Lfo(Lane& l, uint8_t shape, uint16_t cycle, int16_t offset, int16_t amp,
                uint16_t phase = 0)
{
    l.mode = LM_LFO;
    l.shape = shape;
    l.cycleTicks = cycle;
    l.offsetMv = offset;
    l.ampMv = amp;
    l.phase = phase;
}

static void Hold(Lane& l, int16_t mv)
{
    l.mode = LM_HOLD;
    l.offsetMv = mv;
}

static void Gate(Lane& l, uint16_t cycle, uint8_t widthPercent, uint16_t phase = 0)
{
    l.mode = LM_LFO;
    l.shape = SH_SQUARE;
    l.cycleTicks = cycle;
    l.width = widthPercent;
    l.phase = phase;
}

static const uint16_t BEAT = TICKS_PER_BEAT;

// Cycle lengths that divide the 4-bar loop, so it loops seamlessly
static const uint8_t kBarsByColumn[8] = {1, 2, 4, 2, 1, 2, 4, 2};
static const uint16_t BAR  = TICKS_PER_BAR;
static const uint16_t QUARTER_TURN = 16384;   // 90 degrees

void ClearScene(Scene& sc)
{
    memset(&sc, 0, sizeof(sc));
    sc.lengthTicks = 4 * TICKS_PER_BAR;
    for (int i = 0; i < NUM_LANES; i++) sc.lane[i].data = POOL_NONE;
    sc.lane[0].outType = OT_FORM;   // lane A drives FORM in the recommended patch
}

// Factory layout: the top four rows hold demo scenes (Orbit, Lissajous,
// Drift, Forms); the bottom four rows are empty, ready for recording.
static const int8_t kFactoryFamily[8] = {0, 1, 4, 7, -1, -1, -1, -1};

void BuildTestScenes()
{
    for (int s = 0; s < NUM_SCENES; s++) {
        Scene& sc = gScenes[s];
        ClearScene(sc);
        const int row = kFactoryFamily[s / 8], c = s % 8;
        if (row < 0) continue;
        Lane* L = sc.lane;

        sc.lengthTicks = 4 * BAR;
        sc.family = (uint8_t)row;
        sc.used = 1;

        // Defaults: a FORM pattern per column, no randomness, gates off.
        L[0].outType = OT_FORM;
        Hold(L[0], FormPatternMv(kFormByColumn[c]));
        Hold(L[1], 0);
        Hold(L[2], 2500);
        Hold(L[3], 2500);

        switch (row) {
        case 0: {   // Orbit: circles that grow across the row
            int16_t amp = (int16_t)(500 + 300 * c);
            Lfo(L[2], SH_SINE, BAR, 2500, amp);
            Lfo(L[3], SH_SINE, BAR, 2500, amp, QUARTER_TURN);
            break;
        }
        case 1: {   // Lissajous ratios (cycles per 4 bars for H and V)
            static const uint8_t h[8] = {4, 8, 6, 4, 12, 8, 8, 12};
            static const uint8_t v[8] = {8, 12, 8, 12, 8, 4, 6, 4};
            Lfo(L[2], SH_SINE, (uint16_t)(4 * BAR / h[c]), 2500, 1800);
            Lfo(L[3], SH_SINE, (uint16_t)(4 * BAR / v[c]), 2500, 1800, QUARTER_TURN);
            break;
        }
        case 2: {   // Scan: ramps and triangles, clear screen every 2 bars
            static const uint16_t hc[8] = {BAR, 2 * BAR, BEAT * 2, 4 * BAR, BAR, BEAT, 2 * BAR, BEAT * 2};
            static const uint8_t vs[8] = {SH_TRI, SH_SINE, SH_SAW_DOWN, SH_TRI,
                                          SH_SAW_UP, SH_TRI, SH_EXP, SH_SINE};
            Lfo(L[2], SH_SAW_UP, hc[c], 2500, 2400);
            Lfo(L[3], vs[c], 2 * BAR, 2500, 2000);
            Gate(L[4], 2 * BAR, 5);
            break;
        }
        case 3: {   // Jumps: sample & hold positions, clear on every jump
            static const uint16_t rate[8] = {BEAT, BEAT / 2, BEAT * 2, BEAT / 4,
                                             BEAT, BEAT / 2, BEAT * 2, BAR};
            Lfo(L[2], SH_SAMPLE_HOLD, rate[c], 2500, 2400);
            Lfo(L[3], SH_SAMPLE_HOLD, rate[c], 2500, 2400, QUARTER_TURN);
            Gate(L[4], rate[c], 25);
            break;
        }
        case 4: {   // Drift: smooth random wander, random amount breathing,
                    // mirror on for 2 bars in every 4
            uint16_t cyc = (uint16_t)(BAR * kBarsByColumn[c]);
            Lfo(L[1], SH_SINE, 4 * BAR, 1000, 1000);
            Lfo(L[2], SH_SMOOTH_RANDOM, cyc, 2500, 2000);
            Lfo(L[3], SH_SMOOTH_RANDOM, cyc, 2500, 2000, QUARTER_TURN);
            Gate(L[5], 4 * BAR, 50);
            break;
        }
        case 5: {   // Strobe: square jumps, clear every beat, mirror every bar
            static const uint16_t rate[8] = {BEAT / 2, BEAT, BEAT * 2, BAR,
                                             BEAT / 2, BEAT, BEAT * 2, BAR};
            Lfo(L[2], SH_SQUARE, rate[c], 2500, 1500);
            Lfo(L[3], SH_SQUARE, (uint16_t)(rate[c] * 2), 2500, 1500);
            Gate(L[4], BEAT, 20);
            Gate(L[5], 2 * BAR, 50);
            break;
        }
        case 6: {   // Chaos: big swells of randomness on slow orbits
            Lfo(L[1], SH_TRI, (uint16_t)(BAR * kBarsByColumn[c]), 2500, 2500);
            Lfo(L[2], SH_SINE, 2 * BAR, 2500, 1200);
            Lfo(L[3], SH_SINE, 4 * BAR, 2500, 1200, QUARTER_TURN);
            Gate(L[5], BEAT, 50);
            break;
        }
        default: {  // Forms: FORM itself moves, stepping through patterns
            static const uint8_t shape[8] = {SH_SAW_UP, SH_TRI, SH_SAMPLE_HOLD, SH_SAW_DOWN,
                                             SH_SAW_UP, SH_TRI, SH_SAMPLE_HOLD, SH_SQUARE};
            static const uint16_t cyc[8] = {4 * BAR, 4 * BAR, BEAT, 4 * BAR,
                                            8 * BAR, 8 * BAR, BEAT * 2, 2 * BAR};
            Lfo(L[0], shape[c], cyc[c], 2500, 2500);
            Lfo(L[2], SH_SINE, 2 * BAR, 2500, 900);
            Lfo(L[3], SH_SINE, 2 * BAR, 2500, 900, QUARTER_TURN);
            Gate(L[4], cyc[c] < BAR ? cyc[c] : BAR, 10);
            if (cyc[c] > sc.lengthTicks) sc.lengthTicks = cyc[c];
            break;
        }
        }
    }
}
