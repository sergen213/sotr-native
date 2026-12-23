# Changelog

## Unreleased

### Faster

- Ray-traced shadows leave out objects that cannot cast a shadow on anything you see. This is the largest gain.
- Shadow rays run side by side instead of waiting for the slowest one.
- FSR 4.1.2 INT8 finishes about 3% sooner at 1080p, 4K and 8K output.
- The companion needs about a fifth of its earlier processor time.
- The game's own anti-aliasing no longer runs underneath FSR.
- Cards with 6 GB of video memory keep FSR and ray-traced shadows in video memory instead of slowing down for the whole session.

### Better picture

- Ray-traced shadows are closer to the reference, flicker less and no longer trail behind leaves and moving characters.
- Shadow casters are no longer dropped in crowded places such as the Cozumel market.

### Added

- **Graphics → Adaptive Ray Tracing**: fewer rays where they make almost no difference. Off by default.
- **Graphics → Performance Diagnostics**: writes frame and GPU pass times to files while you play. Off by default.

### Fixed

- The game could crash or hang the graphics card when you minimized it, left fullscreen or resized the window.
- With FSR 4.1.2, the picture could stay black for a whole session, for example after a graphics driver reset.
- A long frame now and then with AMD Anti-Lag 2.
- A long frame when a new kind of lamp came into view.
- A long frame when the SSD had fallen asleep. The companion keeps it awake on desktop computers.
