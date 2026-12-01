# Butter Knife

A Launchpad-driven sequencer for the Workshop Computer that plays a MIDI synth over **TRS MIDI**. It was written for the **Sebsongs Modular Bread & Butter** but works with any synth that takes TRS Type A MIDI.

Plug a Novation **Launchpad X** (or Launchpad Mini MK3) into the Computer's USB-C port. The Launchpad gives you four modes:

| Mode | Launchpad button | What it does |
|------|------------------|--------------|
| **SEQ** | Session (cyan) | Melodic step sequencer, polyphonic, up to 32 steps |
| **LIVE** | Note (green) | Play notes on a keyboard; they're sent straight away |
| **LIVE-Q** | Custom (yellow) | The same keyboard, but each note waits for the next 16th-note step |
| **DRUM** | Capture MIDI (orange) | 16-lane drum step sequencer with accents, mutes and playable pads |

Melodic notes go out on **MIDI channel 1** and drums on **channel 10**.

> **Status: beta.** It builds and its sequencer logic has been tested on a desktop computer with simulated input, but it hasn't yet been tried with a real Launchpad and Bread & Butter. Please report what works and what doesn't.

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

**Computer LEDs:** top left = step flash, top right = playing, middle left = record armed, middle right = Launchpad connected, bottom left = external clock, bottom right = MIDI activity.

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
 │                        │ [Length]
 │                        │ [Scale]
 │                        │ [ – ]
 │                        │ [Panic]
 └────────────────────────┘
```

- **Play/Stop** starts from step 1, or stops.
- **Record** arms recording. While armed and playing, notes from LIVE, LIVE-Q and the drum pads are written into the pattern, snapped to the nearest step.
- **Clear**: tap to clear the melodic pattern (in SEQ / LIVE / LIVE-Q) or the selected drum lane (in DRUM). **Hold Clear and press a pad** to clear only that step (SEQ) or that lane (drum pads).
- **Sound / Length / Scale** open settings pages over the grid. Press the same button again, or any mode button, to go back.
- **Panic** sends all-notes-off and re-sends the bank and program settings to the synth.

### SEQ: melodic step sequencer

- Columns are steps and rows are scale notes, low at the bottom. Press a pad to add or remove a note. A step can hold several notes, so it can play chords.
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
- **Left / Right** switch between steps 1–16 and 17–32 when the pattern is longer than 16 steps.
- While recording, a pad hit at velocity 110 or more is recorded as an accent.

Which of these sounds exist depends on the Bread & Butter's drum kit. The notes follow the General MIDI drum map.

### Settings pages

- **Sound**: 64 program numbers per page; **Left / Right** switch between programs 1–64 and 65–128. Rows are coloured by General MIDI instrument family. Pressing a pad sends a Program Change and plays a test note. In DRUM mode this picks the drum program (channel 10); in the other modes it picks the melodic program (channel 1).
- **Length**: the top four rows are steps 1–32. Press one to set the pattern length (default 16).
- **Scale**: the top row picks Major, Minor, Dorian, Mixolydian, Harmonic minor, Major pentatonic, Minor pentatonic or Chromatic. The bottom two rows are a one-octave piano for choosing the root note.

---

## MIDI sent

- Note On / Note Off. Note Off is sent as Note On with velocity 0 so running status saves bandwidth on the 31,250 baud line.
- Program Change, from the Sound page.
- At power-up, after a 1.5 s pause so the synth can boot: bank select 0 + program on channel 1, and bank select `0x78` (drums) + program on channel 10.
- CC 123 (all notes off) from the Panic button.

This matches the Bread & Butter's MIDI implementation: 0x80/0x90 notes, 0xC0 program, 0xB0 CC 0x00 bank select (0x78 = drums) and CC 0x7B all notes off.

## Building

Built with Pico SDK 2.2.0. The Launchpad USB-host driver is based on the one in [33_drumdrum](../33_drumdrum).

```sh
export PICO_SDK_PATH=/path/to/pico-sdk   # 2.2.0
mkdir build && cd build
cmake .. && make
```

Copy `build/butter_knife.uf2` onto the program card.

## Ideas for later

- Map more of the Bread & Butter's CCs (reverb level 0x5B, pan 0x0A, expression 0x0B) to the knobs or a settings page.
- Use separate MIDI channels for the sequencer and live playing, so a bass line and a lead can have different sounds.
- Save patterns to flash.
- A second MIDI output on Pulse Out 2 + CV Out 2, using a PIO UART.
