// Butter Knife — Launchpad sequencer → TRS MIDI for the Workshop Computer
//
// A Novation Launchpad (X or Mini MK3) plugged into the Computer's USB-C
// port becomes a melodic + drum sequencer and a live keyboard. The
// result is sent as serial MIDI from Pulse Out 1, wired with CV Out 1
// to a TRS (Type A) plug, for synths such as the Sebsongs Bread & Butter.
//
//   Pulse Out 1  MIDI data   → TRS tip  (current sink)
//   CV Out 1     +5 V        → TRS ring (current source)
//
// Core 0: ProcessSample at 48 kHz — clock, sequencer, UI logic, MIDI out.
// Core 1: USB host + Launchpad LEDs (launchpad.cpp).

#include "ComputerCard.h"
#include "shared.h"
#include "launchpad.h"

#include "pico/multicore.h"
#include "hardware/uart.h"
#include "hardware/gpio.h"

#include <string.h>

volatile SharedState gS;
EventQueue gEvents;

// ── MIDI wiring ──────────────────────────────────────────────────────
#define MIDI_UART        uart1
#define MIDI_TX_PIN      8      // = Pulse Out 1 (via inverting transistor)
#define MIDI_SOURCE_MV   5000   // CV Out 1 level feeding the TRS ring

#define SAMPLE_RATE      48000
#define BOOT_INIT_DELAY  (SAMPLE_RATE * 3 / 2)   // let the synth boot first
#define EXT_CLOCK_TIMEOUT (SAMPLE_RATE * 2)
#define TRIG_SAMPLES     240                     // 5 ms

// What a held pad is doing, so its release does the right thing even if
// the mode or octave has changed since it was pressed.
enum PadSource : uint8_t {
    SRC_NONE = 0, SRC_LIVE, SRC_LIVEQ, SRC_DRUM, SRC_AUDITION,
};

class ButterKnife : public ComputerCard
{
public:
    ButterKnife()
    {
        memset((void*)&gS, 0, sizeof(gS));
        gS.length       = 16;
        gS.mode         = MODE_SEQ;
        gS.page         = PAGE_NONE;
        gS.scale        = 1;                     // natural minor
        gS.root         = 0;                     // C
        gS.seqRowOffset = 3 * kScales[1].n;      // bottom row = C2
        gS.liveBase     = 48;                    // C3
        for (int s = 0; s < MAX_STEPS; s++) gS.seqVel[s] = 100;

        // A basic beat so there's something to hear straight away.
        gS.drumSteps[0] = 0x11111111;            // kick on every beat
        gS.drumSteps[1] = 0x10101010;            // snare on 2 and 4
        gS.drumSteps[2] = 0x55555555;            // closed hat on 8ths
        gS.drumAccent[2] = 0x11111111;

        memset(padSrc, 0, sizeof(padSrc));
        memset(padNote, 0, sizeof(padNote));
        memset(padCh, 0, sizeof(padCh));
        memset(qVel, 0, sizeof(qVel));
        ClearMask(seqMel); ClearMask(liveMel);
        ClearMask(qPendingOn); ClearMask(qPendingOff); ClearMask(qSounding);
        ClearMask(melSuppress);
    }

protected:
    void ProcessSample() override
    {
        if (!started) Start();

        PollControls();
        for (int i = 0; i < 4 && gEvents.tail != gEvents.head; i++) {
            uint32_t tail = gEvents.tail;
            uint32_t ev = gEvents.buf[tail];
            __dmb();
            gEvents.tail = (tail + 1) & (EVENT_QUEUE_SIZE - 1);
            HandleEvent(ev);
        }
        RunClock();
        RunGates();
        UpdateOutputs();
        PumpUart();

        if (bootTimer < BOOT_INIT_DELAY && ++bootTimer == BOOT_INIT_DELAY)
            SendSynthInit();
    }

private:
    // ── Startup ──────────────────────────────────────────────────────
    bool started = false;
    uint32_t bootTimer = 0;

    void Start()
    {
        started = true;
        CVOut1Millivolts(MIDI_SOURCE_MV);
        lastSwitch = SwitchVal();
        if (lastSwitch == Up) StartPlaying();
    }

    // ── Serial MIDI out with running status ──────────────────────────
    uint8_t  txBuf[512];
    uint16_t txHead = 0, txTail = 0;
    uint8_t  runningStatus = 0;
    uint32_t txIdle = 0;
    uint32_t txActivity = 0;

