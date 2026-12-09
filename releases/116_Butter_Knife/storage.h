#pragma once
// Project storage in the top 128 KB of the card's flash.
// ProjectSave() erases and programs flash, so call it only from core 1
// (core 0 keeps running its 48 kHz interrupt from RAM: this is a
// copy_to_ram build, so nothing on core 0 touches flash meanwhile).
bool ProjectSave();
bool ProjectLoad();      // false (and nothing changed) if no valid project
