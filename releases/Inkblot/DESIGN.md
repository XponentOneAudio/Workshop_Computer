# Inkblot — design spec (draft 0.1)

*Working title. Workshop Computer card: a CV scene recorder and player that uses a Novation Launchpad X as its control surface. It was designed to drive the Lumatic Visual Devices Rorschach video synth, but it works with any CV-controlled gear.*

> Status: **design only, no firmware yet.** Pick a release number when the folder is ready for a PR.

---

## 1. The idea in one paragraph

You patch four CVs and up to two gates into the Computer and record them into **scenes**. Each of the Launchpad's 64 pads holds one scene: a short loop of **4 CV lanes and 2 gate lanes**. Pressing a pad launches its scene, quantised to an external or internal clock. While a scene plays, the Computer's three knobs bend it live: speed, depth, loop window and more. Any lane in any scene can also be set to something other than a recording: a step sequence, an LFO, random, or a fixed value. You set this up on the Launchpad grid. The three-position switch picks the mode: **Up = Record, Middle = Play, Down = Save to flash.**

---

## 2. Hardware requirements and constraints

| Item | Note |
|---|---|
| Computer hardware | **Rev 1.1 or later is required** for USB host mode (`USBPowerState() == DFP`). Nothing else can be plugged into the Computer's USB port. |
| Launchpad X | It is a class-compliant USB MIDI device, so the card runs TinyUSB host plus the `usb_midi_host` driver, as in `26_clockwork` and `EightMU.h`. |
| USB power | The Launchpad X is bus-powered and draws noticeably more current at full LED brightness. **Risk to test early:** the card should set the Launchpad's LED brightness low with its config SysEx (`F0 00 20 29 02 0C 08 <0-127> F7`). If the pads brown out, use a powered USB hub. Hubs are supported (`CFG_TUH_HUB 1`). |
| Rorschach CV inputs | Retailer listings give the CV inputs as **0–5 V, clipped above that**. Its random section also has gate inputs. Confirm both against the Lumatic manual. The default output range in this design is therefore 0–5 V. |
| Flash | Assume a 2 MB card. Scene data goes in the top 512 KB of flash (see §9). A 16 MB card (`FlashSizeBytes()`) could hold far more, which is a v2 idea. |

---

## 3. Jacks

### Inputs

| Jack | Record mode | Play mode |
|---|---|---|
| Audio In 1 | CV lane **A** source | Not used (or **Thru** source, §6) |
| Audio In 2 | CV lane **B** source | Not used (or Thru) |
| CV In 1 | CV lane **C** source | Not used (or Thru) |
| CV In 2 | CV lane **D** source | Not used (or Thru) |
| Pulse In 1 | Gate lane **G1** source | **Reset / Next scene / Random scene** trigger (a setting) |
| Pulse In 2 | **Clock in**. If the setting "P2 = Gate" is on, it is the G2 source instead (see the trade-off below) | **Clock in** |

The normalisation probe is on. With nothing patched into Pulse In 2, the card runs on its **internal clock**. Unpatched CV inputs record as 0 V.

**Trade-off to note:** there are only two pulse inputs, but we want two recorded gates plus a clock. The default gives the clock priority. G2 is then recorded **from the Launchpad**: in Record mode, pressing the armed scene's pad, or the G2 lane button, writes gate highs. Turning on "P2 = Gate" records G2 from the jack and makes recording free-running at the internal tempo.

### Outputs

| Jack | Lane | Notes |
|---|---|---|
| CV Out 1 | **A** | PWM. Uses `CVOutMillivolts` for calibrated voltages. |
| CV Out 2 | **B** | Same as CV Out 1 |
| Audio Out 1 | **C** | DC-coupled, fast. Not calibrated: scale is about ±2048 ≈ ±6 V. **Measure this** and store a per-output trim. |
| Audio Out 2 | **D** | Same as Audio Out 1 |
| Pulse Out 1 | **G1** | Gate, or trigger, set per lane |
| Pulse Out 2 | **G2** | Same as Pulse Out 1 |

