# Butter Knife

A Launchpad-driven sequencer for the Workshop Computer that plays a MIDI synth over **TRS MIDI**. It was written for the **Sebsongs Modular Bread & Butter** but works with any synth that takes TRS Type A MIDI.

Plug a Novation **Launchpad X** (or Launchpad Mini MK3) into the Computer's USB-C port. The Launchpad gives you four modes:

| Mode | Launchpad button | What it does |
|------|------------------|--------------|
| **SEQ** | Session (cyan) | Melodic step sequencer, polyphonic, up to 32 steps |
| **LIVE** | Note (green) | Play notes on a keyboard; they're sent straight away |
| **LIVE-Q** | Custom (yellow) | The same keyboard, but each note waits for the next 16th-note step |
| **DRUM** | Capture MIDI (orange) | 16-lane drum step sequencer with accents, mutes and playable pads |

Every step can have **Elektron-style parameter locks**: trig condition (probability, loop ratios like 1:4, Fill, First, PRE), velocity, note length, micro-timing and retrig (chance, number of hits, rate). A **MIX** page sends the Bread & Butter's other MIDI messages: volume, pan, expression, reverb, bend range, tuning, master volume, hold and sostenuto.

There are **16 patterns**, which can be chained into a **song** of up to 32 entries, and the whole project can be **saved to flash** and is reloaded at power-up.

**MIDI files** can be loaded from a computer with the web editor (`editor.html`) and played by the synth voice (and drums) alongside the patterns, in time with the card's clock. The editor also **backs up and restores** everything on the card.

Melodic notes go out on **MIDI channel 1** and drums on **channel 10**.

> **Status: beta.** It builds and its sequencer logic has been tested on a desktop computer with simulated input, and the core features have been confirmed on a real Launchpad X and Bread & Butter. MIDI files, link mode and the web editor are new and not yet tried on hardware. Please report what works and what doesn't.

---

## Wiring the TRS MIDI output

The Computer's jacks are all mono, so one MIDI output takes **two** of them, joined into a TRS plug with a **3.5 mm stereo (TRS) male → 2 × mono (TS) male** cable or adapter:

| TRS plug | MIDI role (Type A) | Computer jack |
|----------|--------------------|---------------|
| Tip | Current sink (data) | **Pulse Out 1** |
| Ring | Current source | **CV Out 1** (held at +5 V) |
| Sleeve | Ground | both sleeves |

Plug the TRS end into the Bread & Butter's MIDI input. If your synth uses **Type B** TRS MIDI, swap tip and ring.

How it works: Pulse Out 1 is driven by the RP2040's hardware UART at 31,250 baud. The pin is inverted because the pulse output stage inverts. CV Out 1 stays at a steady +5 V and supplies the loop current through its 1 kΩ output resistor, about 3 mA into a typical opto-isolated MIDI input.

## Powering the Launchpad

The Computer's USB-C port has a power budget of about **150 mA**. A Launchpad with bright LEDs can draw more than that, so a **powered USB hub** between the Computer and the Launchpad is recommended. Hubs are supported.

### If the Launchpad shows its own layout

Butter Knife switches the Launchpad into Programmer mode when it connects. If both power up together, the Launchpad can still be booting, so the card repeats the switch several times over the first 8 seconds and then checks the Launchpad's mode every 2 seconds. If the Launchpad still shows its own layout (for example, Note lit green):

- Check the **middle-right LED** on the Computer. If it's off, the Launchpad hasn't connected over USB at all. Try a powered hub, or plug the Launchpad in after the Computer has started.
- Unplug and replug the Launchpad's USB cable, or reload the card.

---

## Panel

| Control / jack | Function |
|----------------|----------|
| **Main knob** | Tempo, 40–200 BPM (ignored while an external clock is patched) |
| **X knob** | Gate length of sequenced melodic notes (5–95% of a step) |
| **Y knob** | Velocity of normal (non-accented) drum hits |
| **Switch up** | Start |
| **Switch middle** | Stop (when moved from up) |
| **Switch down** (momentary) | Back to step 1 |
| **Pulse In 1** | External clock, one pulse per 16th note. Takes over from the internal clock while pulses keep coming, and hands back 2 s after they stop |
| **Pulse In 2** | Reset: the next step is step 1 |
| **Pulse Out 1** | **MIDI out, TRS tip** |
| **CV Out 1** | **MIDI +5 V source, TRS ring** |
| **Pulse Out 2** | 16th-note clock out while playing |
| **CV Out 2** | 1V/oct pitch of the latest melodic note |
| **Audio Out 1** | Gate (+5 V) while any melodic note is sounding |
| **Audio Out 2** | Trigger when the kick (drum lane 1) plays |

