// Inkblot: save to flash. See storage.h.
//
// Based on 116_Butter_Knife's storage.cpp (sector-by-sector writes while
// core 0 runs from RAM, size-checked header, checksum read back), extended
// to two alternating slots and spread over many calls.
//
// Slot layout:  sector 0 = Header (64 bytes) + start of the payload
//               Payload  = SavedSettings | Scene x 64 | pool next table | pool data
//
// A save: erase sector 0 of the target slot (so it reads as invalid), write
// the other sectors (skipping any already identical), program sector 0 with
// the header last, then read the whole slot back and check its CRC.

#include "storage.h"
#include "scenes.h"
#include "pool.h"

#include <string.h>

#ifdef INKBLOT_HOST_TEST
// Desktop tests: flash is a RAM array (see tests/storage_test.cpp).
#define FLASH_SECTOR_SIZE 4096u
extern uint8_t gFakeFlash[];
extern int     gFakeFlashOpsLeft;      // < 0 = unlimited; 0 = "power cut"
static const uint8_t* FlashPtr(uint32_t off) { return gFakeFlash + off; }
static void FlashErase(uint32_t off)
{
    if (gFakeFlashOpsLeft == 0) return;
    if (gFakeFlashOpsLeft > 0) gFakeFlashOpsLeft--;
    memset(gFakeFlash + off, 0xFF, FLASH_SECTOR_SIZE);
}
static void FlashProgram(uint32_t off, const uint8_t* src)
{
    if (gFakeFlashOpsLeft == 0) return;
    if (gFakeFlashOpsLeft > 0) gFakeFlashOpsLeft--;
    for (uint32_t i = 0; i < FLASH_SECTOR_SIZE; i++) gFakeFlash[off + i] &= src[i];   // like NOR flash
}
#else
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#endif

namespace {

const uint32_t MAGIC        = 0x314B4E49;   // "INK1"
const uint16_t VERSION      = 1;
const uint32_t SLOT_SIZE    = 256 * 1024;
const uint32_t HEADER_BYTES = 64;

#ifndef INKBLOT_HOST_TEST
const uint32_t REGION_OFFSET = PICO_FLASH_SIZE_BYTES - 2 * SLOT_SIZE;   // 0x180000 on 2 MB
#endif

struct Header {
    uint32_t magic;
    uint16_t version;
    uint16_t headerBytes;
    uint32_t seq;
    uint32_t payloadBytes;
    uint16_t settingsBytes;
    uint16_t sceneBytes;
    uint16_t numScenes;
    uint16_t poolBlocks;
    uint16_t blockBytes;
    uint16_t pad;
    uint32_t crc;
};
static_assert(sizeof(Header) <= HEADER_BYTES, "header too big");

const uint32_t SETTINGS_BYTES = sizeof(SavedSettings);
const uint32_t SCENES_BYTES   = sizeof(Scene) * NUM_SCENES;
const uint32_t NEXT_BYTES     = sizeof(uint16_t) * POOL_BLOCKS;
const uint32_t DATA_BYTES     = POOL_BLOCK_BYTES * POOL_BLOCKS;
const uint32_t PAYLOAD        = SETTINGS_BYTES + SCENES_BYTES + NEXT_BYTES + DATA_BYTES;
const uint32_t TOTAL          = HEADER_BYTES + PAYLOAD;
const uint32_t SECTORS        = (TOTAL + FLASH_SECTOR_SIZE - 1) / FLASH_SECTOR_SIZE;
static_assert(TOTAL <= SLOT_SIZE, "a save does not fit in one slot");

// ── Flash access (offsets within the two-slot region) ────────────────
#ifndef INKBLOT_HOST_TEST
const uint8_t* FlashPtr(uint32_t off) { return (const uint8_t*)(XIP_BASE + REGION_OFFSET + off); }

// Interrupts off on this core only. Core 0 runs entirely from RAM
// (copy_to_ram), so it carries on producing audio throughout.
void FlashErase(uint32_t off)
{
    uint32_t irq = save_and_disable_interrupts();
    flash_range_erase(REGION_OFFSET + off, FLASH_SECTOR_SIZE);
    restore_interrupts(irq);
}
void FlashProgram(uint32_t off, const uint8_t* src)
{
    uint32_t irq = save_and_disable_interrupts();
    flash_range_program(REGION_OFFSET + off, src, FLASH_SECTOR_SIZE);
    restore_interrupts(irq);
}
#endif

// ── CRC32 (IEEE, as zlib) ────────────────────────────────────────────
uint32_t sCrcTable[256];
bool sCrcReady = false;

void CrcInit()
{
    if (sCrcReady) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        sCrcTable[i] = c;
    }
    sCrcReady = true;
}