Suggested Rorschach patch: A→H position, B→V position, C→width, D→height, G1/G2→random-section gates. Audio Outs C and D are the faster outputs, so put the parameters that need snappy movement on them.

### LEDs on the Computer

The six LEDs mirror the six lanes: brightness shows the CV level, on/off shows the gate. In Record mode the armed lanes blink. During a save the LEDs run a progress chase.

---

## 4. The switch

The Computer's switch has two latching positions (up, middle) and a **momentary** down position, so "push down to save" fits it well.

| Position | Mode | What happens |
|---|---|---|
| **Up** | **Record** | Outputs monitor the inputs (Thru), so you can see the Rorschach respond while you play. Pressing a pad arms that scene. See §7. |
| **Middle** | **Play** | Normal performance. Pads launch scenes and the knobs act as playback macros (§8). |
| **Down** (momentary) | **Save** | A press writes all scenes and settings to flash. Playback keeps running (§9). The Launchpad logo LED and the Computer LEDs show progress, then flash green for OK or red for an error. |

Extra combinations:
- **Hold Down at power-on for 3 s:** factory reset. The Launchpad goes red and asks for a confirming pad press.
- **Down + a pad:** clear that scene. This needs two hands, which makes it deliberate.

---

## 5. Data model

```
Global
 ├─ clock: source (int/ext), ext PPQN, internal BPM, swing
 ├─ launch quantise, record resolution, Pulse In roles
 ├─ output config ×6: range (min/max mV), trim, gate/trig
 └─ Scene[64]
     ├─ length (ticks), loop/one-shot, direction, speed ratio
     ├─ follow action (stay / next / prev / random / jump to N) after K loops
     ├─ glide-in time (crossfade from the previous scene, CV lanes only)
     ├─ colour
     └─ Lane[6]  (A B C D = CV, G1 G2 = gate)
         ├─ mode: OFF | REC | SEQ | LFO | RANDOM | HOLD | THRU
         ├─ common: depth, offset, slew, mute
         └─ mode params (see §6)
```

**Time is stored musically, not in seconds.** A recording is a list of samples on a grid of clock ticks (default 48 PPQN, §10). When the tempo changes, playback stretches with it and stays locked to the clock. That is what "clock syncable" means here: a 2-bar recording is always 2 bars long.

---

## 6. Lane modes

Every lane of every scene has its own mode. Lanes in one scene can mix modes, for example A = recording, B = LFO, C = sequence, D = hold, G1 = recording, G2 = gate sequence.

| Mode | CV lane behaviour | Gate lane behaviour |
|---|---|---|
| **REC** | Plays back the recorded lane, with linear interpolation between ticks and an optional slew | Plays back the recorded gate edges |
| **SEQ** | Step sequencer: 1–32 steps at a clock division, a 0–100 % value per step mapped to the output range, and an optional glide per step | 64-step on/off pattern, set as gate or trigger, with probability per step (v2) |
| **LFO** | Shape (sine, triangle, saw up, saw down, square, S&H, smooth random, exponential ramp), rate as a clock division (1/16 to 8 bars) or free Hz, depth, offset, phase | Clock divider/multiplier: a pulse every N ticks, with a pulse-width setting |
| **RANDOM** | S&H or smooth random, clocked at a division, with a range | Random gates at a density setting |
| **HOLD** | A fixed voltage, set with a knob | Constantly high or low |
| **THRU** | Passes the matching input live, with depth, offset and slew. Useful for live control over a scene. | Passes the pulse input |
| **OFF** | Outputs the lane's rest value (0 V by default) | Low |

The common settings (depth, offset, slew, mute) apply after the mode. All values are kept in **output millivolts**, so the same scene gives the same voltages whichever output range is set.

---

## 7. Record mode (switch Up)

### 7.1 Flow
1. Flip the switch to **Up**. The outputs now follow the inputs. Pads dim, except scenes that hold data.
2. **Arm the lanes** with the right-hand column (§11). By default all 6 lanes are armed. Lanes you don't arm keep their existing content, so you can build a scene up one lane at a time.
3. **Press a pad.** It flashes red, which means armed and waiting.
4. Recording starts when the **start condition** is met:
   - *Immediate*
   - *Next beat* or *Next bar* (default when clocked). The pad flashes in time as a count-in.
   - *On first gate in on Pulse In 1*