    void TxByte(uint8_t b)
    {
        uint16_t next = (uint16_t)((txHead + 1) & (sizeof(txBuf) - 1));
        if (next == txTail) return;   // full: drop rather than stall
        txBuf[txHead] = b;
        txHead = next;
    }

    void Msg(uint8_t status, uint8_t d1)
    {
        if (status != runningStatus) { TxByte(status); runningStatus = status; }
        TxByte(d1 & 0x7F);
    }

    void Msg(uint8_t status, uint8_t d1, uint8_t d2)
    {
        if (status != runningStatus) { TxByte(status); runningStatus = status; }
        TxByte(d1 & 0x7F);
        TxByte(d2 & 0x7F);
    }

    void NoteOn(uint8_t ch, uint8_t note, uint8_t vel)
    {
        Msg((uint8_t)(0x90 | ch), note, vel ? vel : 1);
    }

    // Note-on with velocity 0 keeps running status going between ons and offs.
    void NoteOff(uint8_t ch, uint8_t note) { Msg((uint8_t)(0x90 | ch), note, 0); }

    void CC(uint8_t ch, uint8_t cc, uint8_t val) { Msg((uint8_t)(0xB0 | ch), cc, val); }

    void Program(uint8_t ch, uint8_t prog) { Msg((uint8_t)(0xC0 | ch), prog); }

    void PumpUart()
    {
        if (txHead == txTail) {
            // After a quiet second, resend the status byte next time in
            // case the receiver was plugged in or reset mid-stream.
            if (++txIdle > SAMPLE_RATE) runningStatus = 0;
        } else {
            txIdle = 0;
            txActivity = 2400;
            while (txHead != txTail && uart_is_writable(MIDI_UART)) {
                uart_putc_raw(MIDI_UART, (char)txBuf[txTail]);
                txTail = (uint16_t)((txTail + 1) & (sizeof(txBuf) - 1));
            }
        }
        if (txActivity) txActivity--;
    }

    void SendSynthInit()
    {
        CC(MEL_CHANNEL, 0x00, 0x00);         // bank: default (melodic)
        Program(MEL_CHANNEL, gS.melProgram);
        CC(DRUM_CHANNEL, 0x00, 0x78);        // bank: drums
        Program(DRUM_CHANNEL, gS.drumProgram);
    }

    // ── 128-bit note masks ───────────────────────────────────────────
    uint32_t seqMel[4];       // notes the sequencer is holding
    uint32_t liveMel[4];      // notes held from LIVE mode pads
    uint32_t qPendingOn[4], qPendingOff[4], qSounding[4];
    uint32_t melSuppress[4];  // skip these on the next step (just recorded)
    uint8_t  qVel[128];

    static void ClearMask(uint32_t* m) { m[0] = m[1] = m[2] = m[3] = 0; }
    static bool Test(const uint32_t* m, int n) { return (m[n >> 5] >> (n & 31)) & 1u; }
    static void Set(uint32_t* m, int n)   { m[n >> 5] |= 1u << (n & 31); }
    static void Clr(uint32_t* m, int n)   { m[n >> 5] &= ~(1u << (n & 31)); }

    void UpdateSounding()
    {
        for (int w = 0; w < 4; w++)
            gS.melSounding[w] = seqMel[w] | liveMel[w] | qSounding[w];
    }

    // ── Clock and transport ──────────────────────────────────────────
    int32_t  period = 6000;           // samples per 16th note
    int32_t  intCounter = 0;
    int32_t  sinceTick = 0;
    int32_t  sinceExtEdge = EXT_CLOCK_TIMEOUT;
    bool     pendingReset = true;
    int32_t  melGateLeft = 0, drumGateLeft = 0;
    uint16_t drumSeqSounding = 0;     // lanes the sequencer is holding
    uint16_t drumPadHeld = 0;         // lanes held from drum pads
    uint16_t drumSuppress = 0;
    int32_t  clockPulseLeft = 0, kickTrigLeft = 0;
    int32_t  gateNum = 2048;          // gate length, /4096 of a step
    uint8_t  drumVel = 100;
    int      lastMelNote = -1;
    bool     cvDirty = false;
    Switch   lastSwitch = Middle;

