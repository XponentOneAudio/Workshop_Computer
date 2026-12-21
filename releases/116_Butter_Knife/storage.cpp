// Project storage: settings, song chain and the 16 patterns.
//
// Layout at FLASH_OFFSET:  Header | Globals | Pattern × 16
// The checksum covers everything after the header. The header records the
// sizes, so a project saved by a firmware with a different layout is
// ignored rather than misread.

#include "storage.h"
#include "shared.h"

#include <string.h>
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico/time.h"

namespace {

const uint32_t MAGIC        = 0x314E4B42;   // "BKN1"
const uint32_t REGION_SIZE  = PROJECT_REGION_SIZE;
const uint32_t FLASH_OFFSET = PROJECT_OFFSET;

struct Header {
    uint32_t magic;
    uint16_t globalsSize;
    uint16_t patternSize;
    uint32_t payloadSize;
    uint32_t checksum;
};

// Everything from SharedState worth keeping (not the transport or UI).
struct Globals {
    uint8_t   scale, root, melProgram, drumProgram;
    int16_t   seqRowOffset, liveBase;
    uint16_t  drumMute;
    uint8_t   laneNote[NUM_LANES];
    ChanMix   mix[2];
    uint8_t   revDecay, masterVol;
    uint8_t   curPat, songMode, songLoop, songLen;
    SongEntry song[SONG_MAX];
};

const uint32_t PAYLOAD = sizeof(Globals) + sizeof(Pattern) * NUM_PATTERNS;
static_assert(sizeof(Header) + PAYLOAD <= REGION_SIZE, "project too big");

void Collect(Globals& g)
{
    memset(&g, 0, sizeof g);
    g.scale = gS.scale; g.root = gS.root;
    g.melProgram = gS.melProgram; g.drumProgram = gS.drumProgram;
    g.seqRowOffset = gS.seqRowOffset; g.liveBase = gS.liveBase;
    g.drumMute = gS.drumMute;
    for (int i = 0; i < NUM_LANES; i++) g.laneNote[i] = gS.laneNote[i];
    for (int t = 0; t < 2; t++) {
        const volatile ChanMix& m = gS.mix[t];
        g.mix[t].vol = m.vol; g.mix[t].pan = m.pan; g.mix[t].expr = m.expr;
        g.mix[t].rev = m.rev; g.mix[t].bend = m.bend; g.mix[t].tune = m.tune;
        g.mix[t].hold = m.hold; g.mix[t].sost = m.sost;
    }
    g.revDecay = gS.revDecay; g.masterVol = gS.masterVol;
    g.curPat = gS.curPat; g.songMode = gS.songMode;
    g.songLoop = gS.songLoop; g.songLen = gS.songLen;
    for (int i = 0; i < SONG_MAX; i++) {
        g.song[i].pattern = gS.song[i].pattern;
        g.song[i].repeats = gS.song[i].repeats;
    }
}

// The payload as one virtual byte stream: Globals, then the patterns
// straight from RAM.
void PayloadRead(const Globals& g, uint32_t off, uint8_t* dst, uint32_t n)
{
    while (n) {
        const uint8_t* src;
        uint32_t avail;
        if (off < sizeof(Globals)) {
            src = (const uint8_t*)&g + off;
            avail = sizeof(Globals) - off;
        } else {
            uint32_t po = off - sizeof(Globals);
            src = (const uint8_t*)(const void*)gPat + po;
            avail = PAYLOAD - off;
        }
        uint32_t k = n < avail ? n : avail;
        memcpy(dst, src, k);
        dst += k; off += k; n -= k;
    }
}

uint32_t Checksum(const uint8_t* p, uint32_t n, uint32_t h)
{
    for (uint32_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }   // FNV-1a
    return h;
}

uint8_t sector[FLASH_SECTOR_SIZE];

}  // namespace