5. Recording stops when:
   - you press the pad again (the length is rounded to the nearest beat or bar when clocked), or
   - the preset **length** is reached, or
   - you flip the switch back to Middle.
6. The scene starts playing straight away, so you hear and see the loop.

Recording a lane sets its mode to **REC** automatically.

### 7.2 Knobs in Record mode

| Knob | Function |
|---|---|
| **Main** | Record length: Free, 1, 2, 4, 8, 16 bars. The ring of pads on the Launchpad shows the value while you turn. |
| **X** | Start condition: Immediate, Next beat, Next bar, On gate |
| **Y** | **Overdub amount.** Fully counter-clockwise replaces the old take. Turning clockwise mixes more of the old take with the new input, like a looper's feedback control. |

### 7.3 Anti-aliasing and resolution
Each tick stores the **average** of the input over that tick, not one sample, which acts as a box filter. Gates are stored as edge events with tick positions, so short pulses are never lost to the tick grid.

---

## 8. Play mode (switch Middle)

### 8.1 Launching
- **Press a pad:** queue that scene. It launches at the next **launch quantise** point: Immediate, Beat, Bar, 2 bars, or End of current scene. A queued pad flashes and the playing pad pulses.
- **Glide:** if the scene has a glide-in time, its CV lanes crossfade from the previous scene's values over that time, which suits video work. Gates switch at once.
- **Follow actions** chain scenes into a song: after K loops go to next, previous, random, or a fixed scene.
- **Pad pressure (polyphonic aftertouch):** pressing harder on the playing pad pushes *Depth* above its knob value, as a live "intensity" control. On/off in settings.
- **Velocity:** optionally sets the launch depth.
- **Pulse In 1:** Reset to bar 1 (default), Next scene, or Random scene. Set in Settings.

### 8.2 Knobs in Play mode — playback macros
These are *performance* controls: they change what you hear now, not what is stored. To store the current values into the scene, press Shift + Session (§11).

| Knob | Function | Detail |
|---|---|---|
| **Main** | **Speed** | When clocked, it steps through ratios ÷4, ÷3, ÷2, ×⅔, **×1 (noon)**, ×1.5, ×2, ×3, ×4, so the scene stays in sync. On the internal clock with "free speed" set, it is continuous from 0.25× to 4×. Fully counter-clockwise flips to **reverse** at ×1. |
| **X** | **Depth** | Scales each CV lane around its offset. 0 = flat, noon = 100 %, fully clockwise = 200 %, with the result clipped to the output range. Gate lanes: the gate probability goes from 0 to 100 %. |
| **Y** | **Loop window** | Shrinks the loop to a slice: 1, ½, ¼, ⅛, 1/16 of the scene, a beat-repeat or stutter. The slice start is set by **Shift + Y**. |

**Shift layer** (hold *Capture MIDI*):

| Knob | Function |
|---|---|
| **Main** | **Slew**, applied to all CV lanes. Turns stepped sequences into smooth moves. |
| **X** | **Offset**: shifts all CV lanes by up to ±2.5 V |
| **Y** | **Slice start**, which scrubs where the loop window sits |

**Per-lane targeting:** hold one or more **lane buttons** (right-hand column) while turning a knob, and the change applies only to those lanes. For example, hold A and turn X to exaggerate only horizontal position.

**Pickup / soft takeover:** when you change targets or a value is recalled, a knob does nothing until it passes the current value. This stops values jumping.

---

## 9. Save to flash (switch Down)

### 9.1 What gets saved
All 64 scenes, the sample pool, and the global settings. Performance macros are not saved unless you commit them first with Shift + Session.

### 9.2 Flash layout (2 MB card)

```
0x000000 ─ firmware (copy_to_ram binary; code runs from RAM)
   ...
0x180000 ─ Slot A  (256 KB): header sector + scene table + pool image
0x1C0000 ─ Slot B  (256 KB): same
0x200000 ─ end
```

