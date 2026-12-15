# Inkblot

A CV scene recorder and player for the Workshop Computer, played from a **Novation Launchpad X** and designed for the **Lumatic Visual Devices Rorschach** video synth. The full specification is in [DESIGN.md](DESIGN.md).

> **Status: milestone 1 of 8, a hardware check.** This build doesn't record or play scenes yet. It checks that the Launchpad connects and lights up, that it can be powered from the Computer, and that all six outputs reach the Rorschach at the right voltages. It builds cleanly against Pico SDK 2.2.0 but **has not been run on hardware yet**.

The Launchpad driver (USB MIDI host, Programmer mode with retries and readback) is taken from [116_Butter_Knife](../116_Butter_Knife), which is proven on a Rev 1.1 Computer with a Launchpad X.

## Flashing

Flash `UF2/inkblot_m1.uf2` to a program card in the usual way. Then plug the Launchpad X into the Computer's USB-C socket.

## Suggested patch (the one from DESIGN.md §3a)

| Computer | Rorschach | Set the Rorschach's matching switch to |
|---|---|---|
| CV Out 1 | FORM CV | — |
| CV Out 2 | RANDOM CV | — |
| Audio Out 1 | H-POSITION CV | — |
| Audio Out 2 | V-POSITION CV | — |
| Pulse Out 1 | CLR SC gate | **OFF** (gate inputs only work with their switch off) |
| Pulse Out 2 | H-MIRROR gate | **OFF** |

## What this build does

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

## Tests to try (and please report back)

1. **Connection:** within a few seconds of plugging in, the grid should light in eight rows of colour and the logo should turn green. Also try powering the Computer with the Launchpad already plugged in.
2. **Power:** turn the brightness all the way up with ▲, then **hold the switch down** so all 81 LEDs light white. Does the Launchpad stay connected and steady? If it resets or flickers, find the highest brightness that is stable and note it. That level becomes the card's default.
3. **Audio Out scale:** press any pad in the **top row** and measure **Audio Out 2** with a multimeter. It's meant to be about 5 V, but the Audio Outs aren't calibrated, so the real reading tells me how to trim them. Do the same with the **right-hand column** and **Audio Out 1**.
4. **CV Outs:** with the Main and X knobs fully clockwise, CV Out 1 and CV Out 2 should read 5.00 V.
5. **Rorschach:**
   - Tap pads around the grid and watch the pattern jump between positions. Turn Y up to make it glide.
   - Sweep the Main knob and count the FORM patterns.
   - Press pads to flash CLR SC, and toggle Capture MIDI to switch the mirror.
6. **Readback:** open the Launchpad's own settings (hold Session), then exit. The card should put it back into Programmer mode within about 2 seconds.

## Building

```sh
mkdir build && cd build
cmake .. -DPICO_SDK_PATH=/path/to/pico-sdk   # Pico SDK 2.2.0 with its bundled TinyUSB
make
```

## Licence

MIT. `ComputerCard.h` is by Chris Johnson (MIT). The Launchpad driver is from 116_Butter_Knife.
