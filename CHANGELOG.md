# Changelog

Older versions are described in the [GitHub releases](https://github.com/sergen213/sotr-native/releases).

## 0.5.1 (2026-12-30)

### Fixed

- After about 11 minutes, a small copy of the picture moved across the screen and grew and shrank until you restarted the game, and a few minutes later the game could crash. Version 0.5.0 changed two bytes of the game's code to allow very small XeSS sizes, and the game reacts to that. It is no longer changed.
- With ray-traced sun shadows, small patches of shadow on grass, leaves and crops switched on and off every frame, also while you stood still.
- Plants with a kind of shadow that the rays do not support changed the look of all other sun shadows at that distance whenever one came into view or left it. Now only the spots behind such a plant use the game's own shadow.

### Changed

- XeSS no longer offers Ultra Performance, which needed that change, and its Performance mode renders 20 instead of 19% of the pixels. If you used Ultra Performance, you now get Performance.

## 0.5.0 (2026-12-28)

### Added

- **Display → Upscaler → XeSS**: the upscaler of Intel's XeSS SDK 3.0.2, from Native AA to Ultra Performance. Intel's unchanged DLL runs inside the game without Wine or Proton, also on AMD cards. At the same render size it is 15% faster than FSR 4.1.2 INT8 there: 124 and 108 FPS standing in the village at 4K.
- **Display → Frame Generation → FSR 3x, XeSS 2x and XeSS 4x**, each with any upscaler. FSR 3x shows two and XeSS 4x three generated images between two rendered ones. XeSS 4x needs about 1.3 GB more video memory at 4K than 2x.
- **Display → Low Latency → Intel XeLL**, for XeSS frame generation. XeSS 2x now times input to the full pair of frames and waits for GPU work before presenting each image. This reduces uneven motion when the game moves in and out of the display's refresh limit.

### Changed

- The Display menu names what a row does, and the maker is the choice: **Upscaler**, **Upscaler Quality**, **Frame Generation** and **Low Latency**. Your settings stay.
- FSR frame generation draws the background that a moving object uncovers more cleanly.
- FSR 3.1.4 with frame generation needs 836 MB less video memory. Turning frame generation off releases what it used.
- The installer brings Intel's files and a Direct3D 12 library, so it is 103 MB instead of 41 MB. Version 0.4.0 gives up a download after two minutes: on a slow connection, download the new installer yourself once.

### Fixed

- Frame generation could fall to half the frame rate and stay there until you opened a menu.
- After a short hitch, frame generation left out two images, and after some window changes it stayed off until the next start. The log now says when it is on, paused or off, and why images are missing.
- With global illumination or reflections on, one frame could follow the objects of the next one into memory that the graphics card did not know yet, most likely together with frame generation. Such a page fault resets the card.
- AMD Anti-Lag 2 had no effect. It waited in a place that does not hold the game back. Now it more than halves the time from reading the input to the finished frame: from 36 to 16 ms in the village at 4K, at the same frame rate, without frame generation.
- With frame generation, finished frames waited in line whenever the display could not show more images. Now the game reads your input later instead, whether Low Latency is on or off.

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