- **Two slots, used alternately (A/B):** each save writes the slot that is *not* current and then updates a sequence number. If the power fails mid-save, the last good save survives.
- The header holds a magic number, format version, sequence number, a **CRC32** of the slot and the pool size. At boot the card loads the valid slot with the higher sequence number. If neither slot is valid, it starts with empty scenes and default settings.
- Only sectors that changed are written. A hash per 4 KB sector, compared with the previous slot, avoids needless erases.

### 9.3 Saving while playing
This follows the method of `26_clockwork`: build as `copy_to_ram`, so **core 0 never touches XIP flash**. Core 0 keeps running `ProcessSample` while **core 1** erases and programs **one 4 KB sector at a time**, with its own interrupts disabled for each sector (about 45 ms per erase). USB is serviced between sectors, so the Launchpad stays responsive. A full 256 KB save takes about 3 s, and the outputs never glitch.

The catch: `copy_to_ram` puts the code in RAM, which shrinks the RAM pool. See §10.

---

## 10. Memory budget (RP2040, 264 KB SRAM)

| Use | Estimate |
|---|---|
| Firmware code and data (copy_to_ram, ComputerCard, TinyUSB host, app) | about 90–110 KB (**measure with `--print-memory-usage`**) |
| Stacks, TinyUSB buffers, LED state, queues | about 16 KB |
| Scene/lane parameter tables (64 × 6 lanes) | about 8 KB |
| **Recording pool** | **about 128 KB** (whatever is left over) |

**Storage format:** CV lanes are packed at 12 bits (2 samples in 3 bytes), stored **per lane**, so lanes that aren't recorded cost nothing. Gates are edge lists, 2 bytes per edge.

**Record resolution** (global setting):

| Resolution | Ticks per bar | 1 bar of 4 CV lanes | Pool capacity (128 KB) |
|---|---|---|---|
| 24 PPQN (coarse) | 96 | 576 B | about 220 bars |
| **48 PPQN (default)** | 192 | 1.15 KB | **about 110 bars** |
| 96 PPQN (fine) | 384 | 2.3 KB | about 55 bars |

At 120 BPM, 48 PPQN is about 10 ms per tick. With interpolation and slew that is smooth for hand gestures and LFOs, which covers most video modulation. The pool uses a simple block allocator (256-byte blocks) and compacts when a scene is cleared. The Launchpad shows "pool nearly full" by turning the logo LED amber.

The 2 MB flash has room for 2 × 256 KB slots, which is enough for the 128 KB pool plus headroom.

---

## 11. Launchpad X layout

The card puts the Launchpad into **Programmer mode** when it connects (SysEx `F0 00 20 29 02 0C 0E 01 F7`). In Programmer mode:
- Grid pads send notes **11–88** (row × 10 + column, with row 1 at the bottom).
- The right-hand column sends CC **89, 79, …, 19** (top to bottom).
- The top row sends CC **91–98**: ▲ ▼ ◀ ▶ Session Note Custom CaptureMIDI.
- LEDs take a note-on (velocity = palette colour; channel 1 static, 2 flashing, 3 pulsing) or RGB SysEx.

> Verify against the *Launchpad X Programmer's Reference Manual*: which of the two USB MIDI interfaces (DAW / MIDI) takes the mode SysEx and LED messages, and the exact RGB SysEx bytes. The driver should listen on both cables.

### 11.1 Fixed controls

```
 [▲ Tap] [▼ Restart] [◀ Prev] [▶ Next] [Session] [Note] [Custom] [Capture=SHIFT]
 ┌────────────────────────────────────────────┐ [ A  ]
 │                                            │ [ B  ]
 │                                            │ [ C  ]
 │            8 × 8 grid (view-dependent)     │ [ D  ]
 │                                            │ [ G1 ]
 │                                            │ [ G2 ]
 │                                            │ [STOP]
 │                                            │ [UNDO]
 └────────────────────────────────────────────┘
```

