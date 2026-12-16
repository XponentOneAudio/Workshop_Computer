// Inkblot: lane engines. See engine.h.

#include "engine.h"

#include <math.h>

static int16_t sSine[257];   // one cycle, plus a guard point for interpolation

void EngineInit()
{
    for (int i = 0; i <= 256; i++)
        sSine[i] = (int16_t)lrintf(32767.0f * sinf((float)i * 6.2831853f / 256.0f));
}

// Repeatable pseudo-random value -32768..32767 for (seed, n)
static inline int32_t Hash(uint32_t seed, uint32_t n)
{
    uint32_t h = seed * 0x9E3779B9u ^ n * 0x85EBCA6Bu;
    h ^= h >> 15; h *= 0x2C1B3C6Du;
    h ^= h >> 12; h *= 0x297A2D39u;
    h ^= h >> 15;
    return (int32_t)(h & 0xFFFF) - 32768;
}

// Phase 0..65535 within the current cycle, and the cycle number
static inline void LanePhase(const Lane& l, uint32_t posQ8, uint32_t& phase16, uint32_t& cycle)
{
    uint32_t cyc = l.cycleTicks ? l.cycleTicks : 1;
    uint32_t cycQ8 = cyc << 8;
    // Start phase, converted from 0..65535 to ticks x 256
    uint32_t p = posQ8 + (uint32_t)(((uint64_t)l.phase * cycQ8) >> 16);
    cycle = p / cycQ8;
    uint32_t m = p - cycle * cycQ8;
    phase16 = (m << 8) / cyc;            // m < cyc*256, so m*256 < cyc*65536
    if (phase16 > 65535) phase16 = 65535;
}

static int32_t Shape(const Lane& l, uint32_t seed, uint32_t ph, uint32_t cycle)
{
    switch (l.shape) {
    case SH_SINE: {
        uint32_t i = ph >> 8, f = ph & 0xFF;
        int32_t a = sSine[i], b = sSine[i + 1];
        return a + (((b - a) * (int32_t)f) >> 8);
    }
    case SH_TRI:
        return ph < 32768 ? -32768 + 2 * (int32_t)ph : 32767 - 2 * ((int32_t)ph - 32768);
    case SH_SAW_UP:
        return (int32_t)ph - 32768;
    case SH_SAW_DOWN:
        return 32767 - (int32_t)ph;
    case SH_SQUARE:
        return ph < 32768 ? 32767 : -32768;
    case SH_SAMPLE_HOLD:
        return Hash(seed, cycle);
    case SH_SMOOTH_RANDOM: {
        int32_t a = Hash(seed, cycle), b = Hash(seed, cycle + 1);
        return a + (int32_t)(((int64_t)(b - a) * (int32_t)ph) >> 16);
    }
    case SH_EXP: {   // fast rise, exponential-looking fall
        uint32_t inv = 65535 - ph;
        return (int32_t)((inv * inv) >> 16) - 32768;
    }
    default:
        return 0;
    }
}

int32_t EvalCvLane(const Lane& l, int scene, int laneIdx, uint32_t posQ8, int32_t depthPercent)
{
    switch (l.mode) {
    case LM_HOLD:
        return l.offsetMv;
    case LM_LFO: {
        uint32_t ph, cycle;
        LanePhase(l, posQ8, ph, cycle);
        int32_t v = Shape(l, (uint32_t)(scene * 8 + laneIdx + 1), ph, cycle);
        int32_t swing = (v * l.ampMv) / 32768;
        return l.offsetMv + swing * depthPercent / 100;
    }
    default:   // OFF, and modes that arrive in later milestones
        return 0;
    }
}

bool EvalGateLane(const Lane& l, uint32_t posQ8)
{
    if (l.mode != LM_LFO) return l.mode == LM_HOLD && l.offsetMv > 0;
    uint32_t ph, cycle;
    LanePhase(l, posQ8, ph, cycle);
    return ph < (uint32_t)l.width * 65536u / 100u;
}

int32_t EvalRecCv(const Lane& l, ChainReader& r, uint32_t posQ8, int32_t depthPercent)
{
    if (l.data == POOL_NONE || l.recLen == 0) return l.offsetMv;
    r.Attach(l.data);
    uint32_t t = (posQ8 >> 8) % l.recLen;
    uint32_t f = posQ8 & 0xFF;
    int32_t a = SampleToMv(r.GetSample(t));
    int32_t b = SampleToMv(r.GetSample(t + 1 < l.recLen ? t + 1 : 0));
    int32_t mv = a + (((b - a) * (int32_t)f) >> 8);
    return l.offsetMv + (mv - l.offsetMv) * depthPercent / 100;
}

bool EvalRecGate(const Lane& l, ChainReader& r, GateCursor& c, uint32_t posQ8)
{
    if (l.data == POOL_NONE || l.recLen == 0) return false;
    r.Attach(l.data);
    uint32_t t = (posQ8 >> 8) % l.recLen;
    if (c.head != l.data || c.gen != gPoolGen || t < c.tick) {   // new lane, looped or reversed
        c.head = l.data;
        c.gen = gPoolGen;
        c.index = 0;
    }
    c.tick = t;
    while (c.index < l.edges && r.GetEdge(c.index) <= t) c.index++;
    return c.index & 1u;   // the gate starts low and toggles at each edge
}
