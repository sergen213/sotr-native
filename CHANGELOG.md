# Changelog

Older versions are described in the [GitHub releases](https://github.com/sergen213/sotr-native/releases).

## Unreleased

### Fixed

- AMD Anti-Lag 2 had no effect. It waited in a place that does not hold the game back. Now it more than halves the time from reading the input to the finished frame: from 36 to 16 ms in the village at 4K, at the same frame rate, without frame generation.
- With frame generation and low latency on, finished frames waited in line for the display whenever it could not show more images. Now the game reads your input later instead, and the image shows a newer moment. On a 160 Hz display, from reading the input to the image: 44 to 23 ms with FSR 2x, 70 to 37 ms with FSR 3x, 51 to 28 ms with XeSS 2x and 77 to 60 ms with XeSS 4x. The shown frame rate drops by less than 1%.

## 0.4.0 (2026-12-26)

### Added

- **Graphics → Ray-Traced Global Illumination** (Off, Medium, High, Ultra): light bounces off sunlit ground, walls and lamps and takes on their color, and covered places get darker. Off by default.
- **Graphics → Ray-Traced Reflections**: wet, polished and metal surfaces also reflect what is outside the picture. Off by default.

### Fixed

- Ray-traced shadows drew hard, jagged shadows of hair, nose and ears on faces in close-ups lit by lamps. Characters now keep the game's own soft shadows there.

### Faster

- Lamps no longer trace rays for characters and plants where only the camera's depth is known. The jungle runs about 11% faster on Ultra and looks the same.

## 0.3.0 (2026-12-23)

### Faster

- Ray-traced shadows leave out objects that cannot cast a shadow on anything you see. This is the largest gain.
- Shadow rays run side by side instead of waiting for the slowest one.
- FSR 4.1.2 INT8 finishes about 3% sooner at 1080p, 4K and 8K output.
- The companion needs about a fifth of its earlier processor time.
- The game's own anti-aliasing no longer runs underneath FSR.
- On a 24 GB card, ray-traced shadows need about 1.4 GB less video memory at 4K. Cards with 8 GB use about as much as before.
- Cards with 6 GB keep FSR and ray-traced shadows in video memory instead of slowing down for the whole session. This was tested by limiting a larger card.

### Better picture

- Ray-traced shadows are closer to the reference, flicker less and trail less behind leaves and moving characters.

### Added

- **Graphics → Adaptive Ray Tracing**: fewer rays where they make almost no difference. Off by default.
- **Graphics → Performance Diagnostics**: writes frame and GPU pass times to files while you play. Off by default.

### Fixed

- The game could crash or hang the graphics card when you minimized it, left fullscreen or resized the window.
- With FSR 4.1.2, the picture could stay black for a whole session, for example after a graphics driver reset.
- A long frame now and then with AMD Anti-Lag 2.
- A long frame when a new kind of lamp came into view.
- A long frame when the SSD had fallen asleep. The companion keeps it awake on desktop computers.
