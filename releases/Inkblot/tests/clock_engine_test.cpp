#include <cstdio>
#include <cmath>
#include <cstdlib>
// Desktop tests for the clock and lane engines (no hardware needed).
// Build from this folder:
//   g++ -std=c++17 -I.. clock_engine_test.cpp ../engine.cpp ../scenes.cpp -o t && ./t

#include "clock.h"
#include "engine.h"
#include "scenes.h"

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

// Feed edges at given period (samples) for n edges; return true if pos was monotonic
static bool RunEdges(Clock& c, double period, int n, bool connected = true, double wobble = 0)
{
    uint64_t last = c.pos; bool mono = true;
    double t = 0, next = period;
    int edges = 0; long s = 0;
    while (edges < n) {
        bool e = false;
        if (t >= next) { e = true; edges++; double p = period * (1 + wobble * sin(edges * 0.3)); next += p; }
        c.Process(e, connected);
        if (c.pos < last) mono = false;
        last = c.pos; t += 1; s++;
    }
    return mono;
}

int main()
{
    EngineInit();
    BuildTestScenes();

    // 1. Internal tempo: 120 BPM -> 96 ticks per second
    { Clock c; for (int i = 0; i < 48000 * 10; i++) c.Process(false, false);
      printf("internal 10 s @120: %u ticks (expect 960), bpm10=%u\n", c.Ticks(), c.Bpm10());
      CHECK(c.Ticks() >= 959 && c.Ticks() <= 960, "internal tempo"); }

    // 2. External 1 PPQN at 100 BPM (period 28800): takes over, locks
    { Clock c; bool m = RunEdges(c, 28800, 20);
      printf("ext 100bpm: external=%d bpm10=%u ticks=%u (mod 48 = %u)\n", c.external, c.Bpm10(), c.Ticks(), c.Ticks() % 48);
      CHECK(c.external, "takeover"); CHECK(m, "monotonic"); CHECK(c.Bpm10() >= 999 && c.Bpm10() <= 1001, "ext bpm");
      CHECK(c.Ticks() % 48 == 0, "on pulse boundary at edge"); }

    // 3. Wobbling LFO clock (+-30 %), Tight: stays monotonic, one beat per edge
    { Clock c; RunEdges(c, 24000, 2); uint32_t t0 = c.Ticks(); bool m = RunEdges(c, 24000, 50, true, 0.3);
      printf("wobble: ticks advanced %u over 50 edges (expect 2400)\n", c.Ticks() - t0);
      CHECK(m, "wobble monotonic"); CHECK(c.Ticks() - t0 == 2400, "one beat per edge"); }

    // 4. Smooth tracking with jittery 4 PPQN gates
    { Clock c; c.tracking = TR_SMOOTH; c.SetPpqnIdx(2); bool m = RunEdges(c, 6000, 200, true, 0.02);
      printf("smooth 4ppqn: bpm10=%u (expect ~1200)\n", c.Bpm10());
      CHECK(m, "smooth monotonic"); CHECK(abs((int)c.Bpm10() - 1200) < 25, "smooth bpm"); }

    // 5. Handback after clock stops (2 s minimum), tempo kept
    { Clock c; RunEdges(c, 28800, 10); int n = 0;
      while (c.external && n < 48000 * 5) { c.Process(false, true); n++; }
      printf("handback after %.2f s, internal bpm10=%u\n", n / 48000.0, c.Bpm10());
      CHECK(!c.external, "handback"); CHECK(n >= 96000 && n <= 96002, "handback at the 2 s minimum (2 x period = 1.2 s)"); }

    // 6. Slow LFO 0.3 Hz (period 160000 = 3.33 s) must NOT hand back
    { Clock c; RunEdges(c, 160000, 6);
      printf("slow LFO: external=%d bpm10=%u (expect 180 = 18.0 bpm)\n", c.external, c.Bpm10());
      CHECK(c.external, "slow LFO keeps external"); }

    // 7. Unplug hands back at once
    { Clock c; RunEdges(c, 28800, 5); c.Process(false, false);
      CHECK(!c.external, "unplug handback"); }

    // 8. Freeze mode: position stops, resumes on edges
    { Clock c; c.stopMode = SM_FREEZE; RunEdges(c, 28800, 5); for (int i = 0; i < 48000 * 4; i++) c.Process(false, true);
      uint64_t p = c.pos; for (int i = 0; i < 48000; i++) c.Process(false, true);
      CHECK(c.external && c.frozen && c.pos == p, "freeze holds"); RunEdges(c, 28800, 3);
      CHECK(!c.frozen, "resume"); }

    // 9. Reset with external clock: waits at 0, next edge is bar 1
    { Clock c; RunEdges(c, 28800, 5); c.Reset(); for (int i = 0; i < 20000; i++) c.Process(false, true);
      CHECK(c.pos == 0, "reset waits"); RunEdges(c, 28800, 1);
      printf("after reset + 1 edge: ticks=%u\n", c.Ticks()); CHECK(c.Ticks() == 0, "edge after reset = 0"); }

    // 10. Engine: LFO ranges and gates
    { int32_t mn = 99999, mx = -99999; int highs = 0;
      const Scene& sc = gScenes[8]; // row 1 Lissajous
      for (uint32_t p = 0; p < sc.lengthTicks * 256u; p += 64) {
        int32_t v = EvalCvLane(sc.lane[2], 8, 2, p, 100); if (v < mn) mn = v; if (v > mx) mx = v; }
      printf("lissajous H range %d..%d mV (expect ~700..4300)\n", mn, mx);
      CHECK(mn > 600 && mx < 4400, "lfo range");
      Lane g = {}; g.mode = LM_LFO; g.shape = SH_SQUARE;   // G1 every beat, width 20 %
      g.cycleTicks = TICKS_PER_BEAT; g.width = 20;
      for (uint32_t p = 0; p < 48 * 256u; p++) highs += EvalGateLane(g, p);
      printf("gate duty %.1f %% (expect 20)\n", 100.0 * highs / (48 * 256));
      CHECK(abs(highs - 48 * 256 / 5) < 300, "gate width");
      // FORM quantise
      CHECK(QuantiseForm(0) == 100 && QuantiseForm(4999) == 4900 && QuantiseForm(450) == 500, "form quantise");
      // S&H repeatable
      CHECK(EvalCvLane(gScenes[24].lane[2], 24, 2, 1000, 100) == EvalCvLane(gScenes[24].lane[2], 24, 2, 1000, 100), "repeatable");
      // All scenes: every CV lane stays in 0..5 V after clamp, FORM lanes integral cycles
      for (int s = 0; s < NUM_SCENES; s++) for (int l = 0; l < NUM_LANES; l++) {
        const Lane& L = gScenes[s].lane[l];
        if (L.mode == LM_LFO) CHECK(gScenes[s].lengthTicks % L.cycleTicks == 0, "scene %d lane %d cycle %u doesn't divide length %u", s, l, L.cycleTicks, gScenes[s].lengthTicks); }
    }

    printf(fails ? "\n%d FAILURES\n" : "\nALL PASSED\n", fails);
    return fails != 0;
}