**Computer LEDs:** top left = step flash, top right = playing, middle left = record armed, middle right = Launchpad connected (in link mode: editor connected), bottom left = external clock, bottom right = MIDI activity.

---

## Launchpad layout

### Buttons (all modes)

```
 [Up][Down][Left][Right] [SEQ][LIVE][LIVE-Q][DRUM]  (logo flashes on the beat)
 ┌────────────────────────┐
 │                        │ [Play/Stop]
 │                        │ [Record]
 │        8 × 8           │ [Clear]
 │        grid            │ [Sound]
 │                        │ [Pattern]
 │                        │ [Scale]
 │                        │ [Fill]
 │                        │ [Mix]
 └────────────────────────┘
```

- **Play/Stop** starts from step 1, or stops.
- **Record** arms recording. While armed and playing, notes from LIVE, LIVE-Q and the drum pads are written into the pattern, snapped to the nearest step.
- **Clear**: tap to clear the melodic pattern (in SEQ / LIVE / LIVE-Q) or the selected drum lane (in DRUM). **Hold Clear and press a pad** to clear only that step (SEQ) or that lane (drum pads).
- **Sound / Pattern / Scale** open settings pages over the grid. Press the same button again, or any mode button, to go back.
- **Fill** (hold): while held, steps with the FILL condition play and steps with !FILL don't.
- **Mix** opens the MIX page (see below). The Panic button is on that page.

### SEQ: melodic step sequencer

- Columns are steps and rows are scale notes, low at the bottom. Press a pad to add a note; tap a lit pad to remove it. A step can hold several notes, so it can play chords.
- **Hold** a note pad to edit the step's parameter locks (see below). The locks apply to every note in that step. Steps with locks are purple.
- **Left / Right** move through the four pages of 8 steps. **Up / Down** move by an octave.
- Root-note rows are lit dim blue so you can keep your place. The playhead is white.
- While stopped, adding a note plays it so you can hear it.

### LIVE and LIVE-Q: keyboard

- Laid out in fourths: each pad to the right is one semitone higher, and each row up is five semitones higher, like a bass or guitar.
- Root notes are blue, other scale notes are dim white, and notes outside the scale are dark. Notes that are sounding light up green (LIVE) or yellow (LIVE-Q).
- **Up / Down** move by an octave.
- **LIVE-Q** holds each note until the next 16th-note step and releases it on a later step. The clock keeps running while stopped, so LIVE-Q stays in time even when the sequencer isn't playing.

### DRUM

```
 rows 8–7   steps 1–16 of the selected lane   (orange = hit, white = playhead)
 rows 6–5   accents for those steps            (red = accent, played at velocity 127)
 rows 4–1   ┌ 4×4 drum pads ┐ ┌ 4×4 mutes ┐
            │ play + select │ │ red=muted │
```

Drum pad lanes (General MIDI notes), bottom row first:

| | col 1 | col 2 | col 3 | col 4 |
|---|---|---|---|---|
| row 1 | Kick 36 | Snare 38 | Closed hat 42 | Open hat 46 |
| row 2 | Clap 39 | Rim 37 | Low tom 41 | Mid tom 45 |
| row 3 | Hi-mid tom 48 | High tom 50 | Crash 49 | Ride 51 |
| row 4 | Pedal hat 44 | Cowbell 56 | Tambourine 54 | Maracas 70 |

- Press a drum pad to play it and select its lane. The step and accent rows then show that lane.
- **Hold a drum pad and press Up / Down** to change the note (sound) that pad and its lane play, one MIDI note at a time. Each new note plays as you step through so you can hear it. The pattern keeps its steps.
- **Hold a step pad** (rows 8–7) to edit that step's parameter locks. Each lane's steps have their own locks. Steps with locks are pink.
- **Left / Right** switch between steps 1–16 and 17–32 when the pattern is longer than 16 steps.
- While recording, a pad hit at velocity 110 or more is recorded as an accent.

Which of these sounds exist depends on the Bread & Butter's drum kit. The notes follow the General MIDI drum map.

### Parameter locks

