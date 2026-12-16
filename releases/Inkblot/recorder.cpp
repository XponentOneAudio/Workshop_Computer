// Inkblot: recording takes. See recorder.h.

#include "recorder.h"

#include <string.h>

static uint8_t sTargetBars = 0;   // length chosen at Arm, applied at Begin

void Recorder::Arm(int sc, uint8_t mask, uint8_t start, uint8_t lengthBars,
                   uint8_t overdub, uint32_t tickNow)
{
    if (state == RS_RECORDING) return;
    scene = sc;
    armMask = mask;
    startMode = start;
    sTargetBars = lengthBars;
    overdubAmt = overdub;
    poolFull = false;
    state = RS_ARMED;

    switch (start) {
    case RST_BEAT: startTick = (tickNow + TICKS_PER_BEAT - 1) / TICKS_PER_BEAT * TICKS_PER_BEAT; break;
    case RST_BAR:  startTick = (tickNow + TICKS_PER_BAR - 1) / TICKS_PER_BAR * TICKS_PER_BAR;     break;
    default:       startTick = tickNow; break;
    }
}

void Recorder::RequestStop(uint32_t tickNow)
{
    if (state == RS_ARMED) { state = RS_IDLE; return; }
    if (state != RS_RECORDING) return;
    uint32_t rel = tickNow - startTick;
    uint32_t nearest = (rel + TICKS_PER_BEAT / 2) / TICKS_PER_BEAT * TICKS_PER_BEAT;
    if (nearest < TICKS_PER_BEAT) nearest = TICKS_PER_BEAT;
    if (nearest < target) target = nearest;
    stopRequested = true;
}

void Recorder::Reset()
{
    for (int l = 0; l < NUM_LANES; l++) writer[l].Reset();
    state = RS_IDLE;
    scene = -1;
    undoValid = false;
    undoScene = -1;
    poolFull = false;
}

void Recorder::Abort()
{
    FreeWriters();
    state = RS_IDLE;
}

void Recorder::FreeWriters()
{
    for (int l = 0; l < NUM_LANES; l++) {
        PoolFreeChain(writer[l].head);
        writer[l].Reset();
    }
}

void Recorder::Begin(uint32_t tickNow)
{
    startTick = tickNow;
    Scene& sc = gScenes[scene];

    overdubMask = 0;
    for (int l = 0; l < NUM_LANES; l++) {
        writer[l].Reset();
        if (!((armMask >> l) & 1u)) continue;
        const Lane& L = sc.lane[l];
        if (overdubAmt > 0 && L.mode == LM_REC && L.data != POOL_NONE && L.recLen > 0) {
            overdubMask |= (uint8_t)(1u << l);
            oldReader[l].Attach(L.data);
        }
    }
    oldCursor[0] = GateCursor();
    oldCursor[1] = GateCursor();

    if (overdubMask) target = sc.lengthTicks;                       // keep the loop length
    else if (sTargetBars) target = (uint32_t)sTargetBars * TICKS_PER_BAR;
    else target = MAX_TAKE_TICKS;                                   // free: until stopped
    if (target > MAX_TAKE_TICKS) target = MAX_TAKE_TICKS;

    written = 0;
    count = 0;
    stopRequested = false;
    for (int i = 0; i < NUM_CV_LANES; i++) { sum[i] = 0; meanSum[i] = 0; lastAvg[i] = 0; }
    for (int g = 0; g < 2; g++) { gateHigh[g] = false; lastLevel[g] = false; edgeCount[g] = 0; }
    state = RS_RECORDING;
}

bool Recorder::Process(uint32_t tickNow, const int32_t mv[4], const bool gates[2], bool gate1Rising)
{
    bool started = false;

    if (state == RS_ARMED) {
        if (startMode == RST_GATE) {
            if (gate1Rising) { Begin(tickNow); started = true; }
        } else if ((int32_t)(tickNow - startTick) >= 0) {
            Begin(startTick);
            started = true;
        }
    }
    if (state != RS_RECORDING) return started;

    // Write every tick that has finished. (An external clock can jump
    // forward a few ticks at an edge: those repeat the latest average.)
    uint32_t rel = tickNow - startTick;
    while (written < rel && written < target) {
        if (!WriteTick(written)) break;
        written++;
    }

    if (state != RS_RECORDING) return started;   // aborted (pool empty)

    for (int i = 0; i < NUM_CV_LANES; i++) sum[i] += mv[i];
    count++;
    for (int g = 0; g < 2; g++) {
        gateNow[g] = gates[g];
        if (gates[g]) gateHigh[g] = true;
    }

    if (written >= target) Finish();
    return started;
}

