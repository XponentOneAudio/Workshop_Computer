# Inkblot

A CV scene recorder and player for the Workshop Computer, played from a **Novation Launchpad X** and designed for the **Lumatic Visual Devices Rorschach** video synth. The full specification is in [DESIGN.md](DESIGN.md).

> **Status: milestone 4 of 8 (save to flash) — built; milestones 3 and 4 not yet tested on hardware.** **Milestone 1 passed on hardware:** cold boots, hot-plugging the Launchpad and reboots all work, the outputs read 5.00 V ±0.01 V, the Launchpad runs stably at full brightness, and all the knobs and pads respond. **Milestone 2 passed on hardware:** the clock, scene launching and 64 built-in test scenes all work. Inputs now use the Computer's input calibration where present: a 5 V input read 4.94 V before this change.
>
> | Build | What it's for |
> |---|---|
> | `UF2/inkblot_m1.uf2` | Hardware check: Launchpad, USB power, output voltages ([milestone 1](#milestone-1-hardware-check)) |
> | `UF2/inkblot_m2.uf2` | Clock and scene player ([milestone 2](#milestone-2-clock-and-scene-player)) |
> | `UF2/inkblot_m3.uf2` | Recording ([milestone 3](#milestone-3-recording)). Recordings are lost at power-off. |
> | `UF2/inkblot_m4.uf2` | Recording plus save to flash ([milestone 4](#milestone-4-save-to-flash)). Use this one once you're happy with milestone 3. |

The Launchpad driver (USB MIDI host, Programmer mode with retries and readback) is taken from [116_Butter_Knife](../116_Butter_Knife), which is proven on a Rev 1.1 Computer with a Launchpad X.

## Flashing

Flash a `.uf2` from `UF2/` to a program card in the usual way. Then plug the Launchpad X into the Computer's USB-C socket.

## Suggested patch (the one from DESIGN.md §3a)

| Computer | Rorschach | Set the Rorschach's matching switch to |
|---|---|---|
| CV Out 1 | FORM CV | — |
| CV Out 2 | RANDOM CV | — |
| Audio Out 1 | H-POSITION CV | — |
| Audio Out 2 | V-POSITION CV | — |
| Pulse Out 1 | CLR SC gate | **OFF** (gate inputs only work with their switch off) |
| Pulse Out 2 | H-MIRROR gate | **OFF** |

## Milestone 1: hardware check

### What this build does

| Control | Milestone 1 function |
|---|---|
| **Grid** | An XY pad. The column sets **Audio Out 1** and the row sets **Audio Out 2**, in 8 steps from 0 V to about 5 V. The last pad pressed stays lit, with a grey crosshair through it. Held pads light white. |
| **Main knob** | **CV Out 1**, 0–5 V (calibrated). With the patch above, turning it slowly steps through the Rorschach's 25 FORM patterns. |
| **X knob** | **CV Out 2**, 0–5 V (calibrated) → RANDOM amount |
| **Y knob** | Glide time for the XY pad: fully counter-clockwise = instant, fully clockwise = about 5 s |
| **Pulse Out 1** | High while any grid pad is held |
| **Pulse Out 2** | Toggled on and off by **Capture MIDI** (top-right button, orange when on) |
| **▲ / ▼** | Launchpad LED brightness, shown as a green bar on the right-hand column (8 levels) |
| **Switch Down** (hold) | **USB power test:** every Launchpad LED lights full white at the current brightness |
| **Switch Up / Middle** | No function yet |
| **Launchpad logo** | Flashing orange = waiting for Programmer mode. Green pulsing at 120 BPM = Programmer mode confirmed. |

**Computer LEDs:** top left = Launchpad connected · top right = Programmer mode confirmed · middle left = flashes on each pad press · middle right = Pulse Out 2 · bottom left = Pulse Out 1 · bottom right = 120 BPM beat.

### Tests to try (and please report back)

1. **Connection:** within a few seconds of plugging in, the grid should light in eight rows of colour and the logo should turn green. Also try powering the Computer with the Launchpad already plugged in.
2. **Power:** turn the brightness all the way up with ▲, then **hold the switch down** so all 81 LEDs light white. Does the Launchpad stay connected and steady? If it resets or flickers, find the highest brightness that is stable and note it. That level becomes the card's default.
3. **Audio Out scale:** press any pad in the **top row** and measure **Audio Out 2** with a multimeter. It's meant to be about 5 V, but the Audio Outs aren't calibrated, so the real reading tells me how to trim them. Do the same with the **right-hand column** and **Audio Out 1**.
4. **CV Outs:** with the Main and X knobs fully clockwise, CV Out 1 and CV Out 2 should read 5.00 V.
5. **Rorschach:**
   - Tap pads around the grid and watch the pattern jump between positions. Turn Y up to make it glide.
   - Sweep the Main knob and count the FORM patterns.
   - Press pads to flash CLR SC, and toggle Capture MIDI to switch the mirror.
6. **Readback:** open the Launchpad's own settings (hold Session), then exit. The card should put it back into Programmer mode within about 2 seconds.

## Milestone 2: clock and scene player

Every pad holds a built-in test scene for the recommended patch. Each row is a family and each column a variation. Rows are listed top to bottom:

| Row | Family | What you should see |
|---|---|---|
| 1 (red) | **Orbit** | Circles that get bigger across the row. Each column uses a different FORM pattern family. |
| 2 (orange) | **Lissajous** | H and V sines at ratios 1:2, 2:3, 3:4, 1:3, 3:2, 2:1, 4:3, 3:1 |
| 3 (yellow) | **Scan** | Ramps and triangles, with a clear-screen every 2 bars |
| 4 (green) | **Jumps** | Sample-and-hold positions, clearing the screen on every jump |
| 5 (cyan) | **Drift** | Smooth random wander, the RANDOM amount breathing, mirror on for 2 bars in every 4 |
| 6 (blue) | **Strobe** | Square-wave jumps, a clear every beat, the mirror switching every 2 bars |
| 7 (purple) | **Chaos** | Big swells of the RANDOM amount over slow orbits, the mirror on every beat |
| 8 (pink) | **Forms** | FORM itself moves, stepping through patterns (CV Out 1 is snapped to the middle of each pattern's voltage band) |

### Playing

| Control | Function |
|---|---|
| **Pad** | Launch that scene at the next quantise point (default: next bar). A queued pad flashes. The playing pad flashes white on every beat. If you press up to a 1/32 note late, the scene starts at once, already in time. |
| **◀ / ▶** | Previous / next scene |
| **▲** | Tap tempo (internal clock). **Shift + ▲ / ▼:** tempo ±1 BPM |
| **▼** | Restart the current scene from its beginning |
| **Right column A B C D G1 G2** | Mute or unmute a lane (red = muted). The G1 and G2 buttons flash white when their gate is high. |
| **STOP** (7th side button) | Stop. All outputs go to 0 V. |
| **Capture MIDI** | Shift (hold) |
| **Session / Custom** | Scenes view / Settings view |
| **Main knob** | **Speed**, in steps that stay in sync with the clock: ÷4, ÷3, ÷2, ×⅔, **×1** (around noon), ×1.5, ×2, ×3, ×4. Fully counter-clockwise plays in reverse at ×1. |
| **X knob** | **Depth**: how far the LFOs swing. 0 % to 200 %, with a wide 100 % detent at noon. |
| **Y knob** | **Glide**, from none to about 5 s, on CV Out 2 and the Audio Outs. FORM is never glided, so it never passes through other patterns. |
| **Switch Up** | **Thru:** outputs follow the inputs (Audio In 1/2 and CV In 1/2 go to A–D, Pulse In 1 to G1). The inputs use the Computer's calibration if it has any (see Settings row 7). This becomes Record mode in milestone 3. |
| **Switch Middle** | Play |
| **Switch Down** (hold) | USB power test, as in milestone 1. This becomes Save in milestone 4. |
| **Pulse In 1** | Reset (default), Next scene, or Random scene: see Settings |
| **Pulse In 2** | **Clock in** |
| **Logo** | Beat flash. White = internal clock, orange = external clock, slow red blink = external clock stopped (Freeze). |
| **Computer LEDs** | The top four show the levels of lanes A–D; the bottom two show gates G1 and G2. |

### Settings view (Custom)

Each row is one setting and each pad one value. The current value is white.

| Row (top to bottom) | Setting | Pads, left to right |
|---|---|---|
| 1 | Clock source | **Auto**, Internal, External. Hold Shift to see which clock is actually running (orange pad). |
| 2 | External clock pulses per beat | **1** (one per beat: suits a Workshop LFO), 2, 4 (Eurorack 16ths), 8, 24, 48 |
| 3 | Launch quantise | Immediate, Beat, 2 beats, **Bar**, 2 bars, 4 bars, End of scene |
| 4 | Tracking · Clock stop | Pads 1–2: **Tight** (follows a wobbling LFO), Smooth (for steady gates) · Pads 5–6: **Hand back** to internal, Freeze |
| 5 | Pulse In 1 | **Reset**, Next scene, Random scene |
| 6 | Internal tempo | 60, 80, 90, 100, 110, **120**, 130, 140 BPM |
| 7 | Calibration status (information only) | Pad 1 = factory reset (hold Shift; milestone 4). Pad 2 = green if a save was loaded at power-up. Pad 7 = CV Outs, pad 8 = inputs. Green = the Computer has calibration data, red = none (nominal scale used). |
| 8 | Launchpad brightness | 8 levels |

### Clocking from a Workshop LFO

Patch an LFO into Pulse In 2. Each cycle is one beat (with 1 pulse per beat set). Turning the LFO's rate bends the tempo of everything immediately. If the LFO is very slow, the card still waits for the next cycle rather than handing back to the internal clock: it only hands back after 2 s, or twice the last cycle length, whichever is longer. Unplugging the cable hands back immediately.

### Tests to try

1. Launch scenes in the Lissajous row and check the Rorschach draws different figures for each ratio.
2. Sweep the Main knob and check the scene stays locked to the beat (the playing pad's white flash stays on the beat at every speed).
3. Clock from a Workshop LFO and change its rate. Then stop it (or slow it to a crawl) and check that the handback happens as described.
4. Clock from Eurorack 16th-note gates with 4 pulses per beat and Smooth tracking.
5. Try the row 8 Forms scenes and check that each FORM step lands cleanly on a pattern. Tell me if any pattern boundaries look wrong: FORM calibration (milestone 7) will fix uneven bands.

## Milestone 3: recording

Milestone 3 adds Record mode. Everything from milestone 2 still works in Play mode, with three changes:

- **Grid layout:** only the top four rows hold test scenes now (Orbit, Lissajous, Drift, Forms). The bottom four rows start empty, ready to record into.
- **Switch Up** is Record mode instead of Thru.
- **Switch Down** no longer lights the power test. Hold it and press a pad to clear that scene. Down on its own becomes Save in milestone 4.

What gets recorded:

| Lane | Recorded from |
|---|---|
| A, B | Audio In 1, Audio In 2 |
| C, D | CV In 1, CV In 2 |
| G1 | Pulse In 1 |
| G2 | The Launchpad: hold any pad other than the one recording |

CV is stored at the clock's resolution (48 steps per beat, 12-bit, 0–5 V), so a take speeds up and slows down with the clock and the Main knob like any other scene. Gates keep their exact edges.

### Record mode (switch Up)

| Control | Action |
|---|---|
| **Empty pad** (lit dim) | Arm a take into that scene. It flashes red while armed and goes solid red while recording. |
| **Recorded or test pad** | Arm a take over it: it replaces the scene, or overdubs it if the Y knob is up. |
| **The red pad, again** | Armed: cancel. Recording: stop at the nearest beat. |
| **Right column A–G2** | Arm or disarm each lane (red = armed). Default: A–D and G1. Unarmed lanes keep playing the scene. |
| **Right column 7 (STOP)** | Stop playback |
| **Right column 8 (UNDO)** | Undo the last take or clear. Press again to redo. Lit green when there's something to undo. |
| **Main knob** | Take length: free, 1, 2, 4, 8 or 16 bars. Free records until you press the pad again. |
| **X knob** | When the take starts: immediately, next beat, next bar, or the next gate on Pulse In 1 |
| **Y knob** | Overdub. Fully down = replace. Turning up keeps more of the old take (about 10 % to 90 %), mixed with the new input. Gates are combined. Overdub keeps the scene's length. |
| **Logo** | Recording memory in use: green under 75 %, orange to 95 %, red above |

While you turn a knob, the top row of the grid shows its setting for about 1.5 seconds: red for length, orange for start, magenta for overdub.

**Monitoring:** while armed or recording, armed lanes pass their inputs straight through, so you see what you're recording. When a take finishes, the scene restarts from its beginning and every lane plays the take back. Arming another take, or changing which lanes are armed, goes back to monitoring.

**Memory:** empty pads stay lit dim only while there's room for a take of the current length on the armed lanes. As memory fills they go dark, so the grid shows how many takes still fit. There's about 144 KB, roughly 120 bars of all four CV lanes at any tempo, shared by all scenes. If memory runs out mid-take, the take ends at the last whole beat. If needed, the undo copy is freed first.

Recorded scenes are magenta. Lane A is still snapped to FORM patterns in recorded scenes.

### Tests to try

1. **Basic take:** set length to 2 bars and start to next bar. Arm an empty pad, wiggle a Workshop knob or LFO into Audio In 1, and check the Rorschach plays it back in time when the take ends.
2. **Free length:** set length to free, arm, then press the pad again to stop. The loop should end on the nearest beat.
3. **Gates:** record Pulse In 1 into G1. Then hold other pads during a take to record G2 (Pulse Out 2, H-MIRROR).
4. **Overdub:** turn Y up and record again over the same pad. The old take should fade, but stay, under the new one.
5. **Undo, redo and clear:** undo a take, redo it, then hold the switch down and press the pad to clear it, then undo the clear.
6. **Speed:** in Play mode, sweep the Main knob over a recorded scene, including reverse.
7. **Start on gate:** set X fully up and check that the take starts on the next Pulse In 1 gate.
8. **Memory:** set length to 16 bars and record a few takes, watching the dim pads go dark and the logo change colour.
9. **Glitches:** any stutter in the outputs or sluggish Launchpad while recording. Recording adds the most work to the 48 kHz loop so far.

## Milestone 4: save to flash

Push the switch **Down** and let go to save every scene, every recording and the settings to flash. Playback and the outputs keep running while it saves.

| What you see | Meaning |
|---|---|
| Cyan bar filling the top row of the grid, logo flashing cyan, Computer LEDs chasing | Saving (about 2–3 s the first time, quicker after that) |
| Top row and logo green, all six Computer LEDs on | Saved and checked |
| Top row and logo flashing red, Computer LEDs blinking | The save failed. Your previous save is untouched. |

- **Saving and clearing:** Down + pad still clears a scene. A Down press used to clear something doesn't save when you let go.
- **Saving during a take:** if a take is recording, the save waits for it to finish, so the save includes it. An armed take that hasn't started yet is cancelled.
- **Locked while saving:** arming, clearing, undo and factory reset are ignored until the save finishes. Launching scenes, knobs and the clock all keep working.
- **At power-up** the last save loads automatically. Settings row 7, pad 2 is green if a save was loaded.
- **What's saved:** all 64 scenes and recordings, the internal tempo, and the Settings view choices (clock, quantise, Pulse In 1 role, brightness), plus which lanes are armed. Mutes, the playing scene and the knob positions aren't saved. Undo history is lost at power-off.
- **Safe against power cuts:** saves alternate between two areas of flash, and the newest one only counts once it's completely written and its checksum reads back correctly. If power fails mid-save, the card loads the previous save.
- **Factory reset:** in Settings, hold **Shift** (Capture MIDI) and press row 7, pad 1. The scenes go back to the built-in test scenes and the settings to defaults. Flash isn't touched until you save, so power-cycling without saving brings your last save back.

Each save is about 154 KB, and only the parts that changed since that area was last written are rewritten.

### Tests to try

1. **Round trip:** record a couple of takes, change the tempo and a setting, save, power off and on. Everything should come back, and Settings row 7 pad 2 should be green.
2. **Save while playing:** save with a scene playing into the Rorschach. Watch for any glitch on the outputs or the picture, and for the Launchpad freezing. The Launchpad's LEDs may pause briefly between sectors.
3. **Clear without saving:** hold Down, press a pad to clear it, let go. It should clear and not save.
4. **Save at the end of a take:** start a free-length take, then flick the switch to Middle and push Down. The save should start once the take ends.
5. **Factory reset:** factory reset, then power-cycle without saving. Your save should come back.
6. **Power cut (optional):** pull the power in the middle of a save. At power-up the previous save should load.

## Building

```sh
mkdir build && cd build
cmake .. -DPICO_SDK_PATH=/path/to/pico-sdk   # Pico SDK 2.2.0 with its bundled TinyUSB
make
```

Desktop tests for the clock, lane engines, pool and recorder (no hardware needed):

```sh
cd tests
g++ -std=c++17 -I.. clock_engine_test.cpp ../engine.cpp ../scenes.cpp ../pool.cpp -o t && ./t
g++ -std=c++17 -I.. recorder_test.cpp ../recorder.cpp ../pool.cpp ../engine.cpp ../scenes.cpp -o r && ./r
g++ -std=c++17 -DINKBLOT_HOST_TEST -I.. storage_test.cpp ../storage.cpp ../recorder.cpp ../pool.cpp ../engine.cpp ../scenes.cpp -o s && ./s
```

## Licence

MIT. `ComputerCard.h` is by Chris Johnson (MIT). The Launchpad driver is from 116_Butter_Knife.
