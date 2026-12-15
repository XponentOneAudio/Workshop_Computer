// Inkblot — Launchpad X CV scene recorder for the Workshop Computer
// (designed for the Lumatic Visual Devices Rorschach video synth)
//
// MILESTONE 1: "Hello Launchpad" hardware check. See README.md.
// The full card is specified in DESIGN.md.
//
// Core 0: ProcessSample at 48 kHz — panel, Launchpad events, outputs.
// Core 1: USB host + Launchpad LEDs (launchpad.cpp, from 116_Butter_Knife).

#include "ComputerCard.h"
#include "shared.h"
#include "launchpad.h"

#include "pico/multicore.h"

#include <string.h>

volatile SharedState gS;
EventQueue gEvents;

#define SAMPLE_RATE        48000
#define BEAT_SAMPLES       (SAMPLE_RATE / 2)   // 120 BPM internal beat
#define FULL_SCALE_MV      5000                // Rorschach CV inputs are 0-5 V

// Audio Outs are not calibrated. ComputerCard's range is -2048..2047; this
// is the NOMINAL voltage of +2047. Milestone 1 asks you to measure the real
// value (top row of the grid on Audio Out 2) so later builds can trim it.
#define AUDIO_NOMINAL_FULL_MV 6000

class Inkblot : public ComputerCard
{
public:
    Inkblot()
    {
        memset((void*)&gS, 0, sizeof(gS));
        gS.brightness = DEFAULT_BRIGHTNESS_LEVEL;
    }

protected:
    void ProcessSample() override
    {
        // Launchpad events from core 1 (a few per sample is plenty).
        for (int i = 0; i < 4 && gEvents.tail != gEvents.head; i++) {
            uint32_t tail = gEvents.tail;
            uint32_t ev = gEvents.buf[tail];
            __dmb();
            gEvents.tail = (tail + 1) & (EVENT_QUEUE_SIZE - 1);
            HandleEvent(ev);
        }

        // Switch held down = USB power test (every Launchpad LED on).
        // (In the full card, Down will be Save.)
        gS.powerTest = (SwitchVal() == Switch::Down) ? 1 : 0;

        // Internal 120 BPM beat, only used to flash the logo / LED 6.
        if (++beatCounter >= BEAT_SAMPLES) {
            beatCounter = 0;
            gS.beat = gS.beat + 1;
        }

        UpdateOutputs();
        UpdateLeds();
    }

private:
    uint32_t beatCounter = 0;
    int32_t  slewX = 0, slewY = 0;   // Q16 audio-out values, for glide
    uint32_t padFlash = 0;           // LED 3 brightness after a press

    void HandleEvent(uint32_t ev)
    {
        uint8_t type = ev & 0xFF;
        uint8_t d1 = (ev >> 8) & 0xFF;
        uint8_t d2 = (ev >> 16) & 0xFF;

        if (type == EV_PAD) {
            int x = d1 % 10 - 1, y = d1 / 10 - 1;
            if (x < 0 || x > 7 || y < 0 || y > 7) return;
            uint64_t bit = 1ull << (y * 8 + x);
            if (d2) {
                gS.heldPads = gS.heldPads | bit;
                gS.selX = (uint8_t)x;
                gS.selY = (uint8_t)y;
                gS.selValid = 1;
                gS.lastVelocity = d2;
                padFlash = (uint32_t)d2 * 32;   // up to ~4064
            } else {
                gS.heldPads = gS.heldPads & ~bit;
            }
        } else if (type == EV_BUTTON) {
            int b = ButtonBit(d1);
            if (b < 0) return;
            if (d2) {
                gS.heldButtons = gS.heldButtons | (1u << b);
                if (d1 == CC_UP   && gS.brightness < 7) gS.brightness = gS.brightness + 1;
                if (d1 == CC_DOWN && gS.brightness > 0) gS.brightness = gS.brightness - 1;
                if (d1 == CC_CAPTURE) gS.gate2 = gS.gate2 ^ 1;
            } else {
                gS.heldButtons = gS.heldButtons & ~(1u << b);
            }
        } else if (type == EV_DISCONNECT) {
            gS.heldPads = 0;
            gS.heldButtons = 0;
        }
    }

    // Knob 0..4095 -> 0..5000 mV
    static int32_t KnobToMv(int32_t k) { return k * FULL_SCALE_MV / 4095; }

    // Millivolts -> nominal Audio Out value
    static int32_t MvToAudio(int32_t mv)
    {
        int32_t v = mv * 2047 / AUDIO_NOMINAL_FULL_MV;
        return v > 2047 ? 2047 : v;
    }

    void UpdateOutputs()
    {
        // CV Out 1 (recommended patch: FORM) and CV Out 2 (RANDOM):
        // calibrated 0-5 V from the Main and X knobs. Fully clockwise is
        // exactly 5.000 V on a calibrated Computer.
        CVOutMillivolts(0, KnobToMv(KnobVal(Knob::Main)));
        CVOutMillivolts(1, KnobToMv(KnobVal(Knob::X)));

        // Audio Out 1 / 2 (recommended patch: H-POSITION / V-POSITION):
        // the grid is an XY pad. Column 1..8 -> 0..5 V (nominal) on Audio
        // Out 1, row 1..8 -> 0..5 V on Audio Out 2. Knob Y sets the glide.
        int32_t tx = 0, ty = 0;
        if (gS.selValid) {
            tx = MvToAudio(gS.selX * FULL_SCALE_MV / 7);
            ty = MvToAudio(gS.selY * FULL_SCALE_MV / 7);
        }
        int k = KnobVal(Knob::Y) >> 9;              // 0..7
        if (k == 0) {
            slewX = tx << 16;
            slewY = ty << 16;
        } else {
            int shift = 4 + 2 * k;                  // 6..18: ~1 ms .. ~5 s
            slewX += ((tx << 16) - slewX) >> shift;
            slewY += ((ty << 16) - slewY) >> shift;
        }
        AudioOut1((int16_t)(slewX >> 16));
        AudioOut2((int16_t)(slewY >> 16));

        // Pulse Out 1 (CLR SC): high while any pad is held.
        // Pulse Out 2 (H-MIRROR): toggled by Capture MIDI.
        PulseOut1(gS.heldPads != 0);
        PulseOut2(gS.gate2 != 0);
    }

    void UpdateLeds()
    {
        // 0 top-left: Launchpad connected   1 top-right: Programmer mode OK
        // 2 mid-left: pad pressed (velocity) 3 mid-right: Pulse Out 2
        // 4 bottom-left: Pulse Out 1         5 bottom-right: beat
        LedOn(0, gS.lpConnected);
        LedOn(1, gS.lpProgrammer);
        if (padFlash) padFlash--;   // ~85 ms fade after a hard press
        LedBrightness(2, (uint16_t)(padFlash > 4095 ? 4095 : padFlash));
        LedOn(3, gS.gate2 != 0);
        LedOn(4, gS.heldPads != 0);
        LedOn(5, beatCounter < BEAT_SAMPLES / 8);
    }
};

static void core1_entry()
{
    LaunchpadCore1Main();
}

int main()
{
    set_sys_clock_khz(144000, true);

    // static, not a local: core 0's stack is small (see Butter Knife).
    static Inkblot card;

    multicore_launch_core1(core1_entry);
    card.Run();
}