    void PollControls()
    {
        // Main: tempo 40-200 BPM. X: melodic gate 5-95%. Y: drum velocity.
        int32_t bpm = 40 + ((KnobVal(Main) * 160) >> 12);
        intPeriodSamples = (SAMPLE_RATE * 60 / 4) / bpm;
        gateNum = 205 + ((KnobVal(X) * 3686) >> 12);
        drumVel = (uint8_t)(30 + ((KnobVal(Y) * 97) >> 12));

        Switch sw = SwitchVal();
        if (sw != lastSwitch) {
            if (sw == Up) StartPlaying();
            else if (sw == Middle && lastSwitch == Up) StopPlaying();
            else if (sw == Down) pendingReset = true;   // momentary: back to step 1
            lastSwitch = sw;
        }

        if (PulseIn2RisingEdge()) pendingReset = true;
    }

    int32_t intPeriodSamples = 6000;

    void RunClock()
    {
        sinceTick++;
        if (PulseIn1RisingEdge()) {
            if (sinceExtEdge < EXT_CLOCK_TIMEOUT) {
                period = sinceExtEdge < 480 ? 480 : sinceExtEdge;
            }
            sinceExtEdge = 0;
            bool justSwitched = !gS.extClock;
            gS.extClock = 1;
            // First pulse straight after an internal tick (e.g. Play was
            // pressed just before the clock arrived): treat it as the same
            // step rather than skipping one.
            if (justSwitched && sinceTick < 2400) return;
            Tick();
            return;
        }
        if (sinceExtEdge < EXT_CLOCK_TIMEOUT) {
            sinceExtEdge++;
            return;
        }
        gS.extClock = 0;
        period = intPeriodSamples;
        if (++intCounter >= intPeriodSamples) {
            intCounter = 0;
            Tick();
        }
    }

    void StartPlaying()
    {
        if (gS.playing) return;
        gS.playing = 1;
        pendingReset = true;
        if (!gS.extClock) {       // internal clock: start right now
            intCounter = 0;
            Tick();
        }
    }

    void StopPlaying()
    {
        if (!gS.playing) return;
        gS.playing = 0;
        SeqMelOff();
        SeqDrumOff();
    }

    int NextStep() const
    {
        if (pendingReset) return 0;
        int s = gS.step + 1;
        return s >= gS.length ? 0 : s;
    }

    void SeqMelOff()
    {
        for (int w = 0; w < 4; w++) {
            uint32_t m = seqMel[w];
            while (m) {
                int b = __builtin_ctz(m);
                m &= m - 1;
                int note = w * 32 + b;
                // Don't cut a note the player is still holding.
                if (!Test(liveMel, note) && !Test(qSounding, note))
                    NoteOff(MEL_CHANNEL, (uint8_t)note);
            }
            seqMel[w] = 0;
        }
        melGateLeft = 0;
        UpdateSounding();
    }

    void SeqDrumOff()
    {
        uint16_t m = drumSeqSounding;
        while (m) {
            int l = __builtin_ctz(m);
            m &= (uint16_t)(m - 1);
            if (!((drumPadHeld >> l) & 1u))
                NoteOff(DRUM_CHANNEL, kDrumNotes[l]);
        }
        drumSeqSounding = 0;
        gS.drumFlash = drumPadHeld;
        drumGateLeft = 0;
    }

