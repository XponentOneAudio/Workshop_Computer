// Inkblot: clock engine (DESIGN.md §12). Runs on core 0, once per sample.
//
// The musical position is kept in ticks (48 per beat) as a 64-bit fixed-
// point number with 24 fractional bits, so tempo can be represented to
// about 0.01 % and the position never overflows in practice.
//
// Internal clock: the position advances at a set tempo.
//
// External clock (Pulse In 2): each rising edge is a known musical
// position, ticksPerPulse = 48 / PPQN apart. Between edges the position
// advances at the rate measured from recent edges, but never runs past the
// position of the next edge; at an edge it jumps forward to it. So the
// position only ever moves forwards, stays locked to the clock, and simply
// waits if the clock slows down or stops.
//   Tight tracking: the rate comes from the last period only (follows an
//                   LFO whose rate is being changed).
//   Smooth:         median of the last 3 periods, then a one-pole filter
//                   (rejects jitter from Eurorack gates).
// Handback: if no edge arrives for max(2 s, 2 x last period), or the cable
// is unplugged (normalisation probe), Auto mode returns to the internal
// clock at the last measured tempo. With "Freeze" it waits instead.

#pragma once

#include <stdint.h>

#include "scenes.h"

#define CLOCK_FRAC_BITS 24
#define CLOCK_ONE_TICK  (1ull << CLOCK_FRAC_BITS)

enum ClockSourceSetting : uint8_t { CS_AUTO = 0, CS_INTERNAL = 1, CS_EXTERNAL = 2 };
enum Tracking : uint8_t { TR_TIGHT = 0, TR_SMOOTH = 1 };
enum StopMode : uint8_t { SM_HANDBACK = 0, SM_FREEZE = 1 };

static const uint8_t kPpqnOptions[6] = {1, 2, 4, 8, 24, 48};

class Clock
{
public:
    // Settings (written by the UI)
    uint8_t sourceSetting = CS_AUTO;
    uint8_t ppqnIdx = 0;              // index into kPpqnOptions; 1 PPQN default
    uint8_t tracking = TR_TIGHT;
    uint8_t stopMode = SM_HANDBACK;

    // State
    uint64_t pos = 0;                 // ticks, Q24
    bool external = false;            // following Pulse In 2 now
    bool frozen = false;              // external, but no edges lately

    Clock() { SetBpm10(1200); }

    // Internal tempo in tenths of a BPM (30.0 .. 300.0)
    void SetBpm10(uint32_t bpm10)
    {
        if (bpm10 < 300) bpm10 = 300;
        if (bpm10 > 3000) bpm10 = 3000;
        // ticks per sample = bpm/60 * 48 / 48000
        const uint64_t den = 600ull * 48000ull;
        incInternal = (((uint64_t)bpm10 * TICKS_PER_BEAT << CLOCK_FRAC_BITS) + den / 2) / den;
        if (incInternal == 0) incInternal = 1;
    }

    // Current tempo in tenths of a BPM (whichever source is active)
    uint32_t Bpm10() const
    {
        uint64_t inc = external ? incExternal : incInternal;
        const uint64_t den = (uint64_t)TICKS_PER_BEAT << CLOCK_FRAC_BITS;
        return (uint32_t)((inc * 600ull * 48000ull + den / 2) / den);
    }

    uint32_t Ticks() const { return (uint32_t)(pos >> CLOCK_FRAC_BITS); }

    // Call once per sample.
    //   edge:      rising edge on Pulse In 2 this sample
    //   connected: a cable is in Pulse In 2 (normalisation probe)
    void Process(bool edge, bool connected)
    {
        if (samplesSinceEdge < 0x7FFFFFFF) samplesSinceEdge++;

        if (edge && samplesSinceEdge >= kMinEdgeSamples) {
            OnEdge(samplesSinceEdge);
            samplesSinceEdge = 0;
        }

        if (external) {
            uint32_t timeout = lastPeriod * 2;
            if (timeout < kHandbackSamples) timeout = kHandbackSamples;
            bool unplugged = (sourceSetting == CS_AUTO) && !connected;
            if (unplugged || samplesSinceEdge > timeout) {
                if (sourceSetting == CS_AUTO && (unplugged || stopMode == SM_HANDBACK)) {
                    // Hand back to the internal clock at the measured tempo,
                    // so nothing jumps.
                    external = false;
                    frozen = false;
                    incInternal = incExternal;
                    edgesSeen = 0;
                } else {
                    frozen = true;
                }
            }
        }

        if (external) {
            if (!frozen) pos += incExternal;
            if (pos > nextEdgePos) pos = nextEdgePos;   // wait for the edge
        } else {
            pos += incInternal;
        }
    }