// Core 0 runs from RAM, but its MIDI file player reads flash. Ask it to
// keep off (see SharedState::flashBusy) for the duration of each operation.
static uint32_t FlashOpBegin()
{
    gS.flashBusy = 1;
    __dmb();
    uint8_t req = (uint8_t)(gS.flashReq + 1);
    gS.flashReq = req;
    __dmb();
    uint32_t t0 = time_us_32();
    while (gS.flashAck != req && time_us_32() - t0 < 10000) {}
    return save_and_disable_interrupts();
}

static void FlashOpEnd(uint32_t irq)
{
    restore_interrupts(irq);
    __dmb();
    gS.flashBusy = 0;
}

// Erase (if `erase`) and program one 4 KB sector at an absolute flash offset.
static void WriteSectorAt(uint32_t flashOffset, const uint8_t* data, bool erase)
{
    uint32_t irq = FlashOpBegin();
    if (erase) flash_range_erase(flashOffset, FLASH_SECTOR_SIZE);
    flash_range_program(flashOffset, data, FLASH_SECTOR_SIZE);
    FlashOpEnd(irq);
}

static void EraseSectorAt(uint32_t flashOffset)
{
    uint32_t irq = FlashOpBegin();
    flash_range_erase(flashOffset, FLASH_SECTOR_SIZE);
    FlashOpEnd(irq);
}

static void WriteSector(uint32_t start, bool erase)
{
    WriteSectorAt(FLASH_OFFSET + start, sector, erase);
}

static const Header* FlashHeader()
{
    return (const Header*)(XIP_BASE + FLASH_OFFSET);
}

static bool HeaderValid(const Header& h)
{
    return h.magic == MAGIC && h.globalsSize == sizeof(Globals) &&
           h.patternSize == sizeof(Pattern) && h.payloadSize == PAYLOAD;
}

bool ProjectSave()
{
    static Globals g;
    Collect(g);

    const uint32_t total   = sizeof(Header) + PAYLOAD;
    const uint32_t sectors = (total + FLASH_SECTOR_SIZE - 1) / FLASH_SECTOR_SIZE;
    const uint32_t first   = FLASH_SECTOR_SIZE - sizeof(Header);   // payload bytes in sector 0

    // 1. Erase sector 0 (the header) so a power cut part-way leaves
    //    "no project" rather than a corrupt one.
    EraseSectorAt(FLASH_OFFSET);

    // 2. The rest of the payload, sector by sector.
    for (uint32_t s = 1; s < sectors; s++) {
        uint32_t from = s * FLASH_SECTOR_SIZE - sizeof(Header);
        uint32_t n = PAYLOAD - from;
        if (n > FLASH_SECTOR_SIZE) n = FLASH_SECTOR_SIZE;
        memset(sector, 0xFF, sizeof sector);
        PayloadRead(g, from, sector, n);
        WriteSector(s * FLASH_SECTOR_SIZE, true);
    }

    // 3. Sector 0: header + start of the payload. The checksum is taken
    //    over what is actually in flash, so patterns edited during the
    //    save can't make it disagree with itself.
    uint32_t n0 = PAYLOAD < first ? PAYLOAD : first;
    memset(sector, 0xFF, sizeof sector);
    PayloadRead(g, 0, sector + sizeof(Header), n0);
    Header h = {MAGIC, (uint16_t)sizeof(Globals), (uint16_t)sizeof(Pattern), PAYLOAD, 2166136261u};
    h.checksum = Checksum(sector + sizeof(Header), n0, h.checksum);
    if (PAYLOAD > first)
        h.checksum = Checksum((const uint8_t*)(XIP_BASE + FLASH_OFFSET + FLASH_SECTOR_SIZE),
                              PAYLOAD - first, h.checksum);
    memcpy(sector, &h, sizeof h);
    WriteSector(0, false);

    // 4. Read it back.
    const Header& fh = *FlashHeader();
    if (!HeaderValid(fh)) return false;
    const uint8_t* payload = (const uint8_t*)(XIP_BASE + FLASH_OFFSET + sizeof(Header));
    return Checksum(payload, PAYLOAD, 2166136261u) == fh.checksum;
}