Hold any step pad, in SEQ or DRUM, and the **lock editor** appears over the other half of the grid. Its top row is eight tabs; the three rows below hold that tab's values, with the current value lit white:

| Tab | Parameter | Values (left → right, row by row) |
|---|---|---|
| 1 purple | **Condition** | row 1: **100%** (default), 88, 75, 63, 50, 38, 25, 13% · row 2: **1:2, 2:2, 1:3, 2:3, 3:3, 1:4, 2:4, 3:4** · row 3: **4:4, 1:8, FILL, !FILL, 1ST, !1ST, PRE, !PRE** |
| 2 green | **Velocity** | first pad (grey) = default, then 23 levels from 6 up to 127 |
| 3 yellow | **Length** | default (grey), then 1/8, 1/4, 3/8, 1/2, 5/8, 3/4, 7/8, 1, 1¼, 1½, 1¾, 2, 2½, 3, 4, 5, 6, 8, 12, 16, 24, 32, 48 steps |
| 4 cyan | **Micro-timing** | 23 positions: 11 early (cyan), **on the step** (blue, default), 11 late (orange). Each is 1/24 of a step, so up to almost half a step either way |
| 5 orange | **Retrig chance** | off (grey, default), then 23 chances from about 4% up to 100% |
| 6 pink | **Retrig hits** | total hits: 2, 3, **4** (default) … 25 |
| 7 magenta | **Retrig rate** | 1/1, 1/2, 1/3, 1/4, 1/5, 1/6, 1/8, 1/10, 1/12, 1/16, 1/20, 1/24, **1/32** (default), 1/40, 1/48, 1/64, 1/80 notes |
| 8 red | **Clear** | press to reset all of the held step's locks |

- **Choosing values:** press a tab, then a value, while still holding the step. **Up / Down** also step the current tab's value one at a time. The editor remembers the last tab you used.
- **Releasing:** the step keeps its locks. A quick tap on a lit step still removes it, but once you've changed a lock while holding it, release keeps it.
- **Defaults:** a step with no locks uses the normal settings. Velocity is the drum Y knob (or 127 for an accent), or the recorded velocity in SEQ. Length is the X knob in SEQ, or a short hit for drums.

**How the locks behave**

- **Velocity** overrides the accent and the Y knob for that step.
- **Length** can be longer than a step. A long melodic note keeps sounding under the following steps, and is cut short only if the same note is played again.
- **Micro-timing:** late trigs are delayed after the step, and early ones play before it (the sequencer looks one step ahead). On the very first step after Play, an early trig plays straight away.
- **Retrig:** when the trig plays, the retrig chance is rolled once. If it passes, the trig repeats for the chosen number of hits at the chosen rate, all at the same velocity. Each repeat is cut off just before the next. The rate follows the tempo and the external clock. With a chance of 100%, the step always retriggers.

**Conditions**

- **Probability**: the step plays with that chance each time it comes round.
- **A:B**: plays on loop A of every B loops. For example, 1:4 plays on the first of every four times through the pattern and 4:4 on the fourth. The loop count starts at the first loop when you press Play, or after a reset.
- **FILL / !FILL**: plays only while the **Fill** button is held / only while it isn't.
- **1ST / !1ST**: plays only on the first loop after Play / on every loop except the first.
- **PRE / !PRE**: plays if the previous conditional step on the same lane (or the melodic track) played / didn't play. A PRE step doesn't change that result itself, as on Elektron machines.

### MIX page (Mix button)

The other MIDI messages from the Bread & Butter's implementation:

```
 row 8:  [Ch 1/10] [Hold] [Sostenuto] [PANIC] [Reset ctrls]
 rows 7-1:  eight faders, 7 positions each
           Vol  Pan  Expr  Rev  Decay  Bend  Tune  Master
```

| Column | Message | Channel |
|---|---|---|
| Vol | CC 7 channel volume | selected |
| Pan | CC 10 pan (middle = centre) | selected |
| Expr | CC 11 expression | selected |
| Rev | CC 91 reverb send level | selected |
| Decay | CC 12 effect control 1: global reverb decay | channel 1 |
| Bend | RPN 0 pitch-bend range: 0, 1, 2, 4, 7, 12, 24 semitones | selected |
| Tune | RPN 2 coarse tune: −12, −7, −5, 0, +5, +7, +12 semitones (middle = 0) | selected |
| Master | SysEx device control 0x01: master volume | all |

