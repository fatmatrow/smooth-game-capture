# Smooth Game Capture (Frame Blend)

A third-party source plugin for OBS Studio. It captures a game running faster
than OBS's output frame rate (e.g. 120/144/180/240 fps, capped or not) and
turns it into evenly paced 60 fps with natural motion blur.

This project is not affiliated with or endorsed by the OBS Project.

## Install

Requirements:

- Windows 10 or 11, 64-bit
- OBS Studio 33.0 or newer, 64-bit, using the default Direct3D 11 renderer
  (tested on 33.0.3)
- Game audio capture needs Windows 10 version 2004 or newer

Steps:

1. Close OBS.
2. Download `smooth-game-capture-<version>-windows-x64.zip` from the releases page.
3. Extract it into `C:\ProgramData\obs-studio\plugins\`. You should end up with
   `C:\ProgramData\obs-studio\plugins\smooth-game-capture\bin\64bit\smooth-game-capture.dll`.
4. Start OBS. The source shows up in **Sources → +** as
   **Smooth Game Capture (Frame Blend)**.

To uninstall, close OBS and delete
`C:\ProgramData\obs-studio\plugins\smooth-game-capture`.

## Why a separate source instead of a filter on Game Capture

OBS's Game Capture limits its hook to 2× your output fps (120 fps at 60) and
only keeps the newest frame. At each 1/60 s tick OBS shows whichever frame is
newest. At 144 fps that means 2, then 3, then 2 game frames between outputs,
and that uneven step is the judder you see. A filter on Game Capture only gets
those already-picked frames, so it can't fix this.

This source captures the game window through Windows Graphics Capture, which
delivers **every** frame the game shows with a timestamp (up to your
monitor's refresh rate). For each output frame it blends the game frames shown
during that 1/60 s. Between two game frames, the picture is taken to move
linearly from one to the next, and that motion is averaged over the 1/60 s.
That works like a camera shutter that stays open for the whole frame. It also
keeps motion even when the game's frame rate isn't a multiple of 60 or isn't
capped at all.

## Use

1. In OBS: **Sources → + → Smooth Game Capture (Frame Blend)**.
2. Pick the game window (or **Entire display**).
3. Run the game in **borderless or windowed** mode, ideally above 80 fps for
   60 fps output. It doesn't need a frame cap.

| Setting | What it does |
|---|---|
| Blend amount (shutter) | 100% blends the whole frame interval (smoothest). Lower = crisper, less blur. |
| Buffer delay | Wait time for frames before blending. Default 16 ms. Raise it if the log often reports `late` frames or frames that `waited for the next frame`. |
| Blend in linear light | Physically correct blur (default). Off = blends raw pixel values like video editors do. |
| Client area only | Crops window borders and title bar. |
| Capture game audio | Captures audio from the game's process only, like Game Capture's "Capture Audio". Window mode only; needs Windows 10 2004 or newer. |
| Sync audio to the blended video | Delays that audio by as much as the blending delays the video (see below). On by default. |
| Extra audio offset | Fine-tune on top of the automatic value, in ms. Positive = audio later. |

**Audio sync:** blending makes the video about *buffer delay + half the blend
window* late (24 ms at defaults, 60 fps). With **Sync audio to the blended
video** on, the plugin sets this source's **Sync Offset** (Advanced Audio
Properties) to that amount plus your extra offset, and keeps it updated when you
change the blend settings. The properties show the value in use. Turning the
option off puts Sync Offset back to 0, unless you changed it by hand in the meantime.

If Desktop Audio also picks up the game, you will hear it twice. Mute Desktop
Audio, or turn off this source's audio capture and set Sync Offset on Desktop
Audio yourself.

In the headless test (60 fps output, game at 178 fps, default settings), the
game's beep came out 12–21 ms *before* its flash with sync off, and 3–10 ms
after it with sync on (three runs). That is within a frame at 60 fps.

**Variable refresh rate (G-Sync / FreeSync) and uncapped games:** supported,
and the game doesn't need a frame cap. For VRR to work in a borderless game,
G-Sync has to be enabled for *windowed and full screen mode* in the NVIDIA
Control Panel. Below your OBS fps there is nothing to blend, and frames simply
repeat, as in a normal capture.

On a fixed-refresh display, Windows' timestamps are exact and the source uses
them. With VRR they were off by 1.7–3.8 ms RMS in testing. The moment each
frame arrived followed the game's own presents to within about 0.6 ms. So the
source detects VRR and then times frames by arrival. Two signs mean VRR:
timestamps that aren't a whole number of refreshes apart, or a wandering gap
between arrival and timestamp. The log shows which timing is in use.

Measured with the VRR test on a 180 Hz G-Sync display (windowed test game, a
bar moving 12 px per 60 fps output frame, default settings). Uneven motion is
the RMS deviation from an even 12 px step:

| Game | Normal capture | Previous version | This source | Best possible |
|---|---|---|---|---|
| Uncapped, wandering 80–120 fps | 5.2–5.6 px | 2.9 px | **0.38–0.41 px** | 0.23–0.24 px |
| Same, Entire display capture | 5.6 px | 2.9 px | **0.31 px** | 0.24 px |
| Random 6–14 ms frame times (about 90 fps) | 5.3–5.6 px | 2.8–3.0 px | **1.10–1.18 px** | 0.23–0.24 px |
| Steady 75 fps | 8.9 px | 4.6 px | **0.24 px** | 0.21 px |
| Steady 90 fps | 6.6 px | 3.6 px | **0.28 px** | 0.00 px |
| Steady 100 fps | 4.3 px | 3.2 px | **0.37 px** | 0.28 px |
| Steady 110 fps | 4.7 px | 2.8 px | **0.26 px** | 0.20 px |
| Steady 120 fps | 3.4 px | 2.1 px | **0.24 px** | 0.00 px |

- **Normal capture:** the newest frame at each output tick.
- **Previous version:** this source before VRR timing and interpolation
  (timestamps only, each frame held until the next).
- **Best possible:** the same captured frames, each placed at the exact moment
  the game presented it. No capture can know that; it's the ceiling.

Windows Graphics Capture didn't deliver every frame. At a steady 75 and
90 fps it delivered only about two thirds (49 and 58 fps). Uncapped, it
delivered about 86 of 100 fps. Interpolation bridges those gaps, but it needs
the frame after each gap. The default 16 ms **Buffer delay** is there so that
frame has usually arrived. At 8 ms, steady 75 fps measured 1.26 px instead of
0.25.

With random frame times, about one frame in six arrives a refresh late, and
nothing reliably marks which. That's the gap to the best possible in that row.
In one uncapped run out of about ten, the display seems to have left VRR for part of
the run: timestamps were whole refreshes apart, and arrival was steady. That
run measured 1.00 px, against 4.05 for a normal capture. These were windowed
test games. Real games and borderless fullscreen haven't been measured. Heavy
CPU load could make arrival times less exact.

With fewer than 2 game frames per output frame, fast motion shows as two
overlapping copies rather than a smooth smear. Lowering **Blend amount**
reduces that but brings back some judder.

On a fixed refresh rate, with the game at the full 180 fps (the blend tests),
uneven motion is 0.04–0.09 px with window capture. With **Entire display** it
varied from 0.04 to 0.55 px between runs.

**Frames that share a timestamp:** Windows sometimes delivers two different
frames with the same timestamp. **Entire display** capture does it a lot,
for anywhere from a tenth to all of the frames. Window capture does it while
anything else captures a display, and now and then with VRR. Checked against a
window capture of the same test game, these were consecutive game frames, each
on screen for one refresh. The shared timestamp belonged to the first frame,
and the next timestamp came two refreshes later. So the source keeps them all
and times each into the refresh it was shown in. Before this, it kept only the
newer frame, which halved display capture to 89 fps on a 180 Hz display.

With VRR it's different: there are no refreshes to fill. Checked against the
game's own present times, the newest frame of such a run arrived on time, and
the earlier ones were handed over late, just before it. So with VRR the
earlier frames are spread evenly between the frame before the run and its
newest. In the uncapped tests about a quarter of all frames shared a
timestamp. For display capture of the uncapped test game, this took uneven
motion from 1.01 px (arrival times as they are) to 0.50 px, measured offline
on the recorded frames.

**Overhead:** measured with `sgc-harness.exe --bench 10`. OBS ran at
2560×1440, 60 fps, on an RTX 4070, capturing the whole 180 Hz display while it
updated every refresh. That's the same work as a 1440p game at 180 fps:

| | CPU (of one core, whole OBS) | GPU 3D engine | VRAM | OBS render thread per frame |
|---|---|---|---|---|
| OBS idle | 5.6% | 0.0% | 23 MB | 0.04 ms |
| OBS Display Capture (WGC) | 6.1% | 0.2% | 67 MB | 0.19 ms |
| This source | 8.0% | 0.7% | 269 MB | 0.07 ms |

- **GPU:** 0.202 ms per output frame, 1.2% of the 16.7 ms frame: 0.119 ms
  blending about 5 frames, and 0.083 ms copying 3 captured frames in. It scales
  with resolution × capture rate; 4K at 240 fps should be roughly 3× that
  (estimated, not measured).
- **CPU:** about 2% of one core more than OBS's own Display Capture in the
  same run (2–3% in earlier runs). Run-to-run variation is about as large.
  Frame copies happen on the capture thread, so OBS's render thread does less
  than with Display Capture.
- **VRAM:** about 245 MB at 1440p: the blend buffer (16-bit float, 30 MB), the
  capture pool (3 frames, 44 MB) and the stored frames (around 11 at 180 fps
  with the 16 ms buffer delay, 15 MB each). Expect roughly 2.25× that at 4K.
  Repeatedly creating and destroying the source does not grow it.

The log reports the GPU time every 10 s:
`GPU time 0.202 ms per output frame (1.2% of the frame time): blend 0.119 ms, copying 3.0 frames in 0.083 ms`.

**Log:** every 10 s the OBS log gets a line like
`capture 86.0 fps (frame times 4.5-25.9 ms, 277 shared a timestamp, 0 never shown, 98% timed by arrival for VRR), 3.44 frames blended per output frame, 0 waited for the next frame, 0 late, 0 dropped`.
Use it to check the game frames are coming through. A wide frame-time range
means uneven pacing, as with VRR or an uncapped game (an occasional long frame
is the game missing a refresh, or a frame Windows didn't deliver). "Shared a
timestamp" counts frames Windows delivered with the same timestamp as the one
before (see above). "Never shown" counts the few with no free refresh to go in.
Those are dropped; when that happened in testing, the same frame came again a
refresh later with its own timestamp. "Timed by arrival" is near 100% while
variable refresh is detected and 0% on a fixed refresh rate (see above).
"Waited for the next frame" counts output frames where the frame after the
blend window hadn't arrived in time, so the last frame was held instead of
interpolated. A few are normal. If it's a sizeable share of the 600 output
frames per 10 s, raise **Buffer delay**.

## Limits

- Exclusive-fullscreen games may not capture (Windows Graphics Capture limit). Use borderless.
- Capture rate is capped at the monitor's refresh rate. Frames the monitor never shows can't be blended,
  and neither can frames Windows Graphics Capture skips (up to a third of them in some tests).
- All measurements so far use a windowed test game, not real games.
- SDR only. HDR monitors are tone-mapped to SDR by Windows.
- Needs OBS's Direct3D 11 renderer (the Windows default).

## Reporting bugs

Open an issue on the project's GitHub page, or post in its OBS forum thread.
Please include:

- your OBS log: **Help → Log Files → Upload Current Log File**. The plugin's
  lines start with `[smooth-game-capture]`, and the 10-second stats line
  (see **Log** above) shows what the capture is doing.
- the game, its frame rate (capped or not), your monitor's refresh rate, and
  whether G-Sync/FreeSync is on
- borderless, windowed or fullscreen
- the source's settings, if you changed them

## License

GPL-2.0-or-later. See [LICENSE](LICENSE). The plugin links against libobs,
which is licensed GPL-2.0-or-later, so this source code stays available under
the same license.

## How this was made

This plugin was written with AI. The source code, the automated tests and this
README were generated by Claude, an AI model from Anthropic, working in Claude
Code on the author's PC. The author set the requirements (game, frame rates,
G-Sync, no frame cap) and decided what to build. Claude ran the automated
tests described above on that PC: Windows 11, RTX 4070, a 180 Hz G-Sync
display and OBS 33.0.3. The measurements in this README come from those
tests, using a test window rather than real games.

## Build

Needs Visual Studio 2022 Build Tools (C++ workload + Windows SDK) and OBS Studio installed.

```powershell
.\build.ps1             # build
.\build.ps1 -Test       # build + headless blend (window and display), audio sync, VRR and uncapped tests (opens a test window 5 times, ~2 min)
.\build.ps1 -Install    # build + copy to %ProgramData%\obs-studio\plugins\smooth-game-capture
.\build.ps1 -Test -Package   # test, then write the release zips and SHA256SUMS.txt to release\
```

`build.ps1` gets the libobs headers from the OBS source zip in `deps\` and
generates `obs.lib` from your installed `obs.dll`, so no full OBS build is needed.
It is set up for OBS 33.0.2. After an OBS update, run it again with
`-ObsVersion <new version>`.

The tests (`tests\`) run libobs at 60 fps against `sgc-test-window.exe`:

- **Blend:** the window moves a bar 12 px per frame at the monitor's refresh
  rate. Each output frame should show one bar per game frame blended in, with
  brightness following its weight: the frames shown during that 1/60 s, plus
  faintly the ones just before and after, since motion is interpolated between
  frames. The test checks there are at least as many as fit in 1/60 s at your
  refresh rate (at least 85%). It
  also checks that the blended bar moves the same distance every output frame
  (≤ 1 px RMS), which only happens if every frame is timed right. It runs once
  with window capture and once with display capture. For the display run, the
  test window stays on top and is cropped out of the display in a scene. One
  output frame is saved to `test-output.bmp`.
- **Audio sync:** the window flashes white and plays a short beep at the same
  moment once a second, through the default audio output. The test captures
  it with game audio on and turns audio sync on halfway through. It checks that
  the beeps moved by the Sync Offset the plugin set, within 5 ms. It uses OBS's
  fixed audio buffering. Without any audio buffering, OBS plays audio that
  arrives late when it arrives instead of at its timestamp, which adds a few ms
  of random lag from run to run. A normal OBS setup usually adds buffering by
  itself ("adding N milliseconds of audio buffering" in the log).
- **Variable refresh (VRR):** the window presents without vsync after a random
  6–14 ms per frame, with the bar moving at a constant speed, like a game on a
  G-Sync/FreeSync display. A second, independent capture of the window records
  every frame Windows delivers, with its timestamp and arrival time. The test
  replays the plugin's method on those frames (frame timing and interpolation,
  written separately in the test). Each output frame must match it (≤ 0.5 px
  RMS), its motion must be about as even, and clearly smoother than a normal
  capture. It also prints the previous version's result and the best possible
  (each frame at the game's own present time). On a fixed-refresh monitor the
  frames land on refresh boundaries instead, which still gives uneven frame
  times.
- **Uncapped game:** the same with the game's frame rate wandering between 80
  and 120 fps, never settling.

`sgc-harness.exe` runs any of them by hand: `--capture display` for the display
blend test, `--av on|off|toggle [--audio-extra MS] [--buffering MS]` for sync,
`--vrr on [--shutter PERCENT] [--fps N|LO-HI] [--delay MS]` for VRR (`--fps N` makes
the game run at a steady N fps, `--fps LO-HI` wander between the two, instead
of random frame times). `--probe window|display|both` skips OBS and prints
what Windows Graphics Capture itself delivers for the test window. That covers
timestamps, arrival times and game frames per capture; `both` compares a window
and a display capture of the same frames. With `--vrr on [--fps ...]`, the
probe runs the game that way too. Run it from OBS's `bin\64bit` folder.

`--bench SECONDS` (not part of `-Test`; about 1.5 min at 10 s) measures
overhead. OBS runs at your primary display's resolution while the test window
keeps that display updating every refresh. It measures OBS idle, then OBS's own
Display Capture, then this source capturing the display, then idle again. For
each it reports process CPU, the process's GPU 3D-engine utilization, VRAM, and
OBS's render-thread time. It finishes with a VRAM leak check.