bool ProjectLoad()
{
    const Header& h = *FlashHeader();
    if (!HeaderValid(h)) return false;
    const uint8_t* payload = (const uint8_t*)(XIP_BASE + FLASH_OFFSET + sizeof(Header));
    if (Checksum(payload, PAYLOAD, 2166136261u) != h.checksum) return false;

    static Globals g;
    memcpy(&g, payload, sizeof g);
    gS.scale = g.scale < 8 ? g.scale : 0;
    gS.root = g.root % 12;
    gS.melProgram = g.melProgram & 0x7F; gS.drumProgram = g.drumProgram & 0x7F;
    gS.seqRowOffset = g.seqRowOffset; gS.liveBase = g.liveBase;
    gS.drumMute = g.drumMute;
    for (int i = 0; i < NUM_LANES; i++) gS.laneNote[i] = g.laneNote[i] & 0x7F;
    for (int t = 0; t < 2; t++) {
        volatile ChanMix& m = gS.mix[t];
        m.vol = g.mix[t].vol; m.pan = g.mix[t].pan; m.expr = g.mix[t].expr;
        m.rev = g.mix[t].rev; m.bend = g.mix[t].bend; m.tune = g.mix[t].tune;
        m.hold = g.mix[t].hold; m.sost = g.mix[t].sost;
    }
    gS.revDecay = g.revDecay; gS.masterVol = g.masterVol;
    gS.curPat = g.curPat < NUM_PATTERNS ? g.curPat : 0;
    gS.songMode = g.songMode ? 1 : 0;
    gS.songLoop = g.songLoop ? 1 : 0;
    gS.songLen = g.songLen <= SONG_MAX ? g.songLen : 0;
    for (int i = 0; i < SONG_MAX; i++) {
        gS.song[i].pattern = g.song[i].pattern < NUM_PATTERNS ? g.song[i].pattern : 0;
        gS.song[i].repeats = g.song[i].repeats ? g.song[i].repeats : 1;
    }
    gS.songPos = gS.songRep = 0;
    gS.songCursor = gS.songLen;
    gS.queuedPat = -1;

    volatile uint8_t* dst = (volatile uint8_t*)gPat;
    const uint8_t* src = payload + sizeof(Globals);
    for (uint32_t i = 0; i < sizeof(Pattern) * NUM_PATTERNS; i++) dst[i] = src[i];
    for (int p = 0; p < NUM_PATTERNS; p++) {
        uint8_t L = gPat[p].length;
        if (L < 1 || L > MAX_STEPS) gPat[p].length = 16;
    }
    gS.projectLoaded = 1;
    return true;
}

// ── Project image (for the web editor's backup) ──────────────────────
uint32_t ProjectImageSize() { return sizeof(Header) + PAYLOAD; }

bool ProjectImageValid()
{
    const Header& h = *FlashHeader();
    if (!HeaderValid(h)) return false;
    const uint8_t* payload = (const uint8_t*)(XIP_BASE + FLASH_OFFSET + sizeof(Header));
    return Checksum(payload, PAYLOAD, 2166136261u) == h.checksum;
}

// ── MIDI file slots ──────────────────────────────────────────────────
static uint32_t SlotOffset(int slot) { return FILE_BASE_OFFSET + (uint32_t)slot * FILE_SLOT_SIZE; }

static bool SlotValid(int slot, FileHeader* out)
{
    const FileHeader* h = (const FileHeader*)(XIP_BASE + SlotOffset(slot));
    if (h->magic != FILE_MAGIC || h->count > FILE_MAX_EVENTS) return false;
    const uint8_t* ev = (const uint8_t*)(h + 1);
    if (Checksum(ev, h->count * sizeof(FileEvent), 2166136261u) != h->checksum) return false;
    if (out) memcpy(out, h, sizeof *out);
    return true;
}