    void Tick()
    {
        sinceTick = 0;

        if (gS.playing) {
            gS.step = (uint8_t)NextStep();
            pendingReset = false;
            const int s = gS.step;

            // Melodic step.
            SeqMelOff();
            uint8_t vel = gS.seqVel[s];
            for (int w = 0; w < 4; w++) {
                uint32_t m = gS.seqNotes[s][w] & ~melSuppress[w];
                melSuppress[w] = 0;
                seqMel[w] = m;
                while (m) {
                    int b = __builtin_ctz(m);
                    m &= m - 1;
                    NoteOn(MEL_CHANNEL, (uint8_t)(w * 32 + b), vel);
                    SetPitchCV(w * 32 + b);
                }
            }
            melGateLeft = (period * gateNum) >> 12;
            if (melGateLeft < 1) melGateLeft = 1;

            // Drum step.
            SeqDrumOff();
            uint16_t hits = 0;
            for (int l = 0; l < NUM_LANES; l++) {
                if (!((gS.drumSteps[l] >> s) & 1u)) continue;
                if ((gS.drumMute >> l) & 1u) continue;
                if ((drumSuppress >> l) & 1u) continue;
                bool acc = (gS.drumAccent[l] >> s) & 1u;
                NoteOn(DRUM_CHANNEL, kDrumNotes[l], acc ? 127 : drumVel);
                hits |= (uint16_t)(1u << l);
            }
            drumSuppress = 0;
            drumSeqSounding = hits;
            gS.drumFlash = (uint16_t)(hits | drumPadHeld);
            drumGateLeft = period / 2 < 2400 ? period / 2 : 2400;
            if (hits & 1u) kickTrigLeft = TRIG_SAMPLES;

            clockPulseLeft = TRIG_SAMPLES;
        }

        // Quantised live notes: releases first, then new notes.
        for (int w = 0; w < 4; w++) {
            uint32_t offs = qPendingOff[w] & qSounding[w];
            qPendingOff[w] &= ~offs;
            qSounding[w] &= ~offs;
            while (offs) {
                int b = __builtin_ctz(offs);
                offs &= offs - 1;
                int note = w * 32 + b;
                if (!Test(seqMel, note) && !Test(liveMel, note))
                    NoteOff(MEL_CHANNEL, (uint8_t)note);
            }
            uint32_t ons = qPendingOn[w];
            qPendingOn[w] = 0;
            qSounding[w] |= ons;
            while (ons) {
                int b = __builtin_ctz(ons);
                ons &= ons - 1;
                int note = w * 32 + b;
                NoteOn(MEL_CHANNEL, (uint8_t)note, qVel[note]);
                SetPitchCV(note);
                if (gS.rec && gS.playing) {
                    // This step has already played, so no double trigger.
                    gS.seqNotes[gS.step][note >> 5] |= 1u << (note & 31);
                    gS.seqVel[gS.step] = qVel[note];
                }
            }
        }
        UpdateSounding();
    }

    void RunGates()
    {
        if (melGateLeft > 0 && --melGateLeft == 0) SeqMelOff();
        if (drumGateLeft > 0 && --drumGateLeft == 0) SeqDrumOff();
    }

    void SetPitchCV(int note)
    {
        lastMelNote = note;
        cvDirty = true;
    }

    void UpdateOutputs()
    {
        if (cvDirty) {
            cvDirty = false;
            CVOut2MIDINote((uint8_t)lastMelNote);
        }

        bool gate = false;
        for (int w = 0; w < 4; w++) if (gS.melSounding[w]) gate = true;
        AudioOut1(gate ? 1700 : 0);                 // ~+5 V melodic gate
        AudioOut2(kickTrigLeft > 0 ? 1700 : 0);     // kick trigger
        if (kickTrigLeft > 0) kickTrigLeft--;

        PulseOut2(clockPulseLeft > 0);              // 16th-note clock out
        if (clockPulseLeft > 0) clockPulseLeft--;

        LedOn(0, gS.playing && sinceTick < 2400);
        LedOn(1, gS.playing);
        LedOn(2, gS.rec);
        LedOn(3, gS.lpConnected);
        LedOn(4, gS.extClock);
        LedOn(5, txActivity > 0);
    }

    // ── Recording ────────────────────────────────────────────────────
    // Pick the step nearest to "now". If that's the coming step, mark the
    // note so the sequencer doesn't play it again a moment later.
    void RecordMel(int note, uint8_t vel)
    {
        if (!(gS.rec && gS.playing)) return;
        int s = gS.step;
        if (sinceTick > period / 2) {
            s = NextStep();
            Set(melSuppress, note);
        }
        if (s >= MAX_STEPS) return;
        gS.seqNotes[s][note >> 5] |= 1u << (note & 31);
        gS.seqVel[s] = vel;
    }

    void RecordDrum(int lane, uint8_t vel)
    {
        if (!(gS.rec && gS.playing)) return;
        int s = gS.step;
        if (sinceTick > period / 2) {
            s = NextStep();
            drumSuppress |= (uint16_t)(1u << lane);
        }
        gS.drumSteps[lane] |= 1u << s;
        if (vel >= 110) gS.drumAccent[lane] |= 1u << s;
        else            gS.drumAccent[lane] &= ~(1u << s);
    }

    // ── Pads ─────────────────────────────────────────────────────────
    uint8_t padSrc[100];
    uint8_t padNote[100];
    uint8_t padCh[100];
    bool    clearUsed = false;

