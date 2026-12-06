# Changelog

## 1.0.0 (2026-12-06)

First public release.

- Captures a game window or an entire display through Windows Graphics
  Capture and blends every captured frame into each OBS output frame, like a
  camera shutter, with motion interpolated between game frames.
- Works with uncapped games and variable refresh (G-Sync/FreeSync): detects
  VRR and then times frames by when they arrive.
- Keeps frames that Windows delivers with a shared timestamp and places each
  where it was shown.
- Optional game audio capture (that process only), delayed automatically to
  match the blended video.
- Settings: blend amount, buffer delay (default 16 ms), blend in linear light,
  client area only, capture cursor, window match priority, audio capture, audio
  sync and extra audio offset.
- Logs capture stats and GPU time every 10 seconds.
- Requires OBS Studio 33.0 or newer (tested on 33.0.3), Windows 10/11 64-bit.