void FilesScan()
{
    uint8_t valid = 0;
    for (int s = 0; s < FILE_SLOTS; s++) {
        FileHeader h;
        if (SlotValid(s, &h)) {
            valid |= (uint8_t)(1u << s);
            gS.fileCount[s] = h.count;
            gS.fileLen[s] = h.length;
            for (int i = 0; i < 16; i++) gS.fileName[s][i] = (char)(h.name[i] & 0x7F);
        } else {
            gS.fileCount[s] = 0;
            gS.fileLen[s] = 0;
            for (int i = 0; i < 16; i++) gS.fileName[s][i] = 0;
        }
    }
    __dmb();
    gS.fileValid = valid;
}

uint32_t FileImageSize(int slot)
{
    if (!((gS.fileValid >> slot) & 1u)) return 0;
    return sizeof(FileHeader) + gS.fileCount[slot] * sizeof(FileEvent);
}

const uint8_t* RegionFlash(int region)
{
    return (const uint8_t*)(XIP_BASE + (region == 0 ? FLASH_OFFSET : SlotOffset(region - 1)));
}

// ── Writing a region in chunks ───────────────────────────────────────
// Sector 0 holds the header. It's erased at the start (so an interrupted
// transfer leaves nothing valid) and programmed last, from RAM.
namespace {
struct RegionWriter {
    bool     active = false;
    int      region = 0;
    uint32_t base = 0, total = 0, received = 0;
    int      curSector = -1;
    uint8_t  sec0[FLASH_SECTOR_SIZE];
    uint8_t* cur = sector;               // shared with ProjectSave (never at the same time)
} rw;

void FlushCur()
{
    if (rw.curSector > 0)
        WriteSectorAt(rw.base + (uint32_t)rw.curSector * FLASH_SECTOR_SIZE, rw.cur, true);
    rw.curSector = -1;
}
}  // namespace

bool RegionBegin(int region, uint32_t total)
{
    rw.active = false;
    if (region < 0 || region > FILE_SLOTS) return false;
    uint32_t max = region == 0 ? REGION_SIZE : FILE_SLOT_SIZE;
    if (total < 16 || total > max) return false;
    if (region > 0) {                    // stop the player using this slot
        gS.fileValid &= (uint8_t)~(1u << (region - 1));
        __dmb();
    }
    rw.region = region;
    rw.base = region == 0 ? FLASH_OFFSET : SlotOffset(region - 1);
    rw.total = total;
    rw.received = 0;
    rw.curSector = -1;
    memset(rw.sec0, 0xFF, sizeof rw.sec0);
    EraseSectorAt(rw.base);
    rw.active = true;
    return true;
}

bool RegionData(uint32_t offset, const uint8_t* data, uint32_t n)
{
    if (!rw.active || offset != rw.received || offset + n > rw.total) return false;
    while (n) {
        uint32_t sec = offset / FLASH_SECTOR_SIZE;
        uint32_t in = offset % FLASH_SECTOR_SIZE;
        uint32_t k = FLASH_SECTOR_SIZE - in;
        if (k > n) k = n;
        if (sec == 0) {
            memcpy(rw.sec0 + in, data, k);
        } else {
            if ((int)sec != rw.curSector) {
                FlushCur();
                rw.curSector = (int)sec;
                memset(rw.cur, 0xFF, FLASH_SECTOR_SIZE);
            }
            memcpy(rw.cur + in, data, k);
        }
        offset += k; data += k; n -= k;
    }
    rw.received = offset;
    return true;
}

// Finish: returns true if what's now in flash is valid. A project is
// loaded into RAM straight away (the caller must have stopped playback).
bool RegionEnd()
{
    if (!rw.active) return false;
    rw.active = false;
    if (rw.received != rw.total) return false;
    FlushCur();
    WriteSectorAt(rw.base, rw.sec0, false);    // erased in RegionBegin
    if (rw.region == 0) return ProjectLoad();
    FilesScan();
    return (gS.fileValid >> (rw.region - 1)) & 1u;
}

void RegionErase(int region)
{
    if (region < 1 || region > FILE_SLOTS) return;
    gS.fileValid &= (uint8_t)~(1u << (region - 1));
    __dmb();
    EraseSectorAt(SlotOffset(region - 1));
    FilesScan();
}
