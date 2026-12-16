// Inkblot: recording pool. See pool.h.

#include "pool.h"

static uint8_t  sData[POOL_BLOCKS][POOL_BLOCK_BYTES];
static uint16_t sNext[POOL_BLOCKS];
static uint16_t sFreeHead = POOL_NONE;
static volatile uint16_t sFreeCount = 0;   // read by core 1 for the display
volatile uint32_t gPoolGen = 0;

void PoolInit()
{
    for (int i = 0; i < POOL_BLOCKS; i++) sNext[i] = (uint16_t)(i + 1 < POOL_BLOCKS ? i + 1 : POOL_NONE);
    sFreeHead = 0;
    sFreeCount = POOL_BLOCKS;
}

uint16_t PoolFreeBlocks() { return sFreeCount; }

uint8_t*  PoolData() { return &sData[0][0]; }
uint16_t* PoolNext() { return sNext; }

static uint8_t sClaimed[(POOL_BLOCKS + 7) / 8];

static inline bool Claimed(uint16_t b) { return (sClaimed[b >> 3] >> (b & 7)) & 1u; }

void PoolRebuildBegin()
{
    for (unsigned i = 0; i < sizeof sClaimed; i++) sClaimed[i] = 0;
}

static inline void SetClaimed(uint16_t b, bool on)
{
    if (on) sClaimed[b >> 3] |= (uint8_t)(1u << (b & 7));
    else    sClaimed[b >> 3] &= (uint8_t)~(1u << (b & 7));
}

bool PoolClaimChain(uint16_t head)
{
    // Mark as we go: a block that is out of range, already claimed by
    // another chain, or seen earlier in this one (a loop) fails the chain,
    // and the marks made so far are undone.
    uint32_t n = 0;
    bool ok = true;
    for (uint16_t b = head; b != POOL_NONE; b = sNext[b]) {
        if (b >= POOL_BLOCKS || Claimed(b)) { ok = false; break; }
        SetClaimed(b, true);
        n++;
    }
    if (!ok) {
        uint16_t b = head;
        for (uint32_t i = 0; i < n; i++) { SetClaimed(b, false); b = sNext[b]; }
    }
    return ok;
}

void PoolRebuildEnd()
{
    sFreeHead = POOL_NONE;
    uint16_t count = 0;
    for (int i = POOL_BLOCKS - 1; i >= 0; i--) {
        if (Claimed((uint16_t)i)) continue;
        sNext[i] = sFreeHead;
        sFreeHead = (uint16_t)i;
        count++;
    }
    sFreeCount = count;
    PoolTouch();
}

static uint16_t Alloc()
{
    uint16_t b = sFreeHead;
    if (b == POOL_NONE) return POOL_NONE;
    sFreeHead = sNext[b];
    sNext[b] = POOL_NONE;
    sFreeCount = (uint16_t)(sFreeCount - 1);
    return b;
}

void PoolFreeChain(uint16_t head)
{
    if (head != POOL_NONE) PoolTouch();
    uint32_t guard = 0;
    while (head != POOL_NONE && guard++ < POOL_BLOCKS) {
        uint16_t next = sNext[head];
        sNext[head] = sFreeHead;
        sFreeHead = head;
        sFreeCount = (uint16_t)(sFreeCount + 1);
        head = next;
    }
}

// ── ChainWriter ──────────────────────────────────────────────────────
bool ChainWriter::PutByte(uint8_t b)
{
    uint32_t off = bytes % POOL_BLOCK_BYTES;
    if (off == 0) {
        uint16_t nb = Alloc();
        if (nb == POOL_NONE) return false;
        if (tail == POOL_NONE) head = nb; else sNext[tail] = nb;
        tail = nb;
    }
    sData[tail][off] = b;
    bytes++;
    return true;
}

bool ChainWriter::PutSample(uint16_t s)
{
    s &= 0x0FFF;
    if (!pendingValid) {
        pending = s;
        pendingValid = true;
        samples++;
        return true;
    }
    // Pair (a, b) -> a[7:0], a[11:8] | b[3:0] << 4, b[11:4]
    uint16_t a = pending;
    pendingValid = false;
    bool ok = PutByte((uint8_t)a) &&
              PutByte((uint8_t)((a >> 8) | ((s & 0xF) << 4))) &&
              PutByte((uint8_t)(s >> 4));
    if (ok) samples++;
    else samples--;   // the pending sample is lost with this one
    return ok;
}

bool ChainWriter::Flush()
{
    if (!pendingValid) return true;
    uint16_t a = pending;
    pendingValid = false;
    return PutByte((uint8_t)a) && PutByte((uint8_t)(a >> 8));
}

// ── ChainReader ──────────────────────────────────────────────────────
void ChainReader::Attach(uint16_t h)
{
    if (h != head || gen != gPoolGen) {
        head = h;
        gen = gPoolGen;
        cacheBlock = h;
        cacheNum = 0;
    }
}

uint8_t ChainReader::GetByte(uint32_t offset)
{
    if (head == POOL_NONE) return 0;
    uint32_t num = offset / POOL_BLOCK_BYTES;
    if (cacheBlock == POOL_NONE || num < cacheNum) {
        cacheBlock = head;
        cacheNum = 0;
    }
    while (cacheNum < num) {
        uint16_t n = sNext[cacheBlock];
        if (n == POOL_NONE) return 0;   // past the end
        cacheBlock = n;
        cacheNum++;
    }
    return sData[cacheBlock][offset % POOL_BLOCK_BYTES];
}

uint16_t ChainReader::GetSample(uint32_t i)
{
    uint32_t off = (i >> 1) * 3;
    if (!(i & 1)) return (uint16_t)(GetByte(off) | ((GetByte(off + 1) & 0x0F) << 8));
    return (uint16_t)((GetByte(off + 1) >> 4) | (GetByte(off + 2) << 4));
}