| Button | Plain press | With Shift |
|---|---|---|
| ▲ | Tap tempo (internal clock) | Nudge tempo + |
| ▼ | Restart the current scene from bar 1 | Nudge tempo − |
| ◀ / ▶ | Previous / next scene (in edit views: previous / next page or step bank) | Previous / next lane in Lane Edit |
| **Session** | **Scenes view** | **Commit** the current macro values into the scene |
| **Note** | **Lane Edit view** for the selected scene | Copy the lane |
| **Custom** | **Settings view** | Paste the lane |
| **Capture MIDI** | **Shift** (hold) | — |
| **A … G2** | Play: mute while held, or latch on double-tap. Record: arm toggle. Hold one to target the knobs at that lane. In Lane Edit: select which lane you're editing. | Solo |
| **STOP** | Stop all (outputs go to rest values, gates low) | Clear the selected scene (asks for confirmation) |
| **UNDO** | Undo the last recording or overdub. One level, using a pool snapshot of the affected lanes. | Redo |

Scene copy: hold Shift, press the source pad, then the target pad.

### 11.2 Scenes view (Session)
The 64 pads are 64 scenes.
- Empty scene: off. Scene with content: dim, in the scene's colour. Playing: bright, pulsing on the beat. Queued: flashing. Recording: red. Armed: flashing red.
- The colour shows what the scene holds: blue = all REC lanes, green = contains SEQ, purple = contains LFO, white = mixed. You can override this in scene settings.
- If the Launchpad is sent MIDI clock (0xF8), its built-in flash and pulse modes lock to tempo for free. The card sends clock to the Launchpad at 24 PPQN.

### 11.3 Lane Edit view (Note)
This edits **one lane of the selected scene**. Pick the lane with the right-hand column; that lane's button lights up. The layout follows one rule throughout: **each row is a parameter, and each column is one of 8 values.** For a fine value, hold the pad and turn **Knob X**.

**Top row (row 8) = lane mode:** `OFF · REC · SEQ · LFO · RND · HOLD · THRU · (spare)`. Rows 1–7 then change with the mode:

*REC lane:*
| Row | Parameter | 8 choices |
|---|---|---|
| 7 | Direction | Forward, Reverse, Ping-pong, Random slice, … |
| 6 | Depth | 0 %, 25 %, 50 %, 75 %, 100 %, 125 %, 150 %, 200 % |
| 5 | Offset | −2.5 V … +2.5 V |
| 4 | Slew | 0 … max |
| 3 | Speed ratio (this lane only) | ÷4 … ×4, so lanes can run polymetrically |
| 2 | Loop/one-shot, invert | Toggles |
| 1 | Re-record shortcut | Press to arm this lane only |

*SEQ lane (CV):* the 8 × 7 area is a **bar graph**. Each column is a step, and pressing row *n* sets the step's height to *n*/7 of the output range. Hold a step and turn X to set an exact value. ◀/▶ move between step pages (up to 32 steps). Shift + a step sets its glide.

*SEQ lane (gate):* the whole 8 × 8 grid is a **64-step on/off pattern**. The pattern length is set by holding Shift and pressing the last step.

*LFO lane:* rows for Shape, Rate (a clock division, or Free; turn X for Hz), Depth, Offset, Phase, Sync mode (Free, Retrigger on scene launch, Retrigger every bar).

*RND / HOLD / THRU:* use the same row-per-parameter pattern with fewer rows.

### 11.4 Settings view (Custom)
| Row | Setting | Choices |
|---|---|---|
| 8 | Clock source | Auto (ext if patched), Internal, External |
| 7 | Ext clock PPQN | 1, 2, 4 (default, 16ths), 8, 24, 48 |
| 6 | Launch quantise | Immediate, ¼, ½, 1 bar, 2 bars, 4 bars, End of scene |
| 5 | Record resolution | 24, 48, 96 PPQN |
| 4 | Pulse In 1 (Play) / Pulse In 2 role | Reset, Next, Random / P2 = Clock or Gate |
| 3 | Output ranges A–D | 0–5 V (Rorschach default), 0–8 V, ±5 V, 0–10 V… (one pad per output, cycle by pressing) |
| 2 | Gate outputs | Gate, or 10 ms trigger, per output |
| 1 | Launchpad brightness, pressure on/off, factory reset | |

---

## 12. Clock engine

