// Inkblot: recording pool (DESIGN.md §10). Core 0 only.
//
// Recordings live in a pool of small fixed-size blocks. Each recorded lane
// is a chain of blocks, linked through a "next" table, so takes of any
// length can share the pool without fragmenting it. Clearing a scene
// simply returns its blocks to the free list.
//
// CV lanes store one 12-bit sample per tick (two samples in three bytes),
// 0..4095 = 0..5000 mV. Gate lanes store the tick numbers at which the
// gate changes state (it starts low), as 16-bit values.

#pragma once

#include <stdint.h>

#define POOL_BLOCK_BYTES 128
#ifndef POOL_BLOCKS
#define POOL_BLOCKS      1152          // 144 KB
#endif
#define POOL_NONE        0xFFFF

#define MAX_TAKE_TICKS   (16 * 192)    // 16 bars at 48 PPQN

void     PoolInit();
uint16_t PoolFreeBlocks();
void     PoolFreeChain(uint16_t head);

// ── Saving and loading (storage.cpp) ─────────────────────────────────
// The raw pool, so a save can copy it to flash and a load back.
uint8_t*  PoolData();          // POOL_BLOCKS * POOL_BLOCK_BYTES bytes
uint16_t* PoolNext();          // POOL_BLOCKS entries
// After loading: PoolRebuildBegin(), then PoolClaimChain() for every
// chain a scene uses, then PoolRebuildEnd() makes every unclaimed block
// free. PoolClaimChain returns false (and claims nothing) for a chain that
// is broken or overlaps one already claimed.
void PoolRebuildBegin();
bool PoolClaimChain(uint16_t head);
void PoolRebuildEnd();

// Bumped whenever chains are freed or scenes swap data, so readers drop
// any cached block (it may now belong to a different chain).
extern volatile uint32_t gPoolGen;
static inline void PoolTouch() { gPoolGen = gPoolGen + 1; }

// Blocks needed to hold one CV lane of n ticks
static inline uint32_t PoolBlocksForCv(uint32_t ticks)
{
    uint32_t bytes = (ticks * 3 + 1) / 2;
    return (bytes + POOL_BLOCK_BYTES - 1) / POOL_BLOCK_BYTES;
}

// mV (0..5000) <-> 12-bit sample
static inline uint16_t MvToSample(int32_t mv)
{
    if (mv < 0) mv = 0;
    if (mv > 5000) mv = 5000;
    return (uint16_t)((mv * 4095 + 2500) / 5000);
}
static inline int32_t SampleToMv(uint32_t s) { return (int32_t)((s * 5000 + 2047) / 4095); }

// ── Writing ──────────────────────────────────────────────────────────
// Appends bytes to a new chain. Fails (returns false) when the pool is
// full; the bytes written so far stay valid.
class ChainWriter
{
public:
    uint16_t head = POOL_NONE;
    uint32_t bytes = 0;

    void Reset() { head = tail = POOL_NONE; bytes = 0; pendingValid = false; }
    bool PutByte(uint8_t b);

    // 12-bit samples, packed in pairs
    bool PutSample(uint16_t s);
    bool Flush();               // write a half-filled pair
    uint32_t samples = 0;

    bool PutEdge(uint16_t tick) { return PutByte((uint8_t)tick) && PutByte((uint8_t)(tick >> 8)); }

private:
    uint16_t tail = POOL_NONE;
    uint16_t pending = 0;
    bool pendingValid = false;
};

// ── Reading ──────────────────────────────────────────────────────────
// Random access with a one-block cache, so sequential playback (forward)
// costs almost nothing.
class ChainReader
{
public:
    void Attach(uint16_t head);
    uint8_t  GetByte(uint32_t offset);
    uint16_t GetSample(uint32_t index);
    uint16_t GetEdge(uint32_t index) { return (uint16_t)(GetByte(index * 2) | (GetByte(index * 2 + 1) << 8)); }

private:
    uint16_t head = POOL_NONE;
    uint32_t gen = 0;
    uint16_t cacheBlock = POOL_NONE;   // pool block index
    uint32_t cacheNum = 0;             // its position in the chain
};
