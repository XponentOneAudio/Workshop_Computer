// Inkblot — Launchpad X CV scene player/recorder for the Workshop Computer
// (designed for the Lumatic Visual Devices Rorschach video synth)
//
// MILESTONE 4: save to flash. See README.md.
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
#include "pool.h"
#include "recorder.h"
#include "storage.h"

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
        gS.recLenIdx = 2;                           // 2 bars
        gS.recStartIdx = RST_BAR;
        gS.cvOutsCalibrated = CVOutsCalibrated();
        gS.inputsCalibrated = InputsCalibrated();
        DefaultSettings();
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

        // Switch: Up = Record, Middle = Play, Down (held) + pad = clear
        // that scene (Down alone becomes Save in milestone 4).
        Switch sw = SwitchVal();
        bool rec = (sw == Switch::Up);
        if (gS.recordMode && !rec) LeaveRecord();
        gS.recordMode = rec;
        // Down is momentary: a press on its own saves (on release). A press
        // used for Down + pad (clear) doesn't.
        bool down = (sw == Switch::Down);
        if (down && !gS.downHeld) downUsed = false;
        if (!down && gS.downHeld && !downUsed) savePending = true;
        gS.downHeld = down;
        ServiceSave();

        clock.Process(PulseIn2RisingEdge(), Connected(Input::Pulse2));
        const uint32_t ticks = clock.Ticks();

        bool p1Rise = PulseIn1RisingEdge();
        if (!gS.recordMode && p1Rise) Pulse1Action();
        if (tapTimer < 0x7FFFFFFF) tapTimer++;

        // Inputs, in calibrated mV where the Computer has input calibration
        inMv[0] = AudioInMillivolts(0);
        inMv[1] = AudioInMillivolts(1);
        inMv[2] = CVInMillivolts(0);
        inMv[3] = CVInMillivolts(1);
        inGate[0] = PulseIn1();
        inGate[1] = G2Source();

        RecState before = recorder.state;
        if (recorder.Process(ticks, inMv, inGate, p1Rise)) {
            Launch(recorder.scene, 0);   // the take is tick 0 of the scene
            gS.review = 0;
        }
        if (before == RS_RECORDING && recorder.state == RS_IDLE) TakeDone();
        gS.recState = recorder.state;
        gS.recScene = (int8_t)recorder.scene;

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

    // Recording
    Recorder recorder;
    int32_t  inMv[4] = {0, 0, 0, 0};
    bool     inGate[2] = {false, false};
    uint8_t  overdubAmt = 0;
    int32_t  lastKnob[3] = {-1, -1, -1};
    uint32_t overlayTimer = 0;

    // Saving
    bool     downUsed = false;
    bool     savePending = false;
    uint32_t ledTimer = 0;

    // Playback of recorded lanes
    ChainReader reader[NUM_LANES];
    GateCursor  cursor[2];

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
                int s = SceneFromPad(x, y);
                if (gS.view == VIEW_SETTINGS) SettingsPad(x, y);
                else if (gS.downHeld) ClearPad(s);
                else if (gS.recordMode) RecordPad(s);
                else Queue(s);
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
            if (side < NUM_LANES) {
                if (gS.recordMode) {            // Record mode: arm / disarm
                    if (recorder.state != RS_RECORDING) {
                        gS.armMask = gS.armMask ^ (uint8_t)(1u << side);
                        gS.review = 0;
                    }
                } else {                         // Play mode: mute
                    gS.mutes = gS.mutes ^ (uint8_t)(1u << side);
                }
            } else if (side == SIDE_STOP) {
                Stop();
            } else if (side == SIDE_UNDO && !SaveBusy()) {
                int sc = recorder.Undo();
                if (sc >= 0 && sc == gS.playing && !gScenes[sc].used) Stop();
                gS.canUndo = recorder.CanUndo();
            }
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
        case 1:
            // Shift + pad 1: factory reset (RAM only until you save)
            if (x == 0 && gS.shift) FactoryReset();
            break;
        case 0: gS.brightness = (uint8_t)x; break;
        default: break;
        }
        SyncClockSettings();
    }

    // ── Save to flash (DESIGN.md §9) ─────────────────────────────────
    bool SaveBusy() const
    {
        return gS.saveState == SAVE_REQUESTED || gS.saveState == SAVE_RUNNING;
    }

    void ServiceSave()
    {
        if (!savePending) return;
        if (SaveBusy()) { savePending = false; return; }   // already saving
        // An armed take that hasn't started is cancelled; a take in progress
        // is allowed to finish first, so the save includes it.
        if (recorder.state == RS_ARMED) recorder.Abort();
        if (recorder.state != RS_IDLE) return;
        CollectSettings(gSaveSettings);
        __dmb();
        gS.saveProgress = 0;
        gS.saveState = SAVE_REQUESTED;
        savePending = false;
    }

    void CollectSettings(SavedSettings& g)
    {
        memset(&g, 0, sizeof g);
        g.bpm10 = (uint16_t)clock.Bpm10();
        g.clockSource = gS.clockSource;
        g.ppqnIdx = gS.ppqnIdx;
        g.quantise = gS.quantise;
        g.tracking = gS.tracking;
        g.stopMode = gS.stopMode;
        g.pulse1Role = gS.pulse1Role;
        g.tempoPreset = gS.tempoPreset;
        g.brightness = gS.brightness;
        g.armMask = gS.armMask;
    }

    void DefaultSettings()
    {
        gS.clockSource = CS_AUTO;
        gS.ppqnIdx = 0;
        gS.quantise = Q_BAR;
        gS.tracking = TR_TIGHT;
        gS.stopMode = SM_HANDBACK;
        gS.pulse1Role = 0;
        gS.armMask = 0x1F;                          // A B C D G1 (not G2)
        gS.tempoPreset = 5;                         // 120 BPM
        gS.brightness = DEFAULT_BRIGHTNESS_LEVEL;
        clock.SetBpm10(kTempoPresets[5] * 10u);
        SyncClockSettings();
    }

    void FactoryReset()
    {
        if (SaveBusy() || recorder.state != RS_IDLE) return;
        Stop();
        recorder.Reset();
        PoolInit();
        BuildTestScenes();
        PoolTouch();
        DefaultSettings();
        gS.canUndo = 0;
        gS.review = 0;
    }