uint32_t CrcUpdate(uint32_t crc, const uint8_t* p, uint32_t n)
{
    crc = ~crc;
    while (n--) crc = sCrcTable[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// ── The payload as one byte stream, straight from RAM ────────────────
void PayloadRead(uint32_t off, uint8_t* dst, uint32_t n)
{
    struct Seg { const uint8_t* p; uint32_t len; };
    const Seg segs[4] = {
        {(const uint8_t*)&gSaveSettings, SETTINGS_BYTES},
        {(const uint8_t*)gScenes,        SCENES_BYTES},
        {(const uint8_t*)PoolNext(),     NEXT_BYTES},
        {PoolData(),                     DATA_BYTES},
    };
    uint32_t base = 0;
    for (int i = 0; i < 4 && n; i++) {
        uint32_t end = base + segs[i].len;
        if (off < end) {
            uint32_t k = end - off;
            if (k > n) k = n;
            memcpy(dst, segs[i].p + (off - base), k);
            dst += k; off += k; n -= k;
        }
        base = end;
    }
}

bool HeaderValid(const Header& h)
{
    return h.magic == MAGIC && h.version == VERSION && h.headerBytes == HEADER_BYTES &&
           h.payloadBytes == PAYLOAD && h.settingsBytes == SETTINGS_BYTES &&
           h.sceneBytes == sizeof(Scene) && h.numScenes == NUM_SCENES &&
           h.poolBlocks == POOL_BLOCKS && h.blockBytes == POOL_BLOCK_BYTES;
}

// A slot is good if its header matches this firmware and the CRC of the
// payload in flash agrees.
bool SlotValid(int slot, uint32_t* seq)
{
    Header h;
    memcpy(&h, FlashPtr(slot * SLOT_SIZE), sizeof h);
    if (!HeaderValid(h)) return false;
    if (CrcUpdate(0, FlashPtr(slot * SLOT_SIZE + HEADER_BYTES), PAYLOAD) != h.crc) return false;
    if (seq) *seq = h.seq;
    return true;
}

// Save state (core 1)
int      sCurrent = -1;        // slot holding the newest good save
uint32_t sSeq = 0;
int      sTarget = 0;
uint32_t sStep = 0;
uint32_t sCrc = 0;
uint32_t sWritten = 0;         // sectors actually erased + programmed (for tests)
uint8_t  sSector0[FLASH_SECTOR_SIZE];
uint8_t  sBuf[FLASH_SECTOR_SIZE];

}  // namespace

SavedSettings gSaveSettings;

uint32_t StorageSaveBytes() { return TOTAL; }

bool StorageLoad(SavedSettings& out)
{
    CrcInit();
    uint32_t seqA = 0, seqB = 0;
    bool a = SlotValid(0, &seqA), b = SlotValid(1, &seqB);
    if (!a && !b) { sCurrent = -1; sSeq = 0; return false; }
    int slot = (a && b) ? ((int32_t)(seqB - seqA) > 0 ? 1 : 0) : (b ? 1 : 0);
    sCurrent = slot;
    sSeq = slot ? seqB : seqA;

    const uint8_t* p = FlashPtr(slot * SLOT_SIZE + HEADER_BYTES);
    memcpy(&out, p, SETTINGS_BYTES);                p += SETTINGS_BYTES;
    memcpy((void*)gScenes, p, SCENES_BYTES);        p += SCENES_BYTES;
    memcpy(PoolNext(), p, NEXT_BYTES);              p += NEXT_BYTES;
    memcpy(PoolData(), p, DATA_BYTES);

    // Rebuild the free list from the chains the scenes use. Anything else
    // (an undo copy at the time of the save) becomes free. A lane whose
    // chain is damaged is switched off rather than played.
    PoolRebuildBegin();
    for (int s = 0; s < NUM_SCENES; s++) {
        Scene& sc = gScenes[s];
        if (sc.lengthTicks == 0 || sc.lengthTicks > MAX_TAKE_TICKS) sc.lengthTicks = 4 * TICKS_PER_BAR;
        for (int l = 0; l < NUM_LANES; l++) {
            Lane& L = sc.lane[l];
            if (L.mode >= LM_COUNT) L.mode = LM_OFF;
            if (L.data == POOL_NONE) {
                if (L.mode == LM_REC) L.mode = LM_OFF;
                continue;
            }
            if (!PoolClaimChain(L.data)) { L.data = POOL_NONE; L.mode = LM_OFF; L.recLen = 0; L.edges = 0; }
        }
    }
    PoolRebuildEnd();
    return true;
}

void StorageBeginSave()
{
    CrcInit();
    if (sCurrent < 0) {
        // First save since boot found nothing: still check which slot is
        // newer, in case one is valid but wasn't loaded.
        uint32_t sa = 0, sb = 0;
        bool a = SlotValid(0, &sa), b = SlotValid(1, &sb);
        if (a || b) {
            sCurrent = (a && b) ? ((int32_t)(sb - sa) > 0 ? 1 : 0) : (b ? 1 : 0);
            sSeq = sCurrent ? sb : sa;
        }
    }
    sTarget = (sCurrent == 0) ? 1 : 0;
    sStep = 0;
    sCrc = 0;
    sWritten = 0;
}

uint8_t StorageProgress() { return (uint8_t)(sStep * 100u / (SECTORS + 2)); }

int StorageStep()
{
    const uint32_t slotBase = (uint32_t)sTarget * SLOT_SIZE;

    if (sStep == 0) {
        // Sector 0: build it (header filled in at the end) and erase the
        // target's header so a half-written slot never looks valid.
        memset(sSector0, 0xFF, sizeof sSector0);
        uint32_t n0 = FLASH_SECTOR_SIZE - HEADER_BYTES;
        if (n0 > PAYLOAD) n0 = PAYLOAD;
        PayloadRead(0, sSector0 + HEADER_BYTES, n0);
        sCrc = CrcUpdate(0, sSector0 + HEADER_BYTES, n0);
        FlashErase(slotBase);
        sWritten++;
        sStep++;
        return 0;
    }

    if (sStep < SECTORS) {
        uint32_t from = sStep * FLASH_SECTOR_SIZE - HEADER_BYTES;   // payload offset
        uint32_t n = PAYLOAD - from;
        if (n > FLASH_SECTOR_SIZE) n = FLASH_SECTOR_SIZE;
        memset(sBuf, 0xFF, sizeof sBuf);
        PayloadRead(from, sBuf, n);
        sCrc = CrcUpdate(sCrc, sBuf, n);
        uint32_t off = slotBase + sStep * FLASH_SECTOR_SIZE;
        if (memcmp(FlashPtr(off), sBuf, FLASH_SECTOR_SIZE) != 0) {   // skip unchanged sectors
            FlashErase(off);
            FlashProgram(off, sBuf);
            sWritten++;
        }
        sStep++;
        return 0;
    }

    if (sStep == SECTORS) {
        // Header last: this is the moment the new save becomes real.
        Header h;
        memset(&h, 0, sizeof h);
        h.magic = MAGIC; h.version = VERSION; h.headerBytes = HEADER_BYTES;
        h.seq = sSeq + 1;
        h.payloadBytes = PAYLOAD; h.settingsBytes = SETTINGS_BYTES;
        h.sceneBytes = sizeof(Scene); h.numScenes = NUM_SCENES;
        h.poolBlocks = POOL_BLOCKS; h.blockBytes = POOL_BLOCK_BYTES;
        h.crc = sCrc;
        memset(sSector0, 0xFF, HEADER_BYTES);
        memcpy(sSector0, &h, sizeof h);
        FlashProgram(slotBase, sSector0);
        sStep++;
        return 0;
    }

    // Read the whole slot back.
    uint32_t seq = 0;
    sStep++;
    if (SlotValid(sTarget, &seq) && seq == sSeq + 1) {
        sCurrent = sTarget;
        sSeq = seq;
        return 1;
    }
    FlashErase(slotBase);     // never leave a slot that might half-load
    return -1;
}

#ifdef INKBLOT_HOST_TEST
uint32_t StorageTestSectorsWritten() { return sWritten; }
uint32_t StorageTestSlotSize() { return SLOT_SIZE; }
void     StorageTestForget() { sCurrent = -1; sSeq = 0; }
#endif
