// Desktop tests for the pool and recorder (no hardware needed).
// Build from this folder:
//   g++ -std=c++17 -I.. recorder_test.cpp ../recorder.cpp ../pool.cpp ../engine.cpp ../scenes.cpp -o r && ./r
// (add -DPOOL_BLOCKS=60 to also run the "pool full" test against a tiny pool)

#include <cstdio>
#include <cstdlib>
#include "recorder.h"

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const uint32_t SPT = 500;   // samples per tick at 120 BPM

// Run the recorder until it goes idle (or maxTicks), with inputs from fn
template <typename F>
static uint32_t Run(Recorder& r, uint32_t& tick, uint32_t maxTicks, F fn, int stopAtTick = -1)
{
    uint32_t samples = 0, end = tick + maxTicks;
    while (tick < end) {
        for (uint32_t s = 0; s < SPT; s++) {
            int32_t mv[4]; bool g[2]; bool rise = false;
            fn(tick, s, mv, g, rise);
            r.Process(tick, mv, g, rise);
            samples++;
        }
        tick++;
        if ((int)tick == stopAtTick) r.RequestStop(tick);
        if (r.state == RS_IDLE) break;
    }
    return samples;
}

int main()
{
    EngineInit();
    PoolInit();
    BuildTestScenes();
    const uint16_t total = PoolFreeBlocks();

    // Pool round trip, odd sample count
    { ChainWriter w; w.Reset();
      for (int i = 0; i < 1001; i++) w.PutSample((uint16_t)((i * 37) & 0xFFF));
      w.Flush(); ChainReader rd; rd.Attach(w.head); bool ok = true;
      for (int i = 0; i < 1001; i++) if (rd.GetSample(i) != ((i * 37) & 0xFFF)) ok = false;
      for (int i = 1000; i >= 0; i -= 7) if (rd.GetSample(i) != ((i * 37) & 0xFFF)) ok = false;   // backwards
      CHECK(ok, "pool samples round trip");
      CHECK(total - PoolFreeBlocks() == (int)PoolBlocksForCv(1001), "blocks used %d expect %u", total - PoolFreeBlocks(), PoolBlocksForCv(1001));
      PoolFreeChain(w.head); CHECK(PoolFreeBlocks() == total, "pool freed"); }

    Recorder r;
    uint32_t tick = 1000;
    const int S = 40;   // an empty pad (row 6)
    CHECK(!gScenes[S].used, "factory: bottom rows empty");
    CHECK(gScenes[0].used && gScenes[31].used, "factory: top rows used");

    // 1. 2-bar take, ramp on A, constant on B, 1-sample pulses on G1 every beat
    r.Arm(S, 0x1F, RST_IMMEDIATE, 2, 0, tick);
    Run(r, tick, 1000, [](uint32_t t, uint32_t s, int32_t* mv, bool* g, bool&) {
        (void)s; uint32_t rel = t - 1000;
        mv[0] = (int32_t)(rel * 10 + s / 50); mv[1] = 3000; mv[2] = -500; mv[3] = 9000;
        g[0] = (rel % 48 == 5) && s == 100; g[1] = false; });
    const Scene& sc = gScenes[S];
    printf("take 1: len=%u used=%d A recLen=%u offset=%d edges G1=%u\n", sc.lengthTicks, sc.used, sc.lane[0].recLen, sc.lane[0].offsetMv, sc.lane[4].edges);
    CHECK(r.state == RS_IDLE && sc.used && sc.lengthTicks == 384, "2-bar take finished");
    CHECK(sc.lane[0].mode == LM_REC && sc.lane[1].mode == LM_REC && sc.lane[5].mode != LM_REC, "armed lanes REC, G2 untouched");
    { ChainReader rd; int32_t a10 = EvalRecCv(sc.lane[0], rd, 10 << 8, 100), b = EvalRecCv(sc.lane[1], rd, 77 << 8, 100);
      int32_t c = EvalRecCv(sc.lane[2], rd, 5 << 8, 100), d = EvalRecCv(sc.lane[3], rd, 5 << 8, 100);
      printf("A@10=%d (expect ~105) B=%d C=%d (clamped 0) D=%d (clamped 5000)\n", a10, b, c, d);
      CHECK(abs(a10 - 105) <= 3, "box-filter average"); CHECK(abs(b - 3000) <= 2, "constant"); CHECK(c == 0 && abs(d - 5000) <= 1, "clamp");
      int32_t half = EvalRecCv(sc.lane[0], rd, (10 << 8) + 128, 100);
      CHECK(abs(half - 110) <= 3, "interpolation %d", half); }
    { ChainReader rd; GateCursor gc; int highs = 0, rises = 0; bool last = false;
      for (uint32_t p = 0; p < 384u * 256; p += 64) { bool h = EvalRecGate(sc.lane[4], rd, gc, p); highs += h; rises += (h && !last); last = h; }
      printf("G1: %d rises (expect 8), edges %u\n", rises, sc.lane[4].edges);
      CHECK(rises == 8, "short pulses kept"); }

    // 2. Overdub B at 50 %: 3000 old + 1000 new -> ~2000, keeps length
    uint16_t freeBefore = PoolFreeBlocks();
    r.Arm(S, 0x02, RST_IMMEDIATE, 4, 128, tick);
    Run(r, tick, 1000, [](uint32_t, uint32_t, int32_t* mv, bool* g, bool&) { mv[0]=mv[1]=mv[2]=mv[3]=1000; g[0]=g[1]=false; });
    { ChainReader rd; int32_t b = EvalRecCv(gScenes[S].lane[1], rd, 50 << 8, 100);
      printf("overdub B=%d (expect ~2000) len=%u\n", b, gScenes[S].lengthTicks);
      CHECK(abs(b - 2000) < 20, "overdub mix"); CHECK(gScenes[S].lengthTicks == 384, "overdub keeps length"); }

    // 3. Undo -> B back to 3000; redo -> 2000
    CHECK(r.Undo() == S, "undo");
    { ChainReader rd; CHECK(abs(EvalRecCv(gScenes[S].lane[1], rd, 50 << 8, 100) - 3000) <= 2, "undo restores"); }
    r.Undo();
    { ChainReader rd; CHECK(abs(EvalRecCv(gScenes[S].lane[1], rd, 50 << 8, 100) - 2000) < 20, "redo"); }
    (void)freeBefore;

    // 4. Clear then undo
    r.Clear(S); CHECK(!gScenes[S].used, "clear");
    r.Undo();   CHECK(gScenes[S].used && gScenes[S].lane[0].mode == LM_REC, "undo clear");

    // 5. Free length, stop pressed at 2.6 beats -> 3 beats (runs on to it)
    r.Arm(S + 1, 0x01, RST_IMMEDIATE, 0, 0, tick);
    uint32_t t0 = tick;
    Run(r, tick, 2000, [](uint32_t, uint32_t, int32_t* mv, bool* g, bool&) { mv[0]=mv[1]=mv[2]=mv[3]=2500; g[0]=g[1]=false; }, (int)(t0 + 125));
    printf("free take: len=%u (expect 144)\n", gScenes[S + 1].lengthTicks);
    CHECK(gScenes[S + 1].lengthTicks == 144, "stop rounds to nearest beat");

    // 6. Start on next bar, and on gate
    r.Arm(S + 2, 0x01, RST_BAR, 1, 0, 1201);
    CHECK(r.state == RS_ARMED, "armed");
    { uint32_t t = 1201; Run(r, t, 1000, [](uint32_t, uint32_t, int32_t* mv, bool* g, bool&) { mv[0]=mv[1]=mv[2]=mv[3]=0; g[0]=g[1]=false; });
      printf("bar start: finished at tick %u (expect 1344+192=1536)\n", t); CHECK(t == 1537, "next-bar start + 1 bar"); }

    // 7. Clean-up: clear everything, then pool should only hold the undo copy
    for (int s = 0; s < NUM_SCENES; s++) r.Clear(s);
    r.Clear(0);   // pushes undo again, freeing the previous undo copy
    printf("pool after clearing: %u / %u free\n", PoolFreeBlocks(), total);
    CHECK(PoolFreeBlocks() == total, "no leaked blocks");

#if POOL_BLOCKS < 200
    // 8. Pool full: 16-bar take on 4 lanes can't fit; cut at a whole beat
    r.Arm(S, 0x0F, RST_IMMEDIATE, 16, 0, tick);
    Run(r, tick, 4000, [](uint32_t, uint32_t, int32_t* mv, bool* g, bool&) { mv[0]=mv[1]=mv[2]=mv[3]=1234; g[0]=g[1]=false; });
    printf("pool full: poolFull=%d len=%u (multiple of 48), free=%u\n", r.poolFull, gScenes[S].lengthTicks, PoolFreeBlocks());
    CHECK(r.poolFull && gScenes[S].lengthTicks % 48 == 0 && gScenes[S].lengthTicks > 0, "cut at beat");
#endif

    printf(fails ? "\n%d FAILURES\n" : "\nALL PASSED\n", fails);
    return fails != 0;
}
