#pragma once
#include <stdint.h>
// Project storage in the top 128 KB of the card's flash.
// ProjectSave() erases and programs flash, so call it only from core 1
// (core 0 keeps running its 48 kHz interrupt from RAM: this is a
// copy_to_ram build, so nothing on core 0 touches flash meanwhile).
bool ProjectSave();
bool ProjectLoad();      // false (and nothing changed) if no valid project

// MIDI file slots: read headers into gS.file* (boot, and after changes).
void FilesScan();

// For the web editor (core 1 only). Region 0 = project, 1..4 = file slots.
uint32_t ProjectImageSize();
bool     ProjectImageValid();
uint32_t FileImageSize(int slot);              // 0 if empty
const uint8_t* RegionFlash(int region);        // memory-mapped
bool RegionBegin(int region, uint32_t total);
bool RegionData(uint32_t offset, const uint8_t* data, uint32_t n);
bool RegionEnd();
void RegionErase(int region);
