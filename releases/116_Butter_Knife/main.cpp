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
#include "storage.h"
#include "link.h"

#include "pico/multicore.h"
#include "hardware/uart.h"
#include "hardware/gpio.h"

#include <string.h>

volatile SharedState gS;
EventQueue gEvents;
volatile Pattern gPat[NUM_PATTERNS];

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
    SRC_STEP,       // a SEQ or DRUM step pad (condition editing while held)
    SRC_PATTERN,    // a pattern pad on the Pattern page (hold + tap = copy)
};

class ButterKnife : public ComputerCard
{
public:
    ButterKnife()
    {
        memset((void*)&gS, 0, sizeof(gS));
        for (int i = 0; i < NUM_PATTERNS; i++) PatternReset(gPat[i]);
        gS.curPat       = 0;
        gS.queuedPat    = -1;
        gS.songLoop     = 1;
        gS.fileLoop     = 1;
        gS.mode         = MODE_SEQ;
        gS.page         = PAGE_NONE;
        gS.scale        = 1;                     // natural minor
        gS.root         = 0;                     // C
        gS.seqRowOffset = 3 * kScales[1].n;      // bottom row = C2
        gS.liveBase     = 48;                    // C3

        // A basic beat in pattern 1 so there's something to hear straight
        // away (replaced by the saved project, if there is one).
        gPat[0].drumSteps[0] = 0x11111111;       // kick on every beat
        gPat[0].drumSteps[1] = 0x10101010;       // snare on 2 and 4
        gPat[0].drumSteps[2] = 0x55555555;       // closed hat on 8ths
        gPat[0].drumAccent[2] = 0x11111111;
        for (int l = 0; l < NUM_LANES; l++) gS.laneNote[l] = kDefaultDrumNotes[l];

        // MIX page starting values: General MIDI defaults. Nothing is sent
        // until a fader is touched, so the synth keeps its own settings.
        for (int t = 0; t < 2; t++) {
            gS.mix[t].vol  = 100;
            gS.mix[t].pan  = 64;
            gS.mix[t].expr = 127;
            gS.mix[t].rev  = 40;
            gS.mix[t].bend = 2;
            gS.mix[t].tune = 0;
        }
        gS.revDecay  = 64;
        gS.masterVol = 127;

        memset(padSrc, 0, sizeof(padSrc));
        memset(padNote, 0, sizeof(padNote));
        memset(padCh, 0, sizeof(padCh));
        memset(padStep, 0, sizeof(padStep));
        memset(padFlags, 0, sizeof(padFlags));
        memset(qVel, 0, sizeof(qVel));
        ClearMask(seqMel); ClearMask(liveMel);
        ClearMask(qPendingOn); ClearMask(qPendingOff); ClearMask(qSounding);
        ClearMask(melSuppress);
    }

