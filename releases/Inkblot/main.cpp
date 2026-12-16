// Inkblot — Launchpad X CV scene player/recorder for the Workshop Computer
// (designed for the Lumatic Visual Devices Rorschach video synth)
//
// MILESTONE 2: clock, scene launching and test scenes. See README.md.
// The full card is specified in DESIGN.md.
//
// Core 0: ProcessSample at 48 kHz — panel, Launchpad events, clock,
//         scenes and outputs.
// Core 1: USB host + Launchpad LEDs (launchpad.cpp, from 116_Butter_Knife).

#include "ComputerCard.h"
#include "shared.h"
#include "launchpad.h"
#include "scenes.h"
#include "clock.h"
#include "engine.h"

#include "pico/multicore.h"

#include <string.h>

volatile SharedState gS;
EventQueue gEvents;

#define SAMPLE_RATE    48000
#define CONTROL_DIV    8          // lanes are evaluated every 8 samples (6 kHz)
#define GRACE_TICKS    6          // a launch pressed up to 1/32 note late plays at once

// Audio Outs are not calibrated. ComputerCard's range is -2048..2047; this
// is the voltage of +2047. Milestone 1 hardware test: 5 V requested read
// 5.00 V +-0.01 V, so no trim is needed. Inputs are assumed to use the same
// scale.
#define AUDIO_NOMINAL_FULL_MV 6000

// Speed ratios for the Main knob (DESIGN.md §8.2), as num/den.
// Zone 0 is reverse at x1.
struct Ratio { uint8_t num, den; };
static const Ratio kRatios[10] = {
    {1, 1}, {1, 4}, {1, 3}, {1, 2}, {2, 3}, {1, 1}, {3, 2}, {2, 1}, {3, 1}, {4, 1},
};
static const int16_t kRatioEdges[11] = {0, 250, 650, 1050, 1450, 1800, 2300, 2700, 3150, 3600, 4096};
#define RATIO_UNITY_ZONE 5

static const uint16_t kQuantiseTicks[Q_COUNT] = {
    0, TICKS_PER_BEAT, 2 * TICKS_PER_BEAT, TICKS_PER_BAR, 2 * TICKS_PER_BAR, 4 * TICKS_PER_BAR, 0,
};

class Inkblot : public ComputerCard
{
public:
    Inkblot()
    {
        memset((void*)&gS, 0, sizeof(gS));
        gS.playing = -1;
        gS.queued = -1;
        gS.quantise = Q_BAR;
        gS.tempoPreset = 5;                         // 120 BPM
        gS.brightness = DEFAULT_BRIGHTNESS_LEVEL;
        gS.cvOutsCalibrated = CVOutsCalibrated();
        gS.inputsCalibrated = InputsCalibrated();
        SyncClockSettings();
    }

protected:
    void ProcessSample() override
    {
        for (int i = 0; i < 4 && gEvents.tail != gEvents.head; i++) {
            uint32_t tail = gEvents.tail;
            uint32_t ev = gEvents.buf[tail];
            __dmb();
            gEvents.tail = (tail + 1) & (EVENT_QUEUE_SIZE - 1);
            HandleEvent(ev);
        }

        // Switch: Up = Thru (Record mode from milestone 3), Middle = Play,
        // Down (held) = USB power test (Save from milestone 4).
        Switch sw = SwitchVal();
        gS.thru = (sw == Switch::Up);
        gS.powerTest = (sw == Switch::Down);

        clock.Process(PulseIn2RisingEdge(), Connected(Input::Pulse2));

        if (!gS.thru && PulseIn1RisingEdge()) Pulse1Action();
        if (tapTimer < 0x7FFFFFFF) tapTimer++;

        CheckLaunch();
        if (++controlCount >= CONTROL_DIV) {
            controlCount = 0;
            ReadKnobs();
            AdvanceScene();
            EvaluateLanes();
        }
        WriteOutputs();

        gS.beatTick = (uint8_t)(clock.Ticks() % TICKS_PER_BEAT);
        gS.clockState = clock.external ? (clock.frozen ? CLK_FROZEN : CLK_EXTERNAL) : CLK_INTERNAL;
    }

private:
    Clock clock;
    uint32_t controlCount = 0;

    // Scene playback
    uint64_t launchAt = 0;          // clock position (Q24) of a quantised launch
    bool     launchAtEnd = false;   // queued for the end of the current scene
    uint32_t scenePosQ8 = 0;        // position in the playing scene, ticks x 256
    uint32_t lastClockQ8 = 0;
    uint32_t ratioAcc = 0;

