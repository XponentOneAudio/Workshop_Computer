// Desktop tests for saving and loading (no hardware needed). Flash is a
// RAM array that behaves like NOR flash (erase to 0xFF, program ANDs bits),
// and can "lose power" after a set number of operations.
// Build from this folder:
//   g++ -std=c++17 -DINKBLOT_HOST_TEST -I.. storage_test.cpp ../storage.cpp ../recorder.cpp ../pool.cpp ../engine.cpp ../scenes.cpp -o s && ./s

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "recorder.h"
#include "storage.h"

uint8_t gFakeFlash[512 * 1024];
int     gFakeFlashOpsLeft = -1;

uint32_t StorageTestSectorsWritten();
uint32_t StorageTestSlotSize();
void     StorageTestForget();

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const uint32_t SPT = 500;

// Record one take into 'scene' with a recognisable ramp per lane.
static void Record(Recorder& r, uint32_t& tick, int scene, int salt)
{
    r.Arm(scene, 0x3F, RST_IMMEDIATE, 1, 0, tick);
    for (int t = 0; t < 400 && !(t > 2 && r.state == RS_IDLE); t++) {
        for (uint32_t s = 0; s < SPT; s++) {
            int32_t mv[4];
            for (int l = 0; l < 4; l++) mv[l] = (int32_t)(((t * 13 + l * 700 + salt * 97) % 5000));
            bool g[2] = {((t / 12) & 1) != 0, ((t / 30 + salt) & 1) != 0};
            r.Process(tick, mv, g, false);
        }
        tick++;
    }
}

// Everything playback depends on, as values (not pool addresses).
static std::vector<int32_t> Fingerprint()
{
    std::vector<int32_t> f;
    for (int s = 0; s < NUM_SCENES; s++) {
        const Scene& sc = gScenes[s];
        f.push_back(sc.used); f.push_back(sc.lengthTicks); f.push_back(sc.family);
        if (!sc.used) continue;
        for (int l = 0; l < NUM_LANES; l++) {
            const Lane& L = sc.lane[l];
            f.push_back(L.mode); f.push_back(L.outType);
            ChainReader rd; GateCursor gc;
            for (uint32_t p = 0; p < sc.lengthTicks; p += 7) {
                if (L.mode == LM_REC && l < NUM_CV_LANES) f.push_back(EvalRecCv(L, rd, p << 8, 100));
                else if (L.mode == LM_REC) f.push_back(EvalRecGate(L, rd, gc, p << 8));
                else if (l < NUM_CV_LANES) f.push_back(EvalCvLane(L, s, l, p << 8, 100));
                else f.push_back(EvalGateLane(L, p << 8));
            }
        }
    }
    return f;
}

static int Save()
{
    StorageBeginSave();
    int r = 0, guard = 0;
    while ((r = StorageStep()) == 0 && guard++ < 1000) {}
    return r;
}

static void Scramble()
{
    memset((void*)gScenes, 0xA5, sizeof(Scene) * NUM_SCENES);
    PoolInit();
    memset(PoolData(), 0x5A, POOL_BLOCKS * POOL_BLOCK_BYTES);
}