- **Top-left pad** switches the page between the melodic channel 1 (cyan) and the drum channel 10 (orange). The faders, Hold and Sostenuto then show and control that channel.
- **Hold** (CC 64) and **Sostenuto** (CC 66) are on/off switches.
- **PANIC** sends all-notes-off (CC 123) and all-sound-off (CC 120) on both channels, then re-sends the bank and program settings.
- **Reset ctrls** sends reset-all-controllers (CC 121) on the selected channel.
- **Left / Right** fine-tune the last fader you touched: CCs by ±4, bend and tune by ±1 semitone (tune range ±24).
- Nothing is sent until you touch a control, so the synth keeps its own settings at power-up. The page starts at General MIDI defaults (volume 100, pan centre, expression 127, reverb 40, bend 2).

### Settings pages

- **Sound**: 64 program numbers per page; **Left / Right** switch between programs 1–64 and 65–128. Rows are coloured by General MIDI instrument family. Pressing a pad sends a Program Change and plays a test note. In DRUM mode this picks the drum program (channel 10); in the other modes it picks the melodic program (channel 1).
- **Pattern**: patterns, length, song switches and save (see below).
- **Scale**: the top row picks Major, Minor, Dorian, Mixolydian, Harmonic minor, Major pentatonic, Minor pentatonic or Chromatic. The bottom two rows are a one-octave piano for choosing the root note.

### Pattern page (Pattern button)

```
 row 8   [ 1][ 2][ 3][ 4][ 5][ 6][ 7][ 8]   patterns
 row 7   [ 9][10][11][12][13][14][15][16]
 row 6   length  1 – 8
 row 5   length  9 – 16
 row 4   length 17 – 24
 row 3   length 25 – 32
 row 2   [Song page][Song on][Loop] . [File 1][File 2][File 3][File 4]
 row 1   [Save][Reload] . [result] . . . [File loop]
```

- **Patterns**: white = the one playing / being edited, blue = has notes, dim = empty, flashing green = queued.
  - **Stopped:** pressing a pattern switches to it straight away.
  - **Playing:** it's queued and starts when the current pattern reaches its end, Elektron-style. Choosing a pattern by hand turns song mode off.
  - **Copy:** hold a pattern and tap another to copy the first onto the second.
  - **Clear:** hold **Clear** and tap a pattern to empty it.
- Each pattern has its **own length** (rows 6–3), melodic steps, drum steps and parameter locks. The sound, scale, drum-pad notes, mutes and MIX settings are shared by all patterns.
- **Song on** plays the song chain instead of the selected pattern. **Loop** (on by default) repeats the song; with it off, playback stops at the end.
- **Save**: press twice (the first press makes the pad blink). It takes about a second, during which the Launchpad doesn't respond. Afterwards the result pad lights green (saved) or red (failed).
- **File 1–4** (magenta, lit only if the slot holds a file): choose a MIDI file to play along with the patterns; press it again to turn it off. It starts with Play, from the beginning. Chosen while playing, it starts at the start of the current pattern's next loop. It flashes while it's sounding.
- **File loop** (on by default): repeat the file. Off: play it once per Play.
- **Reload**: press twice. Stops playback and goes back to the last save. Red means nothing has been saved yet.
- **At power-up** the last save is loaded automatically, and after the synth's boot pause its sounds and MIX settings are sent to it.

### Song page (Pattern page → Song page)

```
 rows 8–5  the chain: entries 1 – 32
 rows 4–3  patterns 1 – 16
 row 2     repeats 1 – 8 of the selected entry
 row 1     [Insert][Delete][Song on][Loop][Play from here] . . [Back]
```

- **Building a song:** with the flashing green "append" slot selected (after the last entry), tap patterns in rows 4–3 to add them to the end of the chain, one entry each.
- **Editing an entry:** tap an entry to select it (green), then tap a pattern to change it, or a repeats pad to set how many times it plays. **Up / Down** change repeats up to 64. **Left / Right** move the selection.
- **Insert** duplicates the selected entry; **Delete** removes it (or hold **Clear** and tap an entry).
- The entry playing is white. Entries are coloured alternately blue and cyan by pattern so repeats of a pattern are easy to spot.
- **Play from here** turns song mode on and starts (or, if already playing, jumps at the end of the current pattern) from the selected entry.
- **Play/Stop** in song mode always starts from entry 1.
- **Back** (or the Pattern button) returns to the Pattern page / grid.

---

## MIDI files and backups (web editor)