    void HandleEvent(uint32_t ev)
    {
        uint8_t type = (uint8_t)(ev & 0xFF);
        uint8_t d1   = (uint8_t)((ev >> 8) & 0xFF);
        uint8_t d2   = (uint8_t)((ev >> 16) & 0xFF);
        if (type == EV_PAD) {
            if (d2) PadPress(d1, d2); else PadRelease(d1);
        } else if (type == EV_BUTTON) {
            Button(d1, d2 > 0);
        } else if (type == EV_DISCONNECT) {
            for (int i = 0; i < 100; i++) if (padSrc[i]) PadRelease((uint8_t)i);
            gS.clearHeld = 0;
        }
    }

    void PadRelease(uint8_t pad)
    {
        uint8_t note = padNote[pad];
        switch (padSrc[pad]) {
            case SRC_LIVE:
                if (Test(liveMel, note)) {
                    Clr(liveMel, note);
                    if (!Test(seqMel, note) && !Test(qSounding, note))
                        NoteOff(MEL_CHANNEL, note);
                }
                break;
            case SRC_LIVEQ:
                if (Test(qPendingOn, note) || Test(qSounding, note))
                    Set(qPendingOff, note);
                break;
            case SRC_DRUM:
                drumPadHeld &= (uint16_t)~(1u << note);
                if (!((drumSeqSounding >> note) & 1u)) {
                    NoteOff(DRUM_CHANNEL, kDrumNotes[note]);
                    gS.drumFlash &= (uint16_t)~(1u << note);
                }
                break;
            case SRC_AUDITION:
                NoteOff(padCh[pad], note);
                break;
            default:
                break;
        }
        padSrc[pad] = SRC_NONE;
        UpdateSounding();
    }

    void PadPress(uint8_t pad, uint8_t vel)
    {
        if (padSrc[pad]) PadRelease(pad);   // lost a release somewhere
        int r = pad / 10 - 1, c = pad % 10 - 1;
        if (gS.clearHeld) clearUsed = true;

        switch (gS.page) {
            case PAGE_SOUND:  SoundPad(pad, r, c);  return;
            case PAGE_LENGTH: LengthPad(r, c);      return;
            case PAGE_SCALE:  ScalePad(r, c);       return;
            default: break;
        }

        switch (gS.mode) {
            case MODE_SEQ:   SeqPad(pad, r, c);           break;
            case MODE_LIVE:  LivePad(pad, r, c, vel);     break;
            case MODE_LIVEQ: LiveQPad(pad, r, c, vel);    break;
            default:         DrumPad(pad, r, c, vel);     break;
        }
        UpdateSounding();
    }

    void Audition(uint8_t pad, uint8_t ch, uint8_t note)
    {
        NoteOn(ch, note, 100);
        padSrc[pad]  = SRC_AUDITION;
        padNote[pad] = note;
        padCh[pad]   = ch;
    }

    void SeqPad(uint8_t pad, int r, int c)
    {
        int s = gS.seqPage * 8 + c;
        if (gS.clearHeld) {           // Clear + pad: empty that step
            for (int w = 0; w < 4; w++) gS.seqNotes[s][w] = 0;
            return;
        }
        int note = DegreeToNote(gS.seqRowOffset + r, gS.scale, gS.root);
        if (note < 0 || note > 127) return;
        bool wasEmpty = !(gS.seqNotes[s][0] | gS.seqNotes[s][1] | gS.seqNotes[s][2] | gS.seqNotes[s][3]);
        uint32_t bit = 1u << (note & 31);
        if (gS.seqNotes[s][note >> 5] & bit) {
            gS.seqNotes[s][note >> 5] &= ~bit;
        } else {
            gS.seqNotes[s][note >> 5] |= bit;
            if (wasEmpty) gS.seqVel[s] = 100;
            if (!gS.playing) Audition(pad, MEL_CHANNEL, (uint8_t)note);
        }
    }

    int LiveNote(int r, int c) const { return gS.liveBase + c + 5 * r; }

    void LivePad(uint8_t pad, int r, int c, uint8_t vel)
    {
        int note = LiveNote(r, c);
        if (note < 0 || note > 127) return;
        NoteOn(MEL_CHANNEL, (uint8_t)note, vel);
        Set(liveMel, note);
        SetPitchCV(note);
        padSrc[pad]  = SRC_LIVE;
        padNote[pad] = (uint8_t)note;
        RecordMel(note, vel);
    }