- **External:** the card measures the period between Pulse In 2 rising edges and smooths it (a median of the last 3 periods, then a one-pole filter). It interpolates to the internal tick rate (48/96 PPQN) at 48 kHz using a phase accumulator. Each real clock edge **re-aligns the phase**, so drift never builds up.
- **Clock stopped:** if no edge arrives for 2 × the last period, playback freezes and holds its values. This is a setting; the other choice is to fall back to the internal clock.
- **Internal:** 30–300 BPM, set by tap tempo, by Shift + ▲/▼, or in Settings.
- **Reset:** Pulse In 1 (when set to Reset) or ▼ realigns everything to bar 1.
- **MIDI clock out** to the Launchpad, for synced LED animations. A possible v2 addition: USB MIDI clock in from a hub, as a third clock source.

---

## 13. Software architecture

```
 Core 0 (48 kHz ProcessSample, RAM only)        Core 1 (main loop)
 ───────────────────────────────────────        ─────────────────────────────
 read inputs / switch / knobs                     tuh_task()  (USB MIDI host)
 clock engine (tick phase)                        Launchpad: decode pads/buttons
 every tick: record → pool                        UI state machine (views, shift)
 every 8 samples: lane engines → output stage     LED renderer (diff → SysEx, ≤30 fps)
 output stage: depth/offset/slew/clamp/range      flash save (sector by sector)
 write CV/audio/pulse outs, Computer LEDs         pool allocator / compaction / undo
            ▲                       │
            └── lock-free SPSC queues ──┘
     UI → audio: commands (launch, arm, set param, mute…)
     audio → UI: events (tick, bar, scene started, record done, levels)
```

- The lane engines run at **6 kHz** (every 8 samples), which leaves plenty of CPU. The output stage interpolates per sample for smooth CV on the Audio Outs.
- Core 1 makes all changes to the data model and sends them to core 0 as commands. Core 0 never allocates memory and only writes into pool blocks that core 1 has already reserved.
- USB MIDI host code: reuse `usb_midi_host.c` and `tusb_config.h` from `26_clockwork`, or build on `EightMU.h` with `EIGHTMU_NOUSBDRIVER` as a pattern for the Launchpad wrapper class.
- Suggested source files: `main.cpp`, `Launchpad.h/.cpp` (protocol, LED buffer), `Clock.h`, `Scene.h` (data model), `LaneEngines.h`, `Pool.h`, `Storage.h/.cpp`, `UI.cpp`.

---

## 14. Build plan (milestones)

1. **Hello Launchpad.** ComputerCard + USB host on core 1; enter Programmer mode; the grid echoes presses as colours; the Computer LEDs show pad presses. *Check USB power with all 81 LEDs lit.*
2. **Clock + test playback.** Internal and external clock, launch quantise, hard-coded LFO scenes on all 4 CV outs and 2 gates. Measure the Audio Out voltage scale.
3. **Recording.** Pool allocator, tick averaging, gate edges, record start/stop/length, lane arming, overdub.
4. **Persistence.** A/B slots, CRC, save while playing, factory reset.
5. **Play macros.** Speed, depth, loop window, shift layer, per-lane targeting, pickup.
6. **Lane modes.** SEQ, LFO, RND, HOLD, THRU, plus the Lane Edit view.
7. **Settings view,** output ranges, Pulse In roles.
8. **Polish.** Glide, follow actions, pressure, undo, MIDI clock to the Launchpad, README, `info.yaml`, leaflet.

---

## 15. Open questions

1. **Clock vs. second recorded gate.** The default gives Pulse In 2 to the clock and records G2 from the Launchpad. Is that right for how you play?
2. **64 short scenes, or fewer longer ones?** The pool gives about 110 bars at 48 PPQN in total. An alternative is 8 banks of 8 scenes, with the lower rows of the grid used for live controls.
3. **Output range:** is 0–5 V right for every Rorschach input you'll patch?
4. **Hardware:** do you have a Rev 1.1 Computer? It is needed for USB host.
5. **Clock source:** what will clock the system? A Workshop System clock or divider, or another card? This decides the default external PPQN.