    // Back to the start of bar 1. With an external clock, the position then
    // waits for the next edge, which becomes bar 1.
    void Reset()
    {
        pos = 0;
        if (external) nextEdgePos = 0;
    }

    void SetPpqnIdx(uint8_t idx)
    {
        if (idx >= sizeof(kPpqnOptions)) return;
        ppqnIdx = idx;
        if (external) nextEdgePos = RoundUpToPulse(pos);
        periodCount = 0;
    }

    void SetSource(uint8_t s)
    {
        sourceSetting = s;
        if (s == CS_INTERNAL && external) {
            external = false;
            frozen = false;
            incInternal = incExternal;
        }
    }

private:
    static const uint32_t kMinEdgeSamples = 48;      // 1 ms debounce
    static const uint32_t kHandbackSamples = 96000;  // 2 s

    uint64_t incInternal = 1;
    uint64_t incExternal = 1;
    uint64_t nextEdgePos = 0;
    uint32_t samplesSinceEdge = 0x7FFFFFFF;
    uint32_t lastPeriod = 0;
    uint32_t edgesSeen = 0;
    uint32_t periods[3] = {0, 0, 0};
    uint32_t periodCount = 0;
    uint32_t smoothPeriodQ8 = 0;

    uint64_t TicksPerPulse() const
    {
        return (uint64_t)(TICKS_PER_BEAT / kPpqnOptions[ppqnIdx]) << CLOCK_FRAC_BITS;
    }

    uint64_t RoundUpToPulse(uint64_t p) const
    {
        uint64_t tpp = TicksPerPulse();
        return ((p + tpp - 1) / tpp) * tpp;
    }

    static uint32_t Median3(uint32_t a, uint32_t b, uint32_t c)
    {
        if (a > b) { uint32_t t = a; a = b; b = t; }
        if (b > c) { uint32_t t = b; b = c; c = t; }
        if (a > b) { uint32_t t = a; a = b; b = t; }
        return b;
    }

    void OnEdge(uint32_t period)
    {
        if (edgesSeen < 1000) edgesSeen++;
        if (edgesSeen >= 2) {
            // A real period between two edges.
            lastPeriod = period;
            periods[periodCount % 3] = period;
            periodCount++;

            uint32_t usePeriodQ8;
            if (tracking == TR_SMOOTH && periodCount >= 3) {
                uint32_t med = Median3(periods[0], periods[1], periods[2]);
                if (smoothPeriodQ8 == 0) smoothPeriodQ8 = med << 8;
                int32_t diff = (int32_t)((med << 8) - smoothPeriodQ8);
                smoothPeriodQ8 = (uint32_t)((int32_t)smoothPeriodQ8 + diff / 4);
                usePeriodQ8 = smoothPeriodQ8;
            } else {
                usePeriodQ8 = period << 8;
                smoothPeriodQ8 = usePeriodQ8;
            }
            incExternal = (TicksPerPulse() << 8) / usePeriodQ8;
            if (incExternal == 0) incExternal = 1;
        }

        if (sourceSetting == CS_INTERNAL) return;

        if (!external) {
            if (edgesSeen < 2) return;           // need a tempo first
            // Take over: snap to the next whole pulse position.
            external = true;
            frozen = false;
            pos = RoundUpToPulse(pos);
            nextEdgePos = pos + TicksPerPulse();
            return;
        }

        frozen = false;
        pos = nextEdgePos;                       // never backwards: pos <= nextEdgePos
        nextEdgePos += TicksPerPulse();
    }
};