    // Knob macros
    int ratioZone = RATIO_UNITY_ZONE;
    int32_t depthPercent = 100;
    int slewShift = 0;              // 0 = no glide

    // Lane outputs
    int32_t targetMv[NUM_CV_LANES] = {0, 0, 0, 0};
    int32_t slewQ16[NUM_CV_LANES] = {0, 0, 0, 0};
    bool    gate[2] = {false, false};

    // Tap tempo
    uint32_t tapTimer = 0x7FFFFFFF;
    uint32_t tapIntervals[3] = {0, 0, 0};
    uint32_t tapCount = 0;

    uint32_t randState = 12345;

    // ── Events from the Launchpad ────────────────────────────────────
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
                if (gS.view == VIEW_SETTINGS) SettingsPad(x, y);
                else Queue(SceneFromPad(x, y));
            } else {
                gS.heldPads = gS.heldPads & ~bit;
            }
        } else if (type == EV_BUTTON) {
            int b = ButtonBit(d1);
            if (b < 0) return;
            if (d2) {
                gS.heldButtons = gS.heldButtons | (1u << b);
                Button(d1);
            } else {
                gS.heldButtons = gS.heldButtons & ~(1u << b);
            }
            gS.shift = (gS.heldButtons >> (CC_CAPTURE - 91)) & 1u;
        } else if (type == EV_DISCONNECT) {
            gS.heldPads = 0;
            gS.heldButtons = 0;
            gS.shift = 0;
        }
    }

    void Button(int cc)
    {
        bool shift = (gS.heldButtons >> (CC_CAPTURE - 91)) & 1u;
        switch (cc) {
        case CC_UP:
            if (shift) NudgeTempo(+10); else Tap();
            break;
        case CC_DOWN:
            if (shift) NudgeTempo(-10); else Restart();
            break;
        case CC_LEFT:  Step(-1); break;
        case CC_RIGHT: Step(+1); break;
        case CC_SESSION: gS.view = VIEW_SCENES; break;
        case CC_CUSTOM:  gS.view = VIEW_SETTINGS; break;
        default: {
            int b = ButtonBit(cc);
            if (b < 8) break;
            int side = b - 8;
            if (side < NUM_LANES) gS.mutes = gS.mutes ^ (uint8_t)(1u << side);
            else if (side == SIDE_STOP) Stop();
            break;
        }
        }
    }

    void SettingsPad(int x, int y)
    {
        switch (y) {
        case 7: if (x <= 2) { gS.clockSource = (uint8_t)x; } break;
        case 6: if (x < (int)sizeof(kPpqnOptions)) { gS.ppqnIdx = (uint8_t)x; } break;
        case 5: if (x < Q_COUNT) { gS.quantise = (uint8_t)x; } break;
        case 4:
            if (x <= 1) gS.tracking = (uint8_t)x;
            else if (x == 4 || x == 5) gS.stopMode = (uint8_t)(x - 4);
            break;
        case 3: if (x <= 2) { gS.pulse1Role = (uint8_t)x; } break;
        case 2:
            gS.tempoPreset = (int8_t)x;
            clock.SetBpm10(kTempoPresets[x] * 10u);
            break;
        case 0: gS.brightness = (uint8_t)x; break;
        default: break;
        }
        SyncClockSettings();
    }

    void SyncClockSettings()
    {
        if (clock.sourceSetting != gS.clockSource) clock.SetSource(gS.clockSource);
        if (clock.ppqnIdx != gS.ppqnIdx) clock.SetPpqnIdx(gS.ppqnIdx);
        clock.tracking = gS.tracking;
        clock.stopMode = gS.stopMode;
    }

    // ── Tempo ────────────────────────────────────────────────────────
    void Tap()
    {
        uint32_t t = tapTimer;
        tapTimer = 0;
        if (t < SAMPLE_RATE / 5 || t > 2 * SAMPLE_RATE) { tapCount = 0; return; }
        tapIntervals[tapCount % 3] = t;
        tapCount++;
        uint32_t n = tapCount < 3 ? tapCount : 3, sum = 0;
        for (uint32_t i = 0; i < n; i++) sum += tapIntervals[i];
        uint32_t avg = sum / n;
        clock.SetBpm10(600u * SAMPLE_RATE / avg);
        gS.tempoPreset = -1;
    }

    void NudgeTempo(int delta10)
    {
        int32_t bpm = (int32_t)clock.Bpm10() + delta10;
        clock.SetBpm10((uint32_t)(bpm < 0 ? 0 : bpm));
        gS.tempoPreset = -1;
    }

    // ── Launching ────────────────────────────────────────────────────
    void Queue(int scene)
    {
        if (scene < 0 || scene >= NUM_SCENES || !gScenes[scene].used) return;
        uint64_t pos = clock.pos;
        uint8_t q = gS.quantise;

        if (q == Q_END_OF_SCENE && gS.playing >= 0) {
            gS.queued = (int8_t)scene;
            launchAtEnd = true;
            return;
        }
        if (q == Q_END_OF_SCENE) q = Q_BAR;   // nothing playing: next bar
        launchAtEnd = false;

        uint32_t qt = kQuantiseTicks[q];
        if (qt == 0) { Launch(scene, 0); return; }

        uint64_t qQ24 = (uint64_t)qt << CLOCK_FRAC_BITS;
        uint64_t prev = (pos / qQ24) * qQ24;
        if (pos - prev <= ((uint64_t)GRACE_TICKS << CLOCK_FRAC_BITS)) {
            // Pressed just after the boundary: play now, already in step.
            Launch(scene, (uint32_t)((pos - prev) >> 16));
            return;
        }
        gS.queued = (int8_t)scene;
        launchAt = prev + qQ24;
    }

    void Launch(int scene, uint32_t startQ8)
    {
        gS.playing = (int8_t)scene;
        gS.queued = -1;
        launchAtEnd = false;
        scenePosQ8 = startQ8;
        ratioAcc = 0;
        lastClockQ8 = (uint32_t)(clock.pos >> 16);
    }

    void CheckLaunch()
    {
        if (gS.queued < 0 || launchAtEnd) return;
        if (clock.pos >= launchAt)
            Launch(gS.queued, (uint32_t)((clock.pos - launchAt) >> 16));
    }

    void Step(int dir)
    {
        int base = gS.queued >= 0 ? gS.queued : gS.playing >= 0 ? gS.playing : (dir > 0 ? -1 : 0);
        Queue((base + dir + NUM_SCENES) % NUM_SCENES);
    }

    void Stop()
    {
        gS.playing = -1;
        gS.queued = -1;
        launchAtEnd = false;
    }

    void Restart()
    {
        scenePosQ8 = 0;
        ratioAcc = 0;
    }

    void Pulse1Action()
    {
        switch (gS.pulse1Role) {
        case P1_RESET:
            clock.Reset();
            Restart();
            lastClockQ8 = 0;
            if (gS.queued >= 0 && !launchAtEnd) Launch(gS.queued, 0);
            break;
        case P1_NEXT:
            Step(+1);
            break;
        default:
            randState = randState * 1664525u + 1013904223u;
            Queue((int)((randState >> 16) % NUM_SCENES));
            break;
        }
    }

    // ── Knobs (DESIGN.md §8.2) ───────────────────────────────────────
    void ReadKnobs()
    {
        // Main: speed ratio, with hysteresis between zones.
        int32_t k = KnobVal(Knob::Main);
        if (k < kRatioEdges[ratioZone] - 40 || k >= kRatioEdges[ratioZone + 1] + 40) {
            for (int z = 0; z < 10; z++)
                if (k >= kRatioEdges[z] && k < kRatioEdges[z + 1]) { ratioZone = z; break; }
        }

        // X: depth 0..200 %, with a wide 100 % detent around noon.
        int32_t x = KnobVal(Knob::X);
        if (x < 1898)      depthPercent = x * 100 / 1898;
        else if (x < 2198) depthPercent = 100;
        else               depthPercent = 100 + (x - 2198) * 100 / (4095 - 2198);

        // Y: glide (slew) for the non-FORM CV lanes.
        int y = KnobVal(Knob::Y) >> 9;            // 0..7
        slewShift = y == 0 ? 0 : 4 + 2 * y;       // ~1 ms .. ~5 s
    }

    // ── Scene playback ───────────────────────────────────────────────
    void AdvanceScene()
    {
        uint32_t nowQ8 = (uint32_t)(clock.pos >> 16);
        uint32_t delta = nowQ8 - lastClockQ8;     // wrap-safe
        lastClockQ8 = nowQ8;
        if (gS.playing < 0) return;

        const Scene& sc = gScenes[gS.playing];
        uint32_t lenQ8 = (uint32_t)sc.lengthTicks << 8;
        const Ratio r = kRatios[ratioZone];
        bool reverse = (ratioZone == 0);

        ratioAcc += delta * r.num;
        uint32_t step = ratioAcc / r.den;
        ratioAcc -= step * r.den;

        bool wrapped = false;
        if (!reverse) {
            scenePosQ8 += step;
            while (scenePosQ8 >= lenQ8) { scenePosQ8 -= lenQ8; wrapped = true; }
        } else {
            while (step > scenePosQ8) { scenePosQ8 += lenQ8; wrapped = true; }
            scenePosQ8 -= step;
        }

        if (wrapped && launchAtEnd && gS.queued >= 0) Launch(gS.queued, 0);
    }

    void EvaluateLanes()
    {
        if (gS.thru) {
            // Outputs follow the inputs (DESIGN.md §7.1).
            // Calibrated readings where the Computer has input calibration
            // in EEPROM; otherwise ComputerCard's nominal +-6 V scale.
            targetMv[0] = AudioInMillivolts(0);
            targetMv[1] = AudioInMillivolts(1);
            targetMv[2] = CVInMillivolts(0);
            targetMv[3] = CVInMillivolts(1);
            targetMv[0] = QuantiseForm(ClampMv(targetMv[0]));
            for (int i = 1; i < NUM_CV_LANES; i++) targetMv[i] = ClampMv(targetMv[i]);
            gate[0] = PulseIn1();
            gate[1] = false;
            return;
        }

        if (gS.playing < 0) {
            for (int i = 0; i < NUM_CV_LANES; i++) targetMv[i] = 0;
            gate[0] = gate[1] = false;
            return;
        }

        const int s = gS.playing;
        const Scene& sc = gScenes[s];
        for (int i = 0; i < NUM_CV_LANES; i++) {
            const Lane& l = sc.lane[i];
            int32_t mv = 0;
            if (!((gS.mutes >> i) & 1u)) {
                mv = ClampMv(EvalCvLane(l, s, i, scenePosQ8, depthPercent));
                if (l.outType == OT_FORM) mv = QuantiseForm(mv);
            }
            targetMv[i] = mv;
        }
        for (int g = 0; g < 2; g++) {
            int i = NUM_CV_LANES + g;
            gate[g] = !((gS.mutes >> i) & 1u) && EvalGateLane(sc.lane[i], scenePosQ8);
        }
    }

    // ── Output stage ─────────────────────────────────────────────────
    static int16_t MvToAudio(int32_t mv)
    {
        int32_t v = mv * 2047 / AUDIO_NOMINAL_FULL_MV;
        return (int16_t)(v > 2047 ? 2047 : v < -2048 ? -2048 : v);
    }

    void WriteOutputs()
    {
        int32_t out[NUM_CV_LANES];
        bool formLane0 = gS.thru || (gS.playing >= 0 && gScenes[gS.playing].lane[0].outType == OT_FORM);
        for (int i = 0; i < NUM_CV_LANES; i++) {
            int32_t t = targetMv[i] << 16;
            bool noSlew = (slewShift == 0) || (i == 0 && formLane0);
            if (noSlew) slewQ16[i] = t;
            else slewQ16[i] += (t - slewQ16[i]) >> slewShift;
            out[i] = slewQ16[i] >> 16;
        }

        CVOutMillivolts(0, out[0]);     // A -> FORM
        CVOutMillivolts(1, out[1]);     // B -> RANDOM
        AudioOut1(MvToAudio(out[2]));   // C -> H-POSITION
        AudioOut2(MvToAudio(out[3]));   // D -> V-POSITION
        PulseOut1(gate[0]);             // G1 -> CLR SC
        PulseOut2(gate[1]);             // G2 -> H-MIRROR
        gS.gates = (uint8_t)((gate[0] ? 1 : 0) | (gate[1] ? 2 : 0));

        // Computer LEDs mirror the six lanes (DESIGN.md §3).
        for (int i = 0; i < NUM_CV_LANES; i++)
            LedBrightness(i, (uint16_t)(out[i] * 4095 / OUT_MAX_MV));
        LedOn(4, gate[0]);
        LedOn(5, gate[1]);
    }
};

static void core1_entry()
{
    LaunchpadCore1Main();
}

int main()
{
    set_sys_clock_khz(144000, true);

    EngineInit();
    BuildTestScenes();

    // static, not a local: core 0's stack is small (see Butter Knife).
    static Inkblot card;
    card.EnableNormalisationProbe();   // unplugging the clock hands back at once

    multicore_launch_core1(core1_entry);
    card.Run();
}