    void LiveQPad(uint8_t pad, int r, int c, uint8_t vel)
    {
        int note = LiveNote(r, c);
        if (note < 0 || note > 127) return;
        if (Test(qSounding, note) && Test(qPendingOff, note)) {
            Clr(qPendingOff, note);       // re-pressed before release fired
        } else if (!Test(qSounding, note)) {
            Set(qPendingOn, note);
            Clr(qPendingOff, note);
            qVel[note] = vel;
        }
        padSrc[pad]  = SRC_LIVEQ;
        padNote[pad] = (uint8_t)note;
    }

    void DrumPad(uint8_t pad, int r, int c, uint8_t vel)
    {
        const int lane = gS.drumLane;
        if (r >= 4) {
            // Rows 8-7: steps. Rows 6-5: accents.
            int i = ((r == 7 || r == 5) ? 0 : 8) + c;
            int s = gS.drumPage * 16 + i;
            uint32_t bit = 1u << s;
            if (r >= 6) {
                if (gS.drumSteps[lane] & bit) {
                    gS.drumSteps[lane]  &= ~bit;
                    gS.drumAccent[lane] &= ~bit;
                } else {
                    gS.drumSteps[lane] |= bit;
                }
            } else {
                gS.drumAccent[lane] ^= bit;
                if (gS.drumAccent[lane] & bit) gS.drumSteps[lane] |= bit;
            }
            return;
        }
        if (c < 4) {
            int l = r * 4 + c;
            gS.drumLane = (uint8_t)l;
            if (gS.clearHeld) {          // Clear + pad: empty that lane
                gS.drumSteps[l] = 0;
                gS.drumAccent[l] = 0;
                return;
            }
            NoteOn(DRUM_CHANNEL, kDrumNotes[l], vel);
            drumPadHeld |= (uint16_t)(1u << l);
            gS.drumFlash |= (uint16_t)(1u << l);
            if (l == 0) kickTrigLeft = TRIG_SAMPLES;
            padSrc[pad]  = SRC_DRUM;
            padNote[pad] = (uint8_t)l;
            RecordDrum(l, vel);
        } else {
            gS.drumMute ^= (uint16_t)(1u << (r * 4 + (c - 4)));
        }
    }

    void SoundPad(uint8_t pad, int r, int c)
    {
        uint8_t prog = (uint8_t)(gS.soundBank * 64 + (7 - r) * 8 + c);
        if (gS.mode == MODE_DRUM) {
            gS.drumProgram = prog;
            Program(DRUM_CHANNEL, prog);
            Audition(pad, DRUM_CHANNEL, 36);
        } else {
            gS.melProgram = prog;
            Program(MEL_CHANNEL, prog);
            Audition(pad, MEL_CHANNEL, (uint8_t)(48 + gS.root));
        }
    }

    void LengthPad(int r, int c)
    {
        if (r < 4) return;
        gS.length = (uint8_t)((7 - r) * 8 + c + 1);
        // Keep the step pages inside the new length.
        int maxSeqPage = (gS.length - 1) / 8;
        if (gS.seqPage > maxSeqPage) gS.seqPage = (uint8_t)maxSeqPage;
        int maxDrumPage = (gS.length - 1) / 16;
        if (gS.drumPage > maxDrumPage) gS.drumPage = (uint8_t)maxDrumPage;
    }

    void ScalePad(int r, int c)
    {
        static const int8_t white[7] = {0, 2, 4, 5, 7, 9, 11};
        static const int8_t black[8] = {-1, 1, 3, -1, 6, 8, 10, -1};
        if (r == 7) {
            // Keep roughly the same octave on screen when the scale changes.
            int bottom = DegreeToNote(gS.seqRowOffset, gS.scale, gS.root);
            gS.scale = (uint8_t)c;
            int oct = bottom / 12;
            if (oct < 0) oct = 0;
            gS.seqRowOffset = (int16_t)(oct * kScales[c].n);
        } else if (r == 0 && c < 7) {
            gS.root = (uint8_t)white[c];
        } else if (r == 1 && black[c] >= 0) {
            gS.root = (uint8_t)black[c];
        }
    }