`editor.html` is a single web page with no install: open it in **Chrome or Edge** (double-click it, or drag it into the browser). It talks to the card over USB MIDI.

### Connecting (link mode)

1. Unplug the Launchpad and connect the Computer's **USB-C to your computer**.
2. Power up (or reload) with the Butter Knife card in. The card sees it's connected to a computer and starts in **link mode**: it appears as a USB MIDI device called "Butter Knife" instead of looking for a Launchpad. The middle-right LED lights when the editor has the port open.
   - On an older **Rev 1.0** Computer, which can't tell a computer from a Launchpad, **hold the switch down while powering up**.
3. Press **Connect** in the editor and allow MIDI access ("system exclusive" too) when the browser asks.
4. When you're done, unplug the computer, plug the Launchpad back in and reload the card.

In link mode the card still plays: Play/Stop on the switch or in the editor, patterns, song and the chosen MIDI file all work, with the MIDI going out of the TRS jack as usual.

### Loading a MIDI file

- Choose a `.mid` file. The editor lists its tracks; set each to **Synth (ch 1)**, **Drums (ch 10)** or **Off**. Tracks on MIDI channel 10 default to drums, other tracks with notes to the synth.
- Options: **name** (16 characters), **transpose** the synth tracks, **start at the first bar with notes** (skips a silent lead-in), include **pitch bend and controllers** (sustain, mod wheel, ...), include **program changes** (off by default, because they'd change the synth's sound).
- A piano roll shows the result. Pick a slot (1–4) and press **Send to card**. A slot holds up to 16,380 events, which is plenty for most songs.
- **Timing:** the file plays at the **card's tempo** (Main knob or external clock), not the tempo written in the file, at a resolution of 96 ticks per quarter note (24 per sequencer step). Tempo changes inside the file are ignored. The loop length is rounded up to a whole bar, using the file's time signature.
- **Playing it:** choose the file with File 1–4 on the Pattern page, or **Play with patterns** in the editor.

### Backup and restore

- **Download backup** saves a `.json` file with everything: the 16 patterns, song, sounds, scale, drum notes, mutes, MIX settings and all four MIDI files. It first saves the card's current state to flash, as if you'd pressed Save.
- **Restore backup…** writes a backup back to the card and loads it straight away. Tick **Also restore MIDI files** to replace all four slots as well (slots that were empty in the backup are cleared).
- If a transfer is interrupted, the card is left with "nothing saved" in that area rather than half a project; whatever is in the card's memory keeps playing until you power off.

### Storage

| Flash area | Size | Contents |
|---|---|---|
| top 128 KB | about 70 KB used | the project (Save / Reload / backup) |
| the 512 KB below it | 4 × 128 KB | MIDI file slots 1–4 |

The SysEx protocol is documented at the top of `link.cpp`.

## MIDI sent

- Note On / Note Off. Note Off is sent as Note On with velocity 0 so running status saves bandwidth on the 31,250 baud line.
- Program Change, from the Sound page.
- From a MIDI file: notes, and (if included) controllers, pitch bend and program changes, on channel 1 and/or 10. At the loop point and on Stop, its held notes are released and pitch bend / sustain reset.
- At power-up, after a 1.5 s pause so the synth can boot: bank select 0 + program on channel 1, and bank select `0x78` (drums) + program on channel 10. If a saved project was loaded, the saved MIX settings follow (and the same is sent after a Reload).
- From the MIX page: CC 7, 10, 11, 12, 64, 66, 91, 120, 121, 123, RPN 0 and RPN 2 (CC 101/100/6/38), and master volume SysEx (`F0 7F 7F 04 01 00 vv F7`).

All of these are in the Bread & Butter's MIDI implementation.

## Building

Built with Pico SDK 2.2.0. The Launchpad USB-host driver is based on the one in [33_drumdrum](../33_drumdrum).

```sh
export PICO_SDK_PATH=/path/to/pico-sdk   # 2.2.0
mkdir build && cd build
cmake .. && make
```

Copy `build/butter_knife.uf2` onto the program card.

## Ideas for later

- Parameter locks for MIX-page values (pan, reverb send) per step.
- Use separate MIDI channels for the sequencer and live playing, so a bass line and a lead can have different sounds.
- Several save slots (projects).
- Assign a MIDI file per song entry.
- Transpose MIDI files from the Launchpad.
- Per-song tempo.
- A second MIDI output on Pulse Out 2 + CV Out 2, using a PIO UART.
