// Inkblot: save to flash (DESIGN.md §9).
//
// Two slots, A and B, at the top of the 2 MB flash, used alternately: each
// save writes the slot that isn't current, header last, so a power cut
// mid-save leaves the previous save intact. At boot the valid slot with the
// higher sequence number is loaded.
//
// Saving runs on core 1, one 4 KB sector per StorageStep() call, so USB is
// serviced between sectors and core 0 (running from RAM) never stops.
// While a save runs, core 0 must not change gScenes or the pool.

#pragma once

#include <stdint.h>

// Global settings kept with the scenes. Fixed size, with room to grow:
// new fields go in 'reserved' so older saves still load.
struct SavedSettings {
    uint16_t bpm10;          // internal tempo x10
    uint8_t  clockSource;
    uint8_t  ppqnIdx;
    uint8_t  quantise;
    uint8_t  tracking;
    uint8_t  stopMode;
    uint8_t  pulse1Role;
    int8_t   tempoPreset;
    uint8_t  brightness;
    uint8_t  armMask;
    uint8_t  reserved[21];
};
static_assert(sizeof(SavedSettings) == 32, "SavedSettings must stay 32 bytes");

// Filled in by core 0 just before it asks core 1 to save.
extern SavedSettings gSaveSettings;

// Core 0, at boot, before core 1 starts. Loads scenes and the pool from
// the newest valid slot. Returns false (and changes nothing) if there is
// no valid save.
bool StorageLoad(SavedSettings& out);

// Core 1: start a save, then call StorageStep() until it returns non-zero:
// 1 = saved and verified, -1 = failed. StorageProgress() is 0..100.
void    StorageBeginSave();
int     StorageStep();
uint8_t StorageProgress();

// Size of one save, for the README and tests.
uint32_t StorageSaveBytes();