public:
    // At power-up, after StorageLoad: use the saved settings, within range.
    void ApplySaved(const SavedSettings& g)
    {
        gS.clockSource = g.clockSource <= CS_EXTERNAL ? g.clockSource : (uint8_t)CS_AUTO;
        gS.ppqnIdx = g.ppqnIdx < sizeof(kPpqnOptions) ? g.ppqnIdx : 0;
        gS.quantise = g.quantise < Q_COUNT ? g.quantise : (uint8_t)Q_BAR;
        gS.tracking = g.tracking ? 1 : 0;
        gS.stopMode = g.stopMode ? 1 : 0;
        gS.pulse1Role = g.pulse1Role <= 2 ? g.pulse1Role : 0;
        gS.tempoPreset = (g.tempoPreset >= 0 && g.tempoPreset < NUM_TEMPO_PRESETS) ? g.tempoPreset : -1;
        gS.brightness = g.brightness & 7;
        gS.armMask = g.armMask & 0x3F;
        if (g.bpm10 >= 200 && g.bpm10 <= 3000) clock.SetBpm10(g.bpm10);
        gS.loadedSave = 1;
        SyncClockSettings();
    }

private:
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
        int s = gS.queued >= 0 ? gS.queued : gS.playing >= 0 ? gS.playing : (dir > 0 ? -1 : 0);
        for (int i = 0; i < NUM_SCENES; i++) {      // skip empty pads
            s = (s + dir + NUM_SCENES) % NUM_SCENES;
            if (gScenes[s].used) { Queue(s); return; }
        }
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

    // ── Recording (DESIGN.md §7) ─────────────────────────────────────
    void RecordPad(int s)
    {
        if (SaveBusy()) return;                       // scenes are frozen while saving
        if (recorder.state == RS_RECORDING) {
            // The recording pad stops the take; other pads write G2 gates.
            if (s == recorder.scene) recorder.RequestStop(clock.Ticks());
            return;
        }
        if (recorder.state == RS_ARMED && s == recorder.scene) {
            recorder.RequestStop(clock.Ticks());      // cancel
            return;
        }
        if (gS.armMask == 0) return;
        recorder.Arm(s, gS.armMask, gS.recStartIdx, kRecLengthBars[gS.recLenIdx],
                     overdubAmt, clock.Ticks());
        gS.review = 0;
        if (gS.queued == s) gS.queued = -1;
    }

    void TakeDone()
    {
        // Play the new take from its start, with every lane playing back.
        // A take aborted for lack of memory leaves an empty scene: stop it.
        if (gS.playing == recorder.scene) {
            if (gScenes[recorder.scene].used) Restart();
            else Stop();
        }
        gS.review = 1;
        gS.canUndo = recorder.CanUndo();
        gS.poolFull = recorder.poolFull;
    }

    void LeaveRecord()
    {
        // Switching back to Play ends a take at the nearest beat, or
        // cancels one that hasn't started.
        if (recorder.state != RS_IDLE) recorder.RequestStop(clock.Ticks());
        gS.review = 0;
    }

    void ClearPad(int s)
    {
        downUsed = true;
        if (SaveBusy()) return;
        recorder.Clear(s);
        if (gS.playing == s) Stop();
        if (gS.queued == s) gS.queued = -1;
        gS.canUndo = recorder.CanUndo();
    }

    // G2 is recorded from the Launchpad: while a take is running, holding
    // any pad other than the recording one writes a gate.
    bool G2Source() const
    {
        uint64_t held = gS.heldPads;
        if (recorder.state == RS_RECORDING && recorder.scene >= 0) {
            int b = ScenePadY(recorder.scene) * 8 + ScenePadX(recorder.scene);
            held &= ~(1ull << b);
        }
        return held != 0;
    }

    // Record-mode knobs (DESIGN.md §7.2), with a short overlay on the
    // Launchpad's top row showing the value being changed.
    void ReadRecordKnobs()
    {
        int32_t k[3] = {KnobVal(Knob::Main), KnobVal(Knob::X), KnobVal(Knob::Y)};
        uint8_t lenIdx = (uint8_t)(k[0] * NUM_REC_LENGTHS / 4096);
        uint8_t startIdx = (uint8_t)(k[1] * RST_COUNT / 4096);
        // Y: overdub. Bottom 10 % = replace; then 10 % .. 90 % feedback.
        uint8_t od = k[2] < 400 ? 0 : (uint8_t)(25 + (k[2] - 400) * 205 / (4095 - 400));

        for (int i = 0; i < 3; i++) {
            if (lastKnob[i] < 0) lastKnob[i] = k[i];
            int32_t d = k[i] - lastKnob[i];
            if (d > 60 || d < -60) {
                lastKnob[i] = k[i];
                gS.overlay = (uint8_t)(i + 1);
                overlayTimer = SAMPLE_RATE * 3 / 2;
            }
        }
        gS.recLenIdx = lenIdx;
        gS.recStartIdx = startIdx;
        overdubAmt = od;
        gS.overdubLevel = (uint8_t)(od == 0 ? 0 : 1 + (od - 25) * 7 / 206);

        // Capacity (DESIGN.md §10.1): how many more takes of this length,
        // on the armed lanes, fit in the free pool. Free length counts as
        // 4 bars.
        uint32_t bars = kRecLengthBars[lenIdx] ? kRecLengthBars[lenIdx] : 4;
        uint32_t need = Recorder::BlocksNeeded(gS.armMask, bars * TICKS_PER_BAR);
        uint32_t fit = need ? PoolFreeBlocks() / need : NUM_SCENES;
        gS.capacity = (uint8_t)(fit > NUM_SCENES ? NUM_SCENES : fit);
    }

    // ── Knobs (DESIGN.md §8.2) ───────────────────────────────────────
    void ReadKnobs()
    {
        gS.poolPercent = (uint8_t)((POOL_BLOCKS - PoolFreeBlocks()) * 100u / POOL_BLOCKS);
        if (overlayTimer > CONTROL_DIV) overlayTimer -= CONTROL_DIV;
        else { overlayTimer = 0; gS.overlay = 0; }

        if (gS.recordMode) {
            // Main/X/Y are record settings; playback runs at x1, full
            // depth, no glide, so takes line up with what you hear.
            ReadRecordKnobs();
            ratioZone = RATIO_UNITY_ZONE;
            depthPercent = 100;
            slewShift = 0;
            return;
        }
        for (int i = 0; i < 3; i++) lastKnob[i] = -1;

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

    bool FormLane0() const
    {
        return gS.playing < 0 || gScenes[gS.playing].lane[0].outType == OT_FORM;
    }

    void EvaluateLanes()
    {
        // In Record mode, armed lanes monitor their inputs (DESIGN.md §7.1),
        // except after a take, when everything plays back for review.
        const bool monitor = gS.recordMode && !gS.review;
        const uint8_t arm = gS.armMask;
        const int s = gS.playing;
        const Scene* sc = s >= 0 ? &gScenes[s] : nullptr;

        for (int i = 0; i < NUM_CV_LANES; i++) {
            int32_t mv = 0;
            if (monitor && ((arm >> i) & 1u)) {
                mv = ClampMv(inMv[i]);
                if (i == 0 && FormLane0()) mv = QuantiseForm(mv);
            } else if (sc && !((gS.mutes >> i) & 1u)) {
                const Lane& l = sc->lane[i];
                mv = (l.mode == LM_REC) ? EvalRecCv(l, reader[i], scenePosQ8, depthPercent)
                                        : EvalCvLane(l, s, i, scenePosQ8, depthPercent);
                mv = ClampMv(mv);
                if (l.outType == OT_FORM) mv = QuantiseForm(mv);
            }
            targetMv[i] = mv;
        }
        for (int g = 0; g < 2; g++) {
            int i = NUM_CV_LANES + g;
            bool on = false;
            if (monitor && ((arm >> i) & 1u)) {
                on = inGate[g];
            } else if (sc && !((gS.mutes >> i) & 1u)) {
                const Lane& l = sc->lane[i];
                on = (l.mode == LM_REC) ? EvalRecGate(l, reader[i], cursor[g], scenePosQ8)
                                        : EvalGateLane(l, scenePosQ8);
            }
            gate[g] = on;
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
        bool formLane0 = FormLane0();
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

        // Computer LEDs mirror the six lanes (DESIGN.md §3), except while
        // saving: a chase, then all on (saved) or all blinking (failed).
        ledTimer++;
        uint8_t ss = gS.saveState;
        if (ss == SAVE_REQUESTED || ss == SAVE_RUNNING) {
            int lit = (int)((ledTimer / (SAMPLE_RATE / 12)) % 6);
            for (int i = 0; i < 6; i++) LedOn(i, i == lit);
        } else if (ss == SAVE_OK) {
            for (int i = 0; i < 6; i++) LedOn(i, true);
        } else if (ss == SAVE_FAILED) {
            bool on = (ledTimer / (SAMPLE_RATE / 8)) & 1;
            for (int i = 0; i < 6; i++) LedOn(i, on);
        } else {
            for (int i = 0; i < NUM_CV_LANES; i++)
                LedBrightness(i, (uint16_t)(out[i] * 4095 / OUT_MAX_MV));
            LedOn(4, gate[0]);
            LedOn(5, gate[1]);
        }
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
    PoolInit();
    BuildTestScenes();

    // static, not a local: core 0's stack is small (see Butter Knife).
    static Inkblot card;
    card.EnableNormalisationProbe();   // unplugging the clock hands back at once

    // Load the last save, if there is one; otherwise the factory scenes stay.
    static SavedSettings saved;
    if (StorageLoad(saved)) card.ApplySaved(saved);

    multicore_launch_core1(core1_entry);
    card.Run();
}