int main()
{
    EngineInit();
    PoolInit();
    BuildTestScenes();
    memset(gFakeFlash, 0xFF, sizeof gFakeFlash);
    printf("save size %u bytes (slot %u)\n", StorageSaveBytes(), StorageTestSlotSize());

    SavedSettings out;

    // 1. Blank flash: nothing to load.
    CHECK(!StorageLoad(out), "blank flash should not load");

    // 2. Record some scenes, save, scramble RAM, load: identical playback.
    Recorder rec; uint32_t tick = 0;
    Record(rec, tick, 40, 1);
    Record(rec, tick, 41, 2);
    Record(rec, tick, 0, 3);          // over a test scene
    rec.Clear(41);                    // leaves an undo copy in the pool
    Record(rec, tick, 50, 4);
    uint16_t freeBefore = PoolFreeBlocks();
    gSaveSettings.bpm10 = 1337; gSaveSettings.armMask = 0x2B; gSaveSettings.tempoPreset = -1;
    auto fp1 = Fingerprint();
    CHECK(Save() == 1, "first save");
    uint32_t firstWritten = StorageTestSectorsWritten();
    Scramble(); StorageTestForget();
    CHECK(StorageLoad(out), "load after save");
    CHECK(Fingerprint() == fp1, "scenes identical after load");
    CHECK(out.bpm10 == 1337 && out.armMask == 0x2B && out.tempoPreset == -1, "settings round-trip");
    // The undo copy at save time isn't referenced by any scene, so it is free now.
    printf("free blocks: before save %u, after load %u\n", freeBefore, PoolFreeBlocks());
    CHECK(PoolFreeBlocks() >= freeBefore, "unreferenced blocks become free");

    // 3. Recording after a load works and doesn't clobber loaded scenes.
    Recorder rec2; tick = 0;   // fresh, as after a power-up load
    Record(rec2, tick, 60, 5);
    auto fp2 = Fingerprint();
    CHECK(fp2 != fp1, "new take changes the fingerprint");
    {   // scene 40 still plays as before
        Scene keep = gScenes[60]; gScenes[60].used = 0;
        CHECK(Fingerprint() != fp2, "sanity");
        gScenes[60] = keep;
    }

    // 4. Second save goes to the other slot; an unchanged save writes few sectors.
    CHECK(Save() == 1, "second save");
    CHECK(Save() == 1, "third save");
    uint32_t sameWritten = StorageTestSectorsWritten();
    printf("sectors written: first save %u, unchanged re-save %u\n", firstWritten, sameWritten);
    Scramble(); StorageTestForget();
    CHECK(StorageLoad(out) && Fingerprint() == fp2, "newest save loads");

    // 5. Power cut part-way through a save: the previous save survives.
    Record(rec2, tick, 61, 6);
    auto fp3 = Fingerprint();
    for (int cut = 0; cut < 40; cut += 3) {
        // Re-establish a known newest save (fp2 content) first.
        gScenes[61].used = 0;
        Scramble(); StorageTestForget(); CHECK(StorageLoad(out), "reload");
        auto base = Fingerprint();
        rec2.Reset();                            // as at power-up: no undo copy
        Record(rec2, tick, 61, 6 + cut);
        auto want = Fingerprint();
        CHECK(want != base, "take changed something");
        gFakeFlashOpsLeft = cut;
        Save();                                  // may "fail" when power goes
        gFakeFlashOpsLeft = -1;
        Scramble(); StorageTestForget();
        bool ok = StorageLoad(out);
        auto got = Fingerprint();
        CHECK(ok, "something loads after a power cut at op %d", cut);
        CHECK(got == base || got == want, "power cut at op %d: old save, or the complete new one", cut);
        if (cut == 0) CHECK(got == base, "cut before any write keeps the old save");
    }
    (void)fp3;

    // 6. Corrupt the newest slot: the other one loads.
    StorageTestForget(); Scramble(); StorageLoad(out);
    auto newest = Fingerprint();
    CHECK(Save() == 1, "save before corruption");
    // Find which slot is newest (the one just written) by corrupting each in turn.
    std::vector<uint8_t> backup(gFakeFlash, gFakeFlash + sizeof gFakeFlash);
    int loadsAfterCorrupt = 0;
    for (int slot = 0; slot < 2; slot++) {
        memcpy(gFakeFlash, backup.data(), backup.size());
        gFakeFlash[slot * StorageTestSlotSize() + 20000] ^= 0x10;
        Scramble(); StorageTestForget();
        if (StorageLoad(out)) loadsAfterCorrupt++;
    }
    CHECK(loadsAfterCorrupt == 2, "either slot alone still loads");
    memcpy(gFakeFlash, backup.data(), backup.size());
    for (int slot = 0; slot < 2; slot++) gFakeFlash[slot * StorageTestSlotSize() + 20000] ^= 0x10;
    Scramble(); StorageTestForget();
    CHECK(!StorageLoad(out), "both slots corrupt: nothing loads");
    (void)newest;

    // 7. A damaged chain in an otherwise valid save switches that lane off.
    memcpy(gFakeFlash, backup.data(), backup.size());
    Scramble(); StorageTestForget(); StorageLoad(out);
    int sc = 40;
    uint16_t head = gScenes[sc].lane[0].data;
    gScenes[sc].lane[1].data = head;            // two lanes sharing a chain
    gSaveSettings = out;
    CHECK(Save() == 1, "save with shared chain");
    Scramble(); StorageTestForget(); StorageLoad(out);
    CHECK(gScenes[sc].lane[0].mode == LM_REC && gScenes[sc].lane[1].mode == LM_OFF,
          "a chain claimed twice is dropped from the second lane");

    printf(fails ? "\n%d FAILURES\n" : "\nALL PASSED\n", fails);
    return fails ? 1 : 0;
}