    // ── Buttons ──────────────────────────────────────────────────────
    void Panic()
    {
        for (int n = 0; n < 128; n++) {
            if (Test(seqMel, n) || Test(liveMel, n) || Test(qSounding, n))
                NoteOff(MEL_CHANNEL, (uint8_t)n);
        }
        for (int l = 0; l < NUM_LANES; l++) {
            if (((drumSeqSounding | drumPadHeld) >> l) & 1u)
                NoteOff(DRUM_CHANNEL, kDrumNotes[l]);
        }
        CC(MEL_CHANNEL, 123, 0);     // all notes off
        CC(DRUM_CHANNEL, 123, 0);
        ClearMask(seqMel); ClearMask(liveMel);
        ClearMask(qPendingOn); ClearMask(qPendingOff); ClearMask(qSounding);
        drumSeqSounding = drumPadHeld = 0;
        gS.drumFlash = 0;
        melGateLeft = drumGateLeft = 0;
        memset(padSrc, 0, sizeof(padSrc));
        UpdateSounding();
        SendSynthInit();
    }

    void TogglePage(uint8_t p)
    {
        gS.page = (gS.page == p) ? (uint8_t)PAGE_NONE : p;
    }

    void Button(uint8_t cc, bool press)
    {
        if (cc == 69) {                       // Clear (acts on release)
            if (press) {
                gS.clearHeld = 1;
                clearUsed = false;
            } else if (gS.clearHeld) {
                gS.clearHeld = 0;
                if (!clearUsed) ClearCurrent();
            }
            return;
        }
        if (!press) return;

        const bool grid = gS.page == PAGE_NONE;
        switch (cc) {
            case 91: Scroll(+1); break;                  // Up
            case 92: Scroll(-1); break;                  // Down
            case 93:                                     // Left
                if (gS.page == PAGE_SOUND) gS.soundBank = 0;
                else if (grid && gS.mode == MODE_SEQ && gS.seqPage > 0) gS.seqPage--;
                else if (grid && gS.mode == MODE_DRUM) gS.drumPage = 0;
                break;
            case 94:                                     // Right
                if (gS.page == PAGE_SOUND) gS.soundBank = 1;
                else if (grid && gS.mode == MODE_SEQ && gS.seqPage < (gS.length - 1) / 8) gS.seqPage++;
                else if (grid && gS.mode == MODE_DRUM && gS.length > 16) gS.drumPage = 1;
                break;
            case 95: case 96: case 97: case 98:          // Mode buttons
                gS.mode = (uint8_t)(cc - 95);
                gS.page = PAGE_NONE;
                break;
            case 89:                                     // Play / stop
                if (gS.playing) StopPlaying(); else StartPlaying();
                break;
            case 79: gS.rec ^= 1; break;                 // Record
            case 59: TogglePage(PAGE_SOUND);  break;
            case 49: TogglePage(PAGE_LENGTH); break;
            case 39: TogglePage(PAGE_SCALE);  break;
            case 19: Panic(); break;
            default: break;
        }
    }

    void Scroll(int dir)
    {
        if (gS.page != PAGE_NONE) return;
        if (gS.mode == MODE_SEQ) {
            int n = kScales[gS.scale].n;
            int stepRows = n <= 8 ? n : 6;          // an octave, or half of chromatic
            int off = gS.seqRowOffset + dir * stepRows;
            if (off < 0) off = 0;
            if (DegreeToNote(off, gS.scale, gS.root) > 120) return;
            gS.seqRowOffset = (int16_t)off;
        } else if (gS.mode == MODE_LIVE || gS.mode == MODE_LIVEQ) {
            int base = gS.liveBase + dir * 12;
            if (base < 0 || base + 7 + 35 > 127) return;
            gS.liveBase = (int16_t)base;
        }
    }

    void ClearCurrent()
    {
        if (gS.mode == MODE_DRUM) {
            gS.drumSteps[gS.drumLane] = 0;
            gS.drumAccent[gS.drumLane] = 0;
        } else {
            for (int s = 0; s < MAX_STEPS; s++)
                for (int w = 0; w < 4; w++) gS.seqNotes[s][w] = 0;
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

    ButterKnife card;

    // ComputerCard set GPIO 8 up as a plain output for Pulse Out 1.
    // Hand it to UART1 TX instead. The pulse output stage inverts, so
    // invert the pin too: UART idle (high) → jack high → no current.
    uart_init(MIDI_UART, 31250);
    uart_set_format(MIDI_UART, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(MIDI_UART, true);
    gpio_set_function(MIDI_TX_PIN, GPIO_FUNC_UART);
    gpio_set_outover(MIDI_TX_PIN, GPIO_OVERRIDE_INVERT);

    multicore_launch_core1(core1_entry);
    card.Run();
}