bool Recorder::WriteTick(uint32_t i)
{
    // Each lane needs at most one new block per tick. If the pool is
    // nearly empty, give up the undo copy first; if that isn't enough,
    // end the take at the last whole beat.
    if (PoolFreeBlocks() < NUM_LANES) {
        FreeUndo();
        if (PoolFreeBlocks() < NUM_LANES) {
            poolFull = true;
            uint32_t cut = i / TICKS_PER_BEAT * TICKS_PER_BEAT;
            if (cut == 0) { Abort(); return false; }
            target = cut;
            return false;
        }
    }

    Scene& sc = gScenes[scene];
    for (int l = 0; l < NUM_CV_LANES; l++) {
        int32_t avg = count ? sum[l] / (int32_t)count : lastAvg[l];
        lastAvg[l] = avg;
        sum[l] = 0;
        if (!((armMask >> l) & 1u)) continue;
        int32_t v = avg < 0 ? 0 : avg > 5000 ? 5000 : avg;
        if ((overdubMask >> l) & 1u) {
            const Lane& L = sc.lane[l];
            int32_t old = SampleToMv(oldReader[l].GetSample(i % L.recLen));
            v = (v * (256 - overdubAmt) + old * overdubAmt) >> 8;
        }
        writer[l].PutSample(MvToSample(v));
        meanSum[l] += v;
    }

    for (int g = 0; g < 2; g++) {
        int l = NUM_CV_LANES + g;
        bool level = count ? gateHigh[g] : gateNow[g];
        gateHigh[g] = false;
        if (!((armMask >> l) & 1u)) continue;
        if ((overdubMask >> l) & 1u) {
            const Lane& L = sc.lane[l];
            level = level || EvalRecGate(L, oldReader[l], oldCursor[g], (i % L.recLen) << 8);
        }
        if (level != lastLevel[g] && edgeCount[g] < MAX_GATE_EDGES) {
            writer[l].PutEdge((uint16_t)i);
            edgeCount[g]++;
            lastLevel[g] = level;
        }
    }

    count = 0;
    return true;
}

void Recorder::Finish()
{
    for (int l = 0; l < NUM_CV_LANES; l++) writer[l].Flush();

    PushUndo(scene);   // the scene as it was: its old chains stay for undo

    Scene& sc = gScenes[scene];
    for (int l = 0; l < NUM_LANES; l++) {
        if (!((armMask >> l) & 1u)) continue;
        Lane& L = sc.lane[l];
        L.mode = LM_REC;
        L.data = writer[l].head;
        L.recLen = (uint16_t)target;
        if (l < NUM_CV_LANES) {
            L.offsetMv = (int16_t)(target ? meanSum[l] / (int64_t)target : 0);
        } else {
            L.edges = edgeCount[l - NUM_CV_LANES];
        }
        writer[l].Reset();   // the scene owns the chain now
    }
    if (!overdubMask) sc.lengthTicks = (uint16_t)target;
    sc.used = 1;
    sc.family = FAMILY_RECORDED;
    PoolTouch();
    state = RS_IDLE;
}

void Recorder::PushUndo(int s)
{
    FreeUndo();
    memcpy(&undoCopy, &gScenes[s], sizeof(Scene));
    undoScene = s;
    undoValid = true;
}

void Recorder::FreeUndo()
{
    if (!undoValid) return;
    undoValid = false;
    const Scene& cur = gScenes[undoScene];
    for (int l = 0; l < NUM_LANES; l++) {
        uint16_t d = undoCopy.lane[l].data;
        if (d == POOL_NONE) continue;
        bool shared = false;
        for (int k = 0; k < NUM_LANES; k++) if (cur.lane[k].data == d) shared = true;
        if (!shared) PoolFreeChain(d);
    }
}

int Recorder::Undo()
{
    if (!undoValid) return -1;
    if (state != RS_IDLE && scene == undoScene) return -1;
    Scene tmp;
    memcpy(&tmp, &gScenes[undoScene], sizeof(Scene));
    memcpy(&gScenes[undoScene], &undoCopy, sizeof(Scene));
    memcpy(&undoCopy, &tmp, sizeof(Scene));
    PoolTouch();
    return undoScene;
}

void Recorder::Clear(int s)
{
    if (state != RS_IDLE && scene == s) Abort();
    PushUndo(s);
    ClearScene(gScenes[s]);
    PoolTouch();
}

uint32_t Recorder::BlocksNeeded(uint8_t mask, uint32_t ticks)
{
    uint32_t n = 0;
    for (int l = 0; l < NUM_LANES; l++) {
        if (!((mask >> l) & 1u)) continue;
        n += (l < NUM_CV_LANES) ? PoolBlocksForCv(ticks) : 1;
    }
    return n;
}