    bool UsbToComputer()        { return USBPowerState() == UFP; }
    bool UsbDetectUnsupported() { return USBPowerState() == Unsupported; }

protected:
    void ProcessSample() override
    {
        if (!started) Start();

        // Core 1 is about to erase / program flash: stay off it this sample.
        flashHold = gS.flashBusy;
        if (flashHold) gS.flashAck = gS.flashReq;

        PollControls();
        for (int i = 0; i < 4 && gEvents.tail != gEvents.head; i++) {
            uint32_t tail = gEvents.tail;
            uint32_t ev = gEvents.buf[tail];
            __dmb();
            gEvents.tail = (tail + 1) & (EVENT_QUEUE_SIZE - 1);
            HandleEvent(ev);
        }
        nowSamples++;
        RunClock();
        FileRun(false);
        RunEvents();
        UpdateOutputs();
        PumpUart();

        if (bootTimer < BOOT_INIT_DELAY && ++bootTimer == BOOT_INIT_DELAY)
            SendSynthInit(gS.projectLoaded);

        if (gS.loadDone) {                    // core 1 finished a reload
            gS.loadDone = 0;
            ClampPages();
            if (bootTimer >= BOOT_INIT_DELAY) SendSynthInit(true);
        }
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

    void SendSynthInit(bool withMix = false)
    {
        CC(MEL_CHANNEL, 0x00, 0x00);         // bank: default (melodic)
        Program(MEL_CHANNEL, gS.melProgram);
        CC(DRUM_CHANNEL, 0x00, 0x78);        // bank: drums
        Program(DRUM_CHANNEL, gS.drumProgram);
        if (!withMix) return;
        // A loaded project: put the synth's mix back how it was saved.
        uint8_t keep = gS.mixTarget;
        for (int t = 0; t < 2; t++) {
            gS.mixTarget = (uint8_t)t;
            const uint8_t ch = t ? DRUM_CHANNEL : MEL_CHANNEL;
            for (int p = MIX_VOLUME; p <= MIX_REVERB; p++) SetMix(p, GetMix(p));
            SetMix(MIX_BEND, GetMix(MIX_BEND));
            SetMix(MIX_TUNE, GetMix(MIX_TUNE));
            CC(ch, 64, gS.mix[t].hold ? 127 : 0);
            CC(ch, 66, gS.mix[t].sost ? 127 : 0);
        }
        gS.mixTarget = keep;
        SetMix(MIX_DECAY, gS.revDecay);
        SetMix(MIX_MASTER, gS.masterVol);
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
        gS.switchDown = sw == Down;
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
        if (gS.job == JOB_LOAD) return;          // wait for the load to finish
        gS.playing = 1;
        pendingReset = true;
        decidedPat = -1;
        if (gS.songMode && gS.songLen) {         // songs start from the top
            gS.songPos = songJump && songJump - 1 < gS.songLen ? (uint8_t)(songJump - 1) : 0;
            songJump = 0;
            gS.curPat = gS.song[gS.songPos].pattern;
            gS.songRep = 0;
        } else if (gS.queuedPat >= 0) {
            gS.curPat = (uint8_t)gS.queuedPat;
            gS.queuedPat = -1;
        }
        if (!gS.extClock) {       // internal clock: start right now
            intCounter = 0;
            Tick();
        }
    }

    void StopPlaying()
    {
        if (!gS.playing) return;
        gS.playing = 0;
        SeqAllOff();
        FileStop();
    }

    int NextStep() const
    {
        if (pendingReset) return 0;
        int s = gS.step + 1;
        return s >= PAT.length ? 0 : s;
    }

    // ── Sequencer voices ─────────────────────────────────────────────
    // Sequenced notes are not played directly from Tick(). Tick() works out
    // which trigs play and queues them as timed events, so each trig can
    // have its own micro-timing, length and retrigs. RunEvents() fires
    // events when their sample time arrives.
    enum : uint8_t { SE_MEL_ON, SE_MEL_OFF, SE_DRUM_ON, SE_DRUM_OFF };

    struct SeqEvent {
        uint32_t time;       // sample clock
        uint32_t len;        // ON: note length in samples
        uint32_t interval;   // ON: retrig spacing in samples
        uint16_t gen;        // OFF: only acts if the voice wasn't retriggered
        uint8_t  type, idx;  // idx = MIDI note (melodic) or lane (drums)
        uint8_t  vel, remaining;   // remaining = retrigs still to come
    };

    static const int MAX_SEQ_EVENTS = 192;
    SeqEvent evPool[MAX_SEQ_EVENTS];
    int      evCount = 0;
    uint32_t nowSamples = 0;
    uint32_t nextDue = 0;
    uint16_t melGen[128] = {};
    uint16_t drumGen[NUM_LANES] = {};

    void AddEvent(uint8_t type, uint8_t idx, uint8_t vel, uint32_t time,
                  uint32_t len, uint32_t interval, uint8_t remaining, uint16_t gen)
    {
        if (evCount >= MAX_SEQ_EVENTS) return;   // full: drop (never expected)
        SeqEvent& e = evPool[evCount++];
        e.time = time; e.len = len; e.interval = interval; e.gen = gen;
        e.type = type; e.idx = idx; e.vel = vel; e.remaining = remaining;
        if (evCount == 1 || (int32_t)(time - nextDue) < 0) nextDue = time;
    }

    void RunEvents()
    {
        if (evCount == 0 || (int32_t)(nowSamples - nextDue) < 0) return;
        int i = 0;
        while (i < evCount) {
            if ((int32_t)(nowSamples - evPool[i].time) >= 0) {
                SeqEvent e = evPool[i];
                evPool[i] = evPool[--evCount];   // swap-remove, re-check slot i
                FireEvent(e);
            } else {
                i++;
            }
        }
        if (evCount) {
            nextDue = evPool[0].time;
            for (int k = 1; k < evCount; k++)
                if ((int32_t)(evPool[k].time - nextDue) < 0) nextDue = evPool[k].time;
        }
    }

    // Length of one note of a (possibly retriggered) trig.
    static uint32_t NoteLen(const SeqEvent& e)
    {
        uint32_t len = e.len;
        if (e.remaining) {                       // leave a gap before the retrig
            uint32_t gap = e.interval * 3 / 4;
            if (len > gap) len = gap;
        }
        return len ? len : 1;
    }

    void FireEvent(const SeqEvent& e)
    {
        switch (e.type) {
            case SE_MEL_ON: {
                int n = e.idx;
                if (Test(seqMel, n) && !Test(liveMel, n) && !Test(qSounding, n))
                    NoteOff(MEL_CHANNEL, (uint8_t)n);
                NoteOn(MEL_CHANNEL, (uint8_t)n, e.vel);
                Set(seqMel, n);
                uint16_t g = ++melGen[n];
                AddEvent(SE_MEL_OFF, (uint8_t)n, 0, nowSamples + NoteLen(e), 0, 0, 0, g);
                if (e.remaining)
                    AddEvent(SE_MEL_ON, (uint8_t)n, e.vel, nowSamples + e.interval,
                             e.len, e.interval, (uint8_t)(e.remaining - 1), 0);
                SetPitchCV(n);
                UpdateSounding();
                break;
            }
            case SE_MEL_OFF: {
                int n = e.idx;
                if (melGen[n] != e.gen || !Test(seqMel, n)) break;
                Clr(seqMel, n);
                // Don't cut a note the player is still holding.
                if (!Test(liveMel, n) && !Test(qSounding, n))
                    NoteOff(MEL_CHANNEL, (uint8_t)n);
                UpdateSounding();
                break;
            }
            case SE_DRUM_ON: {
                int l = e.idx;
                uint16_t bit = (uint16_t)(1u << l);
                if (gS.drumMute & bit) break;    // muted mid-retrig
                if ((drumSeqSounding & bit) && !(drumPadHeld & bit))
                    NoteOff(DRUM_CHANNEL, gS.laneNote[l]);
                NoteOn(DRUM_CHANNEL, gS.laneNote[l], e.vel);
                drumSeqSounding |= bit;
                gS.drumFlash |= bit;
                if (l == 0) kickTrigLeft = TRIG_SAMPLES;
                uint16_t g = ++drumGen[l];
                AddEvent(SE_DRUM_OFF, (uint8_t)l, 0, nowSamples + NoteLen(e), 0, 0, 0, g);
                if (e.remaining)
                    AddEvent(SE_DRUM_ON, (uint8_t)l, e.vel, nowSamples + e.interval,
                             e.len, e.interval, (uint8_t)(e.remaining - 1), 0);
                break;
            }
            case SE_DRUM_OFF: {
                int l = e.idx;
                uint16_t bit = (uint16_t)(1u << l);
                if (drumGen[l] != e.gen || !(drumSeqSounding & bit)) break;
                drumSeqSounding &= (uint16_t)~bit;
                if (!(drumPadHeld & bit)) {
                    NoteOff(DRUM_CHANNEL, gS.laneNote[l]);
                    gS.drumFlash &= (uint16_t)~bit;
                }
                break;
            }
            default: break;
        }
    }

    void SeqMelOff()
    {
        for (int w = 0; w < 4; w++) {
            uint32_t m = seqMel[w];
            while (m) {
                int b = __builtin_ctz(m);
                m &= m - 1;
                int note = w * 32 + b;
                if (!Test(liveMel, note) && !Test(qSounding, note))
                    NoteOff(MEL_CHANNEL, (uint8_t)note);
            }
            seqMel[w] = 0;
        }
        UpdateSounding();
    }

    void SeqDrumOff()
    {
        uint16_t m = drumSeqSounding;
        while (m) {
            int l = __builtin_ctz(m);
            m &= (uint16_t)(m - 1);
            if (!((drumPadHeld >> l) & 1u))
                NoteOff(DRUM_CHANNEL, gS.laneNote[l]);
        }
        drumSeqSounding = 0;
        gS.drumFlash = drumPadHeld;
    }

    // Stop everything the sequencer is playing or has queued.
    // ── MIDI file player ─────────────────────────────────────────────
    // Plays a slot straight from flash, alongside the patterns, in time
    // with the sequencer clock: 24 file ticks per step.
    bool     flashHold = false;      // core 1 is writing flash this sample
    bool     fileOn = false;         // a file is running
    bool     filePending = false;    // chosen while playing: start at the next loop
    uint8_t  fileSlot = 0;
    uint32_t fileIdx = 0;            // next event
    uint32_t fileSteps = 0;          // whole steps played since the file (re)started
    uint32_t fileLenSteps = 1;
    uint32_t fileNotes[2][4] = {};   // notes sounding: [0] channel 1, [1] channel 10
    uint8_t  fileBent = 0, fileSustain = 0;

    const FileEvent* FileEvents(int slot) const
    {
        return (const FileEvent*)(XIP_BASE + FILE_BASE_OFFSET + (uint32_t)slot * FILE_SLOT_SIZE
                                  + sizeof(FileHeader));
    }

    void FileAllOff()
    {
        for (int t = 0; t < 2; t++) {
            const uint8_t ch = t ? DRUM_CHANNEL : MEL_CHANNEL;
            for (int w = 0; w < 4; w++) {
                uint32_t m = fileNotes[t][w];
                fileNotes[t][w] = 0;
                while (m) {
                    int b = __builtin_ctz(m);
                    m &= m - 1;
                    NoteOff(ch, (uint8_t)(w * 32 + b));
                }
            }
            if ((fileBent >> t) & 1u)    Msg((uint8_t)(0xE0 | ch), 0, 64);   // bend centre
            if ((fileSustain >> t) & 1u) CC(ch, 64, 0);
        }
        fileBent = fileSustain = 0;
    }

    void FileStop()
    {
        if (fileOn) FileAllOff();
        fileOn = false;
        filePending = false;
        gS.fileActive = 0;
    }

    void FileStart()
    {
        FileStop();
        int sel = gS.fileSel;
        if (sel < 1 || sel > FILE_SLOTS || !((gS.fileValid >> (sel - 1)) & 1u)) return;
        fileSlot = (uint8_t)(sel - 1);
        fileIdx = 0;
        fileSteps = 0;
        uint32_t len = gS.fileLen[fileSlot];
        fileLenSteps = (len + FILE_TICKS_PER_STEP - 1) / FILE_TICKS_PER_STEP;
        if (fileLenSteps < 1) fileLenSteps = 1;
        fileOn = true;
        gS.fileActive = 1;
    }

    // Called by Tick() just before each new step.
    void FileStepBoundary(bool restart, bool loopStart)
    {
        if (restart || (filePending && loopStart)) {
            FileStart();
            return;
        }
        if (!fileOn) return;
        FileRun(true);                   // anything left in the step just ending
        if (++fileSteps >= fileLenSteps) {
            FileAllOff();
            if (gS.fileLoop) {
                fileSteps = 0;
                fileIdx = 0;
            } else {
                fileOn = false;
                gS.fileActive = 0;
            }
        }
    }

    // Send the events that are due. `flush`: everything up to the end of
    // the current step (called at the step boundary).
    void FileRun(bool flush)
    {
        if (!fileOn || !gS.playing || flashHold) return;
        if (!((gS.fileValid >> fileSlot) & 1u) || gS.fileSel != fileSlot + 1) {
            FileStop();
            return;
        }
        uint32_t frac = FILE_TICKS_PER_STEP - 1;
        if (!flush) {
            frac = (uint32_t)sinceTick * FILE_TICKS_PER_STEP / (uint32_t)(period > 0 ? period : 1);
            if (frac > FILE_TICKS_PER_STEP - 1) frac = FILE_TICKS_PER_STEP - 1;
        }
        const uint32_t due = fileSteps * FILE_TICKS_PER_STEP + frac;
        const uint32_t count = gS.fileCount[fileSlot];
        const FileEvent* ev = FileEvents(fileSlot);
        // A few per sample keeps the interrupt short; the MIDI line is far
        // slower than this anyway.
        for (int n = flush ? 64 : 4; n > 0 && fileIdx < count; n--) {
            const FileEvent e = ev[fileIdx];
            if (e.tick > due) break;
            fileIdx++;
            FileEmit(e.status, e.d1 & 0x7F, e.d2 & 0x7F);
        }
    }

    void FileEmit(uint8_t status, uint8_t d1, uint8_t d2)
    {
        const uint8_t ch = status & 0x0F;
        if (ch != MEL_CHANNEL && ch != DRUM_CHANNEL) return;
        const int t = ch == DRUM_CHANNEL;
        switch (status & 0xF0) {
            case 0x90:
                if (d2) {
                    if (Test(fileNotes[t], d1)) NoteOff(ch, d1);   // retrigger
                    NoteOn(ch, d1, d2);
                    Set(fileNotes[t], d1);
                    if (!t) SetPitchCV(d1);
                    break;
                }
                [[fallthrough]];
            case 0x80:
                if (Test(fileNotes[t], d1)) {
                    Clr(fileNotes[t], d1);
                    NoteOff(ch, d1);
                }
                break;
            case 0xB0:
                if (d1 == 64) fileSustain |= (uint8_t)(1u << t);
                CC(ch, d1, d2);
                break;
            case 0xC0: Program(ch, d1); break;
            case 0xE0:
                fileBent |= (uint8_t)(1u << t);
                Msg((uint8_t)(0xE0 | ch), d1, d2);
                break;
            default: break;
        }
    }

    // Choose a file (0 = none). While playing, a new file starts at the
    // start of the next pattern loop so it lines up with the bar.
    void SetFile(int sel)
    {
        if (sel < 0 || sel > FILE_SLOTS) return;
        FileStop();
        gS.fileSel = (uint8_t)sel;
        if (sel && gS.playing) filePending = true;
    }

    void SeqAllOff()
    {
        evCount = 0;
        SeqMelOff();
        SeqDrumOff();
    }

    // ── Trig conditions ──────────────────────────────────────────────
    static const int MEL_TRACK = NUM_LANES;   // PRE state: 16 drum lanes + melodic
    uint32_t loopCount = 0;                   // loops since Play (0 = first)
    bool     preResult[NUM_LANES + 1] = {};
    uint32_t rng = 0x2545F491;

    uint32_t Random()
    {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    }

    bool EvalCond(uint8_t idx, int track, uint32_t loop)
    {
        if (idx == 0 || idx >= NUM_CONDS) return true;   // always
        const TrigCond& c = kConds[idx];
        bool r;
        switch (c.type) {
            case COND_PROB:   r = (int)(Random() % 100u) < c.a;              break;
            case COND_RATIO:  r = (loop % c.b) + 1 == c.a;                   break;
            case COND_FILL:   r = gS.fillHeld;                               break;
            case COND_NFILL:  r = !gS.fillHeld;                              break;
            case COND_FIRST:  r = loop == 0;                                 break;
            case COND_NFIRST: r = loop != 0;                                 break;
            case COND_PRE:    return preResult[track];
            case COND_NPRE:   return !preResult[track];
            default:          r = true;                                      break;
        }
        preResult[track] = r;   // PRE / !PRE read this, but don't change it
        return r;
    }

    // ── Scheduling a step ────────────────────────────────────────────
    enum : uint8_t {
        SCHED_ON_OR_LATE,   // trigs with micro-timing >= 0 (at this tick)
        SCHED_EARLY,        // trigs with micro-timing < 0 (one tick ahead)
        SCHED_ALL,          // first step after Play/reset: everything, now
    };

    bool MicroMatches(int micro, uint8_t which)
    {
        if (which == SCHED_ALL) return true;
        return which == SCHED_EARLY ? micro < 0 : micro >= 0;
    }

    // Retrig: decide now whether this trig retriggers (its own chance).
    void RetrigFor(const volatile StepLocks& L, uint8_t& remaining, uint32_t& interval)
    {
        remaining = 0;
        interval = 0;
        if (!L.rprob) return;
        if ((int)(Random() % 100u) >= LockRetrigPercent(L.rprob)) return;
        remaining = (uint8_t)(L.rnum + 1);   // rnum+2 triggers in total
        interval = (uint32_t)period * 16u / kRetrigRates[L.rrate];
        if (interval < 48) interval = 48;    // 1 ms floor
    }

    uint32_t LockLen(const volatile StepLocks& L, uint32_t dflt)
    {
        if (!L.len) return dflt;
        return (uint32_t)period * kLenEighths[L.len] / 8u;
    }

    // base: samples from now to the step's grid position (0, or one step
    // ahead for SCHED_EARLY).
    void ScheduleStep(int pi, int s, uint32_t loop, int32_t base, uint8_t which)
    {
        volatile Pattern& P = gPat[pi];
        const bool atStep = which != SCHED_EARLY;   // recording suppression applies

        // Melodic: one set of locks for every note in the step.
        const volatile StepLocks& M = P.seqLock[s];
        int micro = M.micro - MICRO_ZERO;
        bool hasNotes = P.seqNotes[s][0] | P.seqNotes[s][1] | P.seqNotes[s][2] | P.seqNotes[s][3];
        if (hasNotes && MicroMatches(micro, which) && EvalCond(M.cond, MEL_TRACK, loop)) {
            int32_t off = base + micro * period / 24;
            if (off < 0) off = 0;
            uint8_t vel = M.vel ? LockVelocity(M.vel) : P.seqVel[s];
            uint32_t len = LockLen(M, (uint32_t)((period * gateNum) >> 12));
            uint8_t rem; uint32_t iv;
            RetrigFor(M, rem, iv);
            for (int w = 0; w < 4; w++) {
                uint32_t m = P.seqNotes[s][w] & (atStep ? ~melSuppress[w] : 0xFFFFFFFFu);
                while (m) {
                    int b = __builtin_ctz(m);
                    m &= m - 1;
                    AddEvent(SE_MEL_ON, (uint8_t)(w * 32 + b), vel, nowSamples + (uint32_t)off, len, iv, rem, 0);
                }
            }
        }
        if (atStep) ClearMask(melSuppress);

        // Drums: each lane has its own locks.
        const uint32_t drumLen = (uint32_t)(period / 2 < 2400 ? period / 2 : 2400);
        for (int l = 0; l < NUM_LANES; l++) {
            if (!((P.drumSteps[l] >> s) & 1u)) continue;
            if ((gS.drumMute >> l) & 1u) continue;
            if (atStep && ((drumSuppress >> l) & 1u)) continue;
            const volatile StepLocks& L = P.drumLock[l][s];
            int mi = L.micro - MICRO_ZERO;
            if (!MicroMatches(mi, which)) continue;
            if (!EvalCond(L.cond, l, loop)) continue;
            int32_t off = base + mi * period / 24;
            if (off < 0) off = 0;
            bool acc = (P.drumAccent[l] >> s) & 1u;
            uint8_t vel = L.vel ? LockVelocity(L.vel) : (acc ? 127 : drumVel);
            uint8_t rem; uint32_t iv;
            RetrigFor(L, rem, iv);
            AddEvent(SE_DRUM_ON, (uint8_t)l, vel, nowSamples + (uint32_t)off, LockLen(L, drumLen), iv, rem, 0);
        }
        if (atStep) drumSuppress = 0;
    }

    // ── Patterns and song ────────────────────────────────────────────
    static const int PAT_STOP = -2;   // song finished (not looping)
    int decidedPat = -1;              // next loop's pattern, once decided
    uint8_t songJump = 0;             // song entry + 1 to jump to at the next loop

    // Called once per loop: which pattern plays next?
    int DecideNextPattern()
    {
        if (gS.songMode && gS.songLen && songJump) {   // "play from here"
            gS.songPos = (uint8_t)(songJump - 1 < gS.songLen ? songJump - 1 : 0);
            gS.songRep = 0;
            songJump = 0;
            return gS.song[gS.songPos].pattern;
        }
        songJump = 0;
        if (gS.songMode && gS.songLen) {
            if (gS.songPos >= gS.songLen) gS.songPos = 0;
            if (++gS.songRep >= gS.song[gS.songPos].repeats) {
                gS.songRep = 0;
                if (gS.songPos + 1 >= gS.songLen) {
                    if (!gS.songLoop) return PAT_STOP;
                    gS.songPos = 0;
                } else {
                    gS.songPos++;
                }
            }
            return gS.song[gS.songPos].pattern;
        }
        if (gS.queuedPat >= 0) {
            int p = gS.queuedPat;
            gS.queuedPat = -1;
            return p;
        }
        return gS.curPat;
    }

    void Tick()
    {
        sinceTick = 0;

        if (gS.playing) {
            bool restart = pendingReset;
            int next = NextStep();
            if (restart) {
                loopCount = 0;                     // (re)started: first loop
                decidedPat = -1;
            } else if (next == 0) {
                // End of a loop: move to the pattern decided one step ago
                // (when the next loop's early trigs were queued).
                int np = decidedPat >= 0 ? decidedPat : DecideNextPattern();
                decidedPat = -1;
                if (np == PAT_STOP) {
                    StopPlaying();
                    gS.songPos = 0;
                    gS.songRep = 0;
                    goto quantised;
                }
                if (np != gS.curPat) { gS.curPat = (uint8_t)np; loopCount = 0; }
                else                 loopCount++;
            }
            FileStepBoundary(restart, next == 0);
            gS.step = (uint8_t)next;
            pendingReset = false;

            // This step's on-time and late trigs (on a restart, early ones
            // too: there was no previous tick to queue them).
            ScheduleStep(gS.curPat, next, loopCount, 0, restart ? SCHED_ALL : SCHED_ON_OR_LATE);

            // The following step's early (negative micro-timing) trigs. If
            // that's step 1 of the next loop, decide now which pattern it is.
            int after = NextStep();
            int afterPat = gS.curPat;
            uint32_t afterLoop = loopCount;
            if (after == 0) {
                if (pendingReset) {
                    afterLoop = 0;
                } else {
                    decidedPat = DecideNextPattern();
                    afterPat = decidedPat;
                    afterLoop = (decidedPat == gS.curPat) ? loopCount + 1 : 0;
                }
            }
            if (afterPat != PAT_STOP)
                ScheduleStep(afterPat, after, afterLoop, period, SCHED_EARLY);

            clockPulseLeft = TRIG_SAMPLES;
        }
quantised:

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
                    // This step has already been queued, so no double trigger.
                    int st = gS.step;
                    if (!(PAT.seqNotes[st][0] | PAT.seqNotes[st][1] | PAT.seqNotes[st][2] | PAT.seqNotes[st][3]))
                        LockReset(PAT.seqLock[st]);
                    PAT.seqNotes[st][note >> 5] |= 1u << (note & 31);
                    PAT.seqVel[st] = qVel[note];
                }
            }
        }
        UpdateSounding();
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
        if (!(PAT.seqNotes[s][0] | PAT.seqNotes[s][1] | PAT.seqNotes[s][2] | PAT.seqNotes[s][3]))
            LockReset(PAT.seqLock[s]);
        PAT.seqNotes[s][note >> 5] |= 1u << (note & 31);
        PAT.seqVel[s] = vel;
    }

    void RecordDrum(int lane, uint8_t vel)
    {
        if (!(gS.rec && gS.playing)) return;
        int s = gS.step;
        if (sinceTick > period / 2) {
            s = NextStep();
            drumSuppress |= (uint16_t)(1u << lane);
        }
        if (!((PAT.drumSteps[lane] >> s) & 1u)) LockReset(PAT.drumLock[lane][s]);
        PAT.drumSteps[lane] |= 1u << s;
        if (vel >= 110) PAT.drumAccent[lane] |= 1u << s;
        else            PAT.drumAccent[lane] &= ~(1u << s);
    }

    // ── Pads ─────────────────────────────────────────────────────────
    uint8_t padSrc[100];
    uint8_t padNote[100];
    uint8_t padCh[100];
    uint8_t padStep[100];     // SRC_STEP: which step the pad is
    uint8_t padFlags[100];    // SRC_STEP: PF_* below
    uint8_t heldStepPad = 0;  // most recent held step pad (0 = none)
    uint8_t heldDrumPad = 0;  // most recent held drum instrument pad (0 = none)

    enum : uint8_t {
        PF_REMOVE = 1,   // the pad was pressed on an existing trig: remove it on release...
        PF_EDITED = 2,   // ...unless its condition was changed while held
        PF_DRUM   = 4,   // drum step (else melodic)
        PF_AUDITION = 8, // a note is sounding while the pad is held
    };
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
        } else if (type == EV_TRANSPORT) {
            if (d1) StartPlaying(); else StopPlaying();
        } else if (type == EV_FILE) {
            gS.fileLoop = d2 ? 1 : 0;
            if (d1 != gS.fileSel) SetFile(d1);
        } else if (type == EV_DISCONNECT) {
            for (int i = 0; i < 100; i++) if (padSrc[i]) PadRelease((uint8_t)i);
            gS.clearHeld = 0;
            gS.fillHeld = 0;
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
                    NoteOff(DRUM_CHANNEL, gS.laneNote[note]);
                    gS.drumFlash &= (uint16_t)~(1u << note);
                }
                break;
            case SRC_AUDITION:
                NoteOff(padCh[pad], note);
                break;
            case SRC_STEP:
                StepRelease(pad);
                break;
            case SRC_PATTERN:
                if (gS.patHeld == note + 1) gS.patHeld = 0;
                break;
            default:
                break;
        }
        if (pad == heldDrumPad) heldDrumPad = 0;
        padSrc[pad] = SRC_NONE;
        UpdateSounding();
    }

    void PadPress(uint8_t pad, uint8_t vel)
    {
        if (padSrc[pad]) PadRelease(pad);   // lost a release somewhere
        int r = pad / 10 - 1, c = pad % 10 - 1;
        if (gS.clearHeld) clearUsed = true;
        // A reload, copy or clear is rewriting pattern memory: hands off.
        if (gS.job != JOB_NONE && gS.job != JOB_SAVE) return;

        // While a step is held, its lock editor covers half the grid:
        // top row = parameter tabs, three rows below = values.
        if (gS.page == PAGE_NONE && gS.holdActive) {
            bool inPicker = gS.holdPickerLow ? (r < 4) : (r >= 4);
            if (inPicker) {
                int row = gS.holdPickerLow ? (3 - r) : (7 - r);   // 0 = top row of editor
                if (row == 0) {
                    if (c == LT_CLEAR) ClearHeldLocks();
                    else               gS.lockTab = (uint8_t)c;
                } else {
                    int idx = (row - 1) * 8 + c;
                    if (idx < LockTabCount(gS.lockTab)) SetHeldLock(idx);
                }
                return;
            }
        }

        switch (gS.page) {
            case PAGE_MIX:    MixPad(r, c);         return;
            case PAGE_SOUND:  SoundPad(pad, r, c);  return;
            case PAGE_PATTERN: PatternPad(pad, r, c); return;
            case PAGE_SONG:   SongPad(r, c);        return;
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
            for (int w = 0; w < 4; w++) PAT.seqNotes[s][w] = 0;
            LockReset(PAT.seqLock[s]);
            return;
        }
        int note = DegreeToNote(gS.seqRowOffset + r, gS.scale, gS.root);
        if (note < 0 || note > 127) return;
        bool wasEmpty = !(PAT.seqNotes[s][0] | PAT.seqNotes[s][1] | PAT.seqNotes[s][2] | PAT.seqNotes[s][3]);
        uint32_t bit = 1u << (note & 31);
        uint8_t flags = 0;
        if (PAT.seqNotes[s][note >> 5] & bit) {
            flags = PF_REMOVE;            // removed on release, unless edited
        } else {
            PAT.seqNotes[s][note >> 5] |= bit;
            if (wasEmpty) {
                PAT.seqVel[s] = 100;
                LockReset(PAT.seqLock[s]);
            }
            if (!gS.playing) {
                NoteOn(MEL_CHANNEL, (uint8_t)note, 100);   // audition
                flags |= PF_AUDITION;
            }
        }
        HoldStep(pad, (uint8_t)s, (uint8_t)note, flags, r >= 4);
    }

    // A step pad goes down: show its lock editor until it's released.
    void HoldStep(uint8_t pad, uint8_t step, uint8_t noteOrLane, uint8_t flags, bool pickerLow)
    {
        padSrc[pad]   = SRC_STEP;
        padStep[pad]  = step;
        padNote[pad]  = noteOrLane;
        padFlags[pad] = flags;
        heldStepPad   = pad;
        gS.holdPickerLow = pickerLow;
        gS.holdActive = 1;
        CopyHeldLocks();
    }

    volatile StepLocks& HeldLocks()
    {
        uint8_t p = heldStepPad;
        if (padFlags[p] & PF_DRUM) return PAT.drumLock[padNote[p]][padStep[p]];
        return PAT.seqLock[padStep[p]];
    }

    void CopyHeldLocks()
    {
        volatile StepLocks& l = HeldLocks();
        gS.holdLock.cond  = l.cond;  gS.holdLock.vel   = l.vel;
        gS.holdLock.len   = l.len;   gS.holdLock.micro = l.micro;
        gS.holdLock.rprob = l.rprob; gS.holdLock.rnum  = l.rnum;
        gS.holdLock.rrate = l.rrate;
    }

    void SetHeldLock(int idx)
    {
        int tab = gS.lockTab;
        int n = LockTabCount(tab);
        if (n == 0) return;
        if (idx < 0) idx = 0;
        if (idx >= n) idx = n - 1;
        LockSet(HeldLocks(), tab, idx);
        padFlags[heldStepPad] |= PF_EDITED;
        CopyHeldLocks();
    }

    void ClearHeldLocks()
    {
        LockReset(HeldLocks());
        padFlags[heldStepPad] |= PF_EDITED;
        CopyHeldLocks();
    }

    void StepRelease(uint8_t pad)
    {
        uint8_t f = padFlags[pad];
        int s = padStep[pad];
        if (f & PF_DRUM) {
            int lane = padNote[pad];
            if ((f & PF_REMOVE) && !(f & PF_EDITED)) {
                PAT.drumSteps[lane]  &= ~(1u << s);
                PAT.drumAccent[lane] &= ~(1u << s);
                LockReset(PAT.drumLock[lane][s]);
            }
        } else {
            int note = padNote[pad];
            if (f & PF_AUDITION) NoteOff(MEL_CHANNEL, (uint8_t)note);
            if ((f & PF_REMOVE) && !(f & PF_EDITED)) {
                PAT.seqNotes[s][note >> 5] &= ~(1u << (note & 31));
                if (!(PAT.seqNotes[s][0] | PAT.seqNotes[s][1] | PAT.seqNotes[s][2] | PAT.seqNotes[s][3]))
                    LockReset(PAT.seqLock[s]);
            }
        }
        padFlags[pad] = 0;
        if (pad == heldStepPad) {
            // Fall back to another step pad that's still held, if any.
            heldStepPad = 0;
            for (int i = 11; i <= 88; i++) {
                if (i != pad && padSrc[i] == SRC_STEP) { heldStepPad = (uint8_t)i; break; }
            }
            if (heldStepPad) CopyHeldLocks();
            else             gS.holdActive = 0;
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
                uint8_t flags = PF_DRUM;
                if (PAT.drumSteps[lane] & bit) {
                    flags |= PF_REMOVE;   // removed on release, unless edited
                } else {
                    PAT.drumSteps[lane] |= bit;
                    LockReset(PAT.drumLock[lane][s]);
                }
                HoldStep(pad, (uint8_t)s, (uint8_t)lane, flags, true);
            } else {
                PAT.drumAccent[lane] ^= bit;
                if (PAT.drumAccent[lane] & bit) PAT.drumSteps[lane] |= bit;
            }
            return;
        }
        if (c < 4) {
            int l = r * 4 + c;
            gS.drumLane = (uint8_t)l;
            if (gS.clearHeld) {          // Clear + pad: empty that lane
                ClearLane(l);
                return;
            }
            NoteOn(DRUM_CHANNEL, gS.laneNote[l], vel);
            drumPadHeld |= (uint16_t)(1u << l);
            gS.drumFlash |= (uint16_t)(1u << l);
            if (l == 0) kickTrigLeft = TRIG_SAMPLES;
            padSrc[pad]  = SRC_DRUM;
            padNote[pad] = (uint8_t)l;
            heldDrumPad  = pad;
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

    // ── Pattern page ─────────────────────────────────────────────────
    // Rows 8-7: patterns 1-16.   Rows 6-3: length 1-32.
    // Row 2: [Song page] [Song on/off] [Loop] . [File 1] [File 2] [File 3] [File 4]
    // Row 1: [Save] [Reload]  (press twice to confirm) ... [File loop]
    void ClampPages()
    {
        int maxSeqPage = (PAT.length - 1) / 8;
        if (gS.seqPage > maxSeqPage) gS.seqPage = (uint8_t)maxSeqPage;
        int maxDrumPage = (PAT.length - 1) / 16;
        if (gS.drumPage > maxDrumPage) gS.drumPage = (uint8_t)maxDrumPage;
    }

    bool PostJob(uint8_t type, uint8_t a = 0, uint8_t b = 0)
    {
        if (gS.job != JOB_NONE) return false;
        gS.jobA = a;
        gS.jobB = b;
        __dmb();
        gS.job = type;
        return true;
    }

    void SelectPattern(int p)
    {
        if (gS.playing) {
            // Switch at the end of this loop. A manual choice leaves song mode.
            gS.songMode = 0;
            gS.queuedPat = (int8_t)(p == gS.curPat && decidedPat < 0 ? -1 : p);
            if (decidedPat >= 0) decidedPat = p;   // the next loop is already decided
        } else {
            gS.curPat = (uint8_t)p;
            gS.queuedPat = -1;
            ClampPages();
        }
    }

    void SetSongMode(bool on)
    {
        gS.songMode = on;
        if (on && gS.playing && gS.songLen) {
            songJump = 1;                       // from the top, at the next loop
            if (decidedPat >= 0) decidedPat = DecideNextPattern();
        }
    }

    void PatternPad(uint8_t pad, int r, int c)
    {
        if (r != 0) gS.saveArmed = gS.loadArmed = 0;
        if (r >= 6) {
            int p = (7 - r) * 8 + c;
            if (gS.clearHeld) {                      // Clear + pattern: wipe it
                PostJob(JOB_CLEAR, (uint8_t)p);
                return;
            }
            if (gS.patHeld && gS.patHeld - 1 != p) { // hold one, tap another: copy
                PostJob(JOB_COPY, (uint8_t)(gS.patHeld - 1), (uint8_t)p);
                return;
            }
            padSrc[pad] = SRC_PATTERN;
            padNote[pad] = (uint8_t)p;
            gS.patHeld = (uint8_t)(p + 1);
            SelectPattern(p);
            return;
        }
        if (r >= 2) {
            PAT.length = (uint8_t)((5 - r) * 8 + c + 1);
            ClampPages();
            return;
        }
        if (r == 1) {
            if (c == 0) gS.page = PAGE_SONG;
            else if (c == 1) SetSongMode(!gS.songMode);
            else if (c == 2) gS.songLoop ^= 1;
            else if (c >= 4) {                       // MIDI files 1-4
                int f = c - 3;
                if (gS.fileSel == f) SetFile(0);
                else if ((gS.fileValid >> (f - 1)) & 1u) SetFile(f);
            }
            return;
        }
        // Bottom row: Save / Reload.
        if (c == 0) {
            gS.loadArmed = 0;
            if (!gS.saveArmed) { gS.saveArmed = 1; gS.flashResult = 0; return; }
            if (PostJob(JOB_SAVE)) gS.saveArmed = 0;
        } else if (c == 1) {
            gS.saveArmed = 0;
            if (!gS.loadArmed) { gS.loadArmed = 1; gS.flashResult = 0; return; }
            StopPlaying();
            if (PostJob(JOB_LOAD)) gS.loadArmed = 0;
        } else {
            gS.saveArmed = gS.loadArmed = 0;
            if (c == 7) gS.fileLoop ^= 1;
        }
    }

    // ── Song page ────────────────────────────────────────────────────
    // Rows 8-5: the chain, 32 entries.  Rows 4-3: patterns 1-16.
    // Row 2: repeats 1-8 for the selected entry.
    // Row 1: [Insert] [Delete] [Song on/off] [Loop] [Play from here] ... [Back]
    void SongPad(int r, int c)
    {
        int cur = gS.songCursor;
        bool onEntry = cur < gS.songLen;
        if (r >= 4) {
            int e = (7 - r) * 8 + c;
            if (e > gS.songLen) return;
            if (gS.clearHeld && e < gS.songLen) { DeleteEntry(e); return; }
            gS.songCursor = (uint8_t)e;
            return;
        }
        if (r >= 2) {
            int p = (3 - r) * 8 + c;
            if (onEntry) {
                gS.song[cur].pattern = (uint8_t)p;
            } else if (gS.songLen < SONG_MAX) {
                gS.song[gS.songLen].pattern = (uint8_t)p;
                gS.song[gS.songLen].repeats = 1;
                gS.songLen++;
                gS.songCursor = gS.songLen;          // keep appending
            }
            return;
        }
        if (r == 1) {
            if (onEntry) gS.song[cur].repeats = (uint8_t)(c + 1);
            return;
        }
        switch (c) {
            case 0:                                   // insert a copy before the cursor
                if (onEntry && gS.songLen < SONG_MAX) {
                    for (int i = gS.songLen; i > cur; i--) {
                        gS.song[i].pattern = gS.song[i - 1].pattern;
                        gS.song[i].repeats = gS.song[i - 1].repeats;
                    }
                    gS.songLen++;
                    if (gS.playing && gS.songPos >= cur) gS.songPos++;
                }
                break;
            case 1: if (onEntry) DeleteEntry(cur); break;
            case 2: SetSongMode(!gS.songMode); break;
            case 3: gS.songLoop ^= 1; break;
            case 4:                                   // play from the selected entry
                if (!onEntry) break;
                gS.songMode = 1;
                songJump = (uint8_t)(cur + 1);
                if (!gS.playing) StartPlaying();
                else if (decidedPat >= 0) decidedPat = DecideNextPattern();
                break;
            case 7: gS.page = PAGE_PATTERN; break;
            default: break;
        }
    }

    void DeleteEntry(int e)
    {
        for (int i = e; i + 1 < gS.songLen; i++) {
            gS.song[i].pattern = gS.song[i + 1].pattern;
            gS.song[i].repeats = gS.song[i + 1].repeats;
        }
        gS.songLen--;
        if (gS.songCursor > gS.songLen) gS.songCursor = gS.songLen;
        if (gS.songPos > e) gS.songPos--;
        if (gS.songPos >= gS.songLen) gS.songPos = 0;
    }

    void SongNudge(int dir)                           // Up/Down: repeats
    {
        int cur = gS.songCursor;
        if (cur >= gS.songLen) return;
        int v = gS.song[cur].repeats + dir;
        if (v < 1 || v > 64) return;
        gS.song[cur].repeats = (uint8_t)v;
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
                NoteOff(DRUM_CHANNEL, gS.laneNote[l]);
        }
        CC(MEL_CHANNEL, 123, 0);     // all notes off
        CC(DRUM_CHANNEL, 123, 0);
        CC(MEL_CHANNEL, 120, 0);     // all sound off
        CC(DRUM_CHANNEL, 120, 0);
        ClearMask(seqMel); ClearMask(liveMel);
        ClearMask(qPendingOn); ClearMask(qPendingOff); ClearMask(qSounding);
        drumSeqSounding = drumPadHeld = 0;
        gS.drumFlash = 0;
        evCount = 0;                 // drop queued sequencer notes
        // Keep held step pads (so their release still works); forget the rest.
        for (int i = 0; i < 100; i++) if (padSrc[i] != SRC_STEP) padSrc[i] = SRC_NONE;
        heldDrumPad = 0;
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
        if (cc == 29) {                       // Fill (momentary)
            gS.fillHeld = press;
            return;
        }
        if (!press) return;

        const bool grid = gS.page == PAGE_NONE;
        switch (cc) {
            case 91: Scroll(+1); break;                  // Up
            case 92: Scroll(-1); break;                  // Down
            case 93:                                     // Left
                if (gS.page == PAGE_MIX) MixNudge(-1);
                else if (gS.page == PAGE_SONG) { if (gS.songCursor) gS.songCursor--; }
                else if (gS.page == PAGE_SOUND) gS.soundBank = 0;
                else if (grid && gS.mode == MODE_SEQ && gS.seqPage > 0) gS.seqPage--;
                else if (grid && gS.mode == MODE_DRUM) gS.drumPage = 0;
                break;
            case 94:                                     // Right
                if (gS.page == PAGE_MIX) MixNudge(+1);
                else if (gS.page == PAGE_SONG) { if (gS.songCursor < gS.songLen) gS.songCursor++; }
                else if (gS.page == PAGE_SOUND) gS.soundBank = 1;
                else if (grid && gS.mode == MODE_SEQ && gS.seqPage < (PAT.length - 1) / 8) gS.seqPage++;
                else if (grid && gS.mode == MODE_DRUM && PAT.length > 16) gS.drumPage = 1;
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
            case 49:
                if (gS.page == PAGE_SONG) gS.page = PAGE_NONE;
                else TogglePage(PAGE_PATTERN);
                break;
            case 39: TogglePage(PAGE_SCALE);  break;
            case 19: TogglePage(PAGE_MIX); break;
            default: break;
        }
    }

    void Scroll(int dir)
    {
        if (gS.page == PAGE_SONG) { SongNudge(dir); return; }
        if (gS.page != PAGE_NONE) return;
        if (heldDrumPad && padSrc[heldDrumPad] == SRC_DRUM) {
            ChangeLaneNote(padNote[heldDrumPad], dir);
            return;
        }
        if (gS.holdActive && heldStepPad) {
            if (gS.lockTab != LT_CLEAR)
                SetHeldLock(LockGet(gS.holdLock, gS.lockTab) + dir);
            return;
        }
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
            ClearLane(gS.drumLane);
        } else {
            for (int s = 0; s < MAX_STEPS; s++) {
                for (int w = 0; w < 4; w++) PAT.seqNotes[s][w] = 0;
                LockReset(PAT.seqLock[s]);
            }
        }
    }

    // Hold a drum pad + Up/Down: change the note that lane plays.
    void ChangeLaneNote(int lane, int dir)
    {
        int oldNote = gS.laneNote[lane];
        int n = oldNote + dir;
        if (n < 0 || n > 127) return;
        NoteOff(DRUM_CHANNEL, (uint8_t)oldNote);
        drumSeqSounding &= (uint16_t)~(1u << lane);
        gS.laneNote[lane] = (uint8_t)n;
        NoteOn(DRUM_CHANNEL, (uint8_t)n, 100);   // hear it; the pad release ends it
    }

    // ── MIX page ─────────────────────────────────────────────────────
    // Top row: [target ch1/ch10] [Hold] [Sostenuto] [Panic] [Reset ctrls]
    // Rows 1-7: eight 7-step faders, see MixParam in shared.h.
    void MixPad(int r, int c)
    {
        const int t = gS.mixTarget;
        const uint8_t ch = t ? DRUM_CHANNEL : MEL_CHANNEL;
        volatile ChanMix& m = gS.mix[t];
        if (r == 7) {
            switch (c) {
                case 0: gS.mixTarget ^= 1; break;
                case 1: m.hold ^= 1; CC(ch, 64, m.hold ? 127 : 0); break;
                case 2: m.sost ^= 1; CC(ch, 66, m.sost ? 127 : 0); break;
                case 3: Panic(); break;
                case 4: ResetControllers(t); break;
                default: break;
            }
            return;
        }
        gS.mixLast = (uint8_t)c;
        SetMix(c, kMixLevels[c][r]);
    }

    void MixNudge(int dir)
    {
        int p = gS.mixLast;
        int step = (p == MIX_BEND || p == MIX_TUNE) ? 1 : 4;
        SetMix(p, GetMix(p) + dir * step);
    }

    int GetMix(int p)
    {
        volatile ChanMix& m = gS.mix[gS.mixTarget];
        switch (p) {
            case MIX_VOLUME:     return m.vol;
            case MIX_PAN:        return m.pan;
            case MIX_EXPRESSION: return m.expr;
            case MIX_REVERB:     return m.rev;
            case MIX_DECAY:      return gS.revDecay;
            case MIX_BEND:       return m.bend;
            case MIX_TUNE:       return m.tune;
            default:             return gS.masterVol;
        }
    }

    void SetMix(int p, int v)
    {
        const int t = gS.mixTarget;
        const uint8_t ch = t ? DRUM_CHANNEL : MEL_CHANNEL;
        volatile ChanMix& m = gS.mix[t];
        if (p == MIX_BEND)      v = v < 0 ? 0 : (v > 24 ? 24 : v);
        else if (p == MIX_TUNE) v = v < -24 ? -24 : (v > 24 ? 24 : v);
        else                    v = v < 0 ? 0 : (v > 127 ? 127 : v);
        switch (p) {
            case MIX_VOLUME:     m.vol  = (uint8_t)v; CC(ch, 7, (uint8_t)v);  break;
            case MIX_PAN:        m.pan  = (uint8_t)v; CC(ch, 10, (uint8_t)v); break;
            case MIX_EXPRESSION: m.expr = (uint8_t)v; CC(ch, 11, (uint8_t)v); break;
            case MIX_REVERB:     m.rev  = (uint8_t)v; CC(ch, 91, (uint8_t)v); break;
            case MIX_DECAY:      gS.revDecay = (uint8_t)v; CC(MEL_CHANNEL, 12, (uint8_t)v); break;
            case MIX_BEND:       m.bend = (uint8_t)v; Rpn(ch, 0, (uint8_t)v);  break;
            case MIX_TUNE:       m.tune = (int8_t)v;  Rpn(ch, 2, (uint8_t)(64 + v)); break;
            default:             gS.masterVol = (uint8_t)v; MasterVolume((uint8_t)v); break;
        }
    }

    // Registered parameter: select with CC 101/100, set with data entry
    // CC 6 (+ CC 38 = 0), then deselect so stray data entry does nothing.
    void Rpn(uint8_t ch, uint8_t param, uint8_t value)
    {
        CC(ch, 101, 0);
        CC(ch, 100, param);
        CC(ch, 6, value);
        CC(ch, 38, 0);
        CC(ch, 101, 127);
        CC(ch, 100, 127);
    }

    // Universal real-time SysEx, device control 0x01: master volume.
    void MasterVolume(uint8_t v)
    {
        static const uint8_t head[] = {0xF0, 0x7F, 0x7F, 0x04, 0x01};
        for (uint8_t b : head) TxByte(b);
        TxByte(0x00);          // LSB
        TxByte(v & 0x7F);      // MSB
        TxByte(0xF7);
        runningStatus = 0;     // SysEx cancels running status
    }

    void ResetControllers(int t)
    {
        CC(t ? DRUM_CHANNEL : MEL_CHANNEL, 121, 0);
        // Mirror what "reset all controllers" does on the synth.
        gS.mix[t].expr = 127;
        gS.mix[t].hold = 0;
        gS.mix[t].sost = 0;
    }

    void ClearLane(int l)
    {
        PAT.drumSteps[l] = 0;
        PAT.drumAccent[l] = 0;
        for (int s = 0; s < MAX_STEPS; s++) LockReset(PAT.drumLock[l][s]);
    }
};

static bool sUsbDetectUnsupported = false;

static void core1_entry()
{
    // Rev 1.0 boards can't tell a computer from a Launchpad: hold the
    // switch down at power-up for link mode.
    if (sUsbDetectUnsupported) {
        sleep_ms(300);                 // let core 0 read the switch
        if (gS.switchDown) gS.linkMode = 1;
    }
    if (gS.linkMode) LinkCore1Main();
    else             LaunchpadCore1Main();
}

int main()
{
    set_sys_clock_khz(144000, true);

    // static, not a local: the card object (pattern data, event queue,
    // MIDI buffer) is several KB, far more than core 0's 2 KB stack. As a
    // local it overflowed into core 1's stack and broke the USB host.
    static ButterKnife card;
    ProjectLoad();          // last saved project, if there is one
    FilesScan();            // MIDI files uploaded from the web editor

    // Plugged into a computer (rather than powering a Launchpad)? Then be a
    // USB MIDI device for the web editor instead of hosting the Launchpad.
    gS.linkMode = card.UsbToComputer();
    sUsbDetectUnsupported = card.UsbDetectUnsupported();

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
