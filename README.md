# sotr-native

An unofficial Vulkan layer for Feral Interactive’s **native Linux Steam release** of [Shadow of the Tomb Raider](https://store.steampowered.com/app/750920/). It adds FSR 3.1.4, FSR 4.1.2 (INT8 and Lite) and Intel XeSS upscaling, FSR and XeSS frame generation, AMD Anti-Lag 2, ray-traced shadows, global illumination and reflections, and CORTAO to the game’s own menus.

You need an installed copy of the game. This is not a game port, a Proton mod or a recreation of the Windows renderer. It contains no game files. The shadow effects differ from the Windows version, which has no ray-traced global illumination or reflections.

## New in 0.5.1

**Update from 0.5.0.** After about 11 minutes, that version showed a small copy of the picture moving across the screen, and a few minutes later the game could crash. Both are fixed. Sun shadows on grass and leaves no longer flicker. XeSS loses its Ultra Performance mode, which had caused the first problem.

## New in 0.5.0

- **Intel XeSS, native on Linux.** Upscaling and frame generation come from Intel’s own, unchanged DLLs, without Wine or Proton, and also run on AMD cards. At the same render size, XeSS upscaling was 15% faster here than FSR 4.1.2 INT8.
- **Up to three generated images.** FSR 3x and XeSS 4x join 2x from both makers. Every upscaler works with every frame generation.
- **Smoother XeSS 2x camera motion.** The game times input to each pair of frames and checks when the GPU finishes work before showing each image. XeLL stays active across changes in GPU load when selected.
- **Frame generation that keeps going.** Version 0.4.0 could fall to half the frame rate until you opened a menu, and lose generated images without telling you.
- **Low latency that works.** AMD Anti-Lag 2 had no effect before. Now a frame is finished 16 instead of 36 ms after the game read your input.
- **One cause of graphics card resets fixed.** Global illumination and reflections could read memory that the card did not know yet, most likely together with frame generation.

Every second image is rendered with 2x, every third with 3x and every fourth with 4x. Higher multipliers can make motion look smoother, but your input can take longer to appear. [Benchmarks and test settings](docs/performance.md) · [Changelog](CHANGELOG.md)

## Install with the AppImage

**[Download the x86-64 installer](https://github.com/sergen213/sotr-native/releases/latest/download/SOTR-Native-Installer-x86_64.AppImage)** · [All releases and checksums](https://github.com/sergen213/sotr-native/releases)

Use the **native Linux** version from Steam, not Proton. On Steam Deck, switch to **Desktop Mode**. Close the game first. If you built this repository inside `bin/sotr-native/`, keep using the source build: the installer and automatic updater won't overwrite a Git checkout.

1. Right-click `SOTR-Native-Installer-x86_64.AppImage` → **Properties → Permissions**, allow execution, then open it.
2. Check the game folder and select **Install**. The installer reads Steam’s registered libraries, including mounted external drives and SD cards. If needed, use **Browse** to select the folder containing `ShadowOfTheTombRaider.sh`.
3. Select **Copy**. In Steam, open **Shadow of the Tomb Raider → Properties → General → Launch Options**. Save any existing options before replacing them. Paste this line while the installer is open:

   ```sh
   ./bin/sotr-native/run %command%
   ```

4. Start the game from Steam. See [in-game settings](#4-choose-your-settings).

On a Wayland desktop the launcher selects native Wayland using the system SDL2 library. You don’t need a different launch option. X11 sessions keep the original video driver.

The installer leaves `sotr-native.so`, the `sotr-native/` launcher folder, and a reusable `SOTR-Native-Installer-x86_64.AppImage` **inside the game’s `bin/` folder**, about 250 MB together. `sotr-native/xess/` holds Intel’s unmodified XeSS DLLs with their license, and [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) as a Linux library, with its licenses and where to get its source in `vkd3d-proton.txt`. It doesn’t edit Steam settings, game binaries or saves. After reinstalling your OS, reconnect the game library in Steam, open the saved AppImage and copy the launch option again. Your personal graphics preferences live outside the game and may need to be reset.

### Automatic updates

AppImage and Decky installs check [GitHub Releases](https://github.com/sergen213/sotr-native/releases) in the background at most once per day when you play. Only newer companion releases signed with the project’s Ed25519 key are accepted. The launcher applies a verified download on the **next launch**, before the game loads the layer. No service runs at login. If you’re offline or verification fails, the game keeps using the installed copy. An update needs about 450 MB of free space on the game’s drive and 350 MB in the temporary folder while it installs. Version 0.4.0 gives up a download after two minutes: if it doesn’t update on a connection slower than about 8 Mbit/s, download the installer yourself and open it once. To skip update checks and installation, use `SOTR_AUTO_UPDATE=0 ./bin/sotr-native/run %command%`.

### Optional Decky plugin

**[Download the Decky ZIP](https://github.com/sergen213/sotr-native/releases/latest/download/SOTR-Native-Decky.zip)**. This is a manual install for [Decky Loader](https://wiki.deckbrew.xyz/en/user-guide/home), not a Decky Store plugin. Read [Deckbrew’s safety guidance](https://wiki.deckbrew.xyz/en/user-guide/plugin-safety) before installing a plugin outside the store.

1. Close the game. In Decky’s developer settings, install the ZIP or paste its download URL. Do not use the GitHub source archive.
2. Open **Quick Access → Decky → SOTR Native → Use SOTR Native**. This installs the bundled companion and sets this game’s launch option without root. For multiple installs or unsupported custom launch commands, use Desktop Mode instead.

Disable the toggle before removing the plugin to restore the previous launch options. The companion updates independently of the plugin.

## 1. Prepare your system to build from source

- Use x86-64 Linux with a Vulkan 1.2 or newer driver. In Steam → **Properties → Compatibility**, don’t force Proton.
- Install Git, `patch`, CMake 3.22+, Ninja, a C compiler, a C++20 compiler, Python 3.9+ and `glslangValidator`.
- For XeSS, also install Meson 0.54+, `curl`, `unzip` and `widl`. `widl` comes with Wine, or with `mingw-w64-tools` on Ubuntu.
- Install SDL2, SPIR-V and Vulkan development headers (including `vk_layer.h`, `VK_AMD_anti_lag` and `VK_KHR_compute_shader_derivatives`), plus [volk](https://github.com/zeux/volk) **with both `volk.c` and `volk.h`**. The Vulkan headers in Ubuntu 24.04 (1.3.275) are too old; use current [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers).

## 2. Build outside the game folder

Run these commands in a terminal. Keep it open for step 3.

```sh
mkdir -p "$HOME/src/sotr-build"
cd "$HOME/src/sotr-build"
git clone https://github.com/sergen213/sotr-native.git

git clone --filter=blob:none --no-checkout https://github.com/sergen213/etiyami.git
git -C etiyami sparse-checkout set third_party/fidelityfx-sdk tools
git -C etiyami checkout --detach 3234fd6595af35bdf39f3ef3939385d1ba0a867e

git clone --filter=blob:none --no-checkout https://github.com/sergen213/openunderworld.git
git -C openunderworld sparse-checkout set src/render/vk third_party/cortao
git -C openunderworld checkout --detach e307d9e00ce3e2e0898a777eda6ec4938c8ddc3e

git clone https://github.com/auz466/fsr4up-vk.git
git -C fsr4up-vk checkout --detach bef010431d775de1d07e1145d387798ecf84c47b
git clone --filter=blob:none --no-checkout --depth 1 --branch v2.4.0 https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git FidelityFX-SDK-2.4.0
git -C FidelityFX-SDK-2.4.0 checkout HEAD -- Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll

git clone https://github.com/HansKristian-Work/vkd3d-proton.git
git -C vkd3d-proton checkout --detach f5210c14b390d2d8000f5d234a3e4d97b3e6d415
git -C vkd3d-proton submodule update --init --recursive
curl -fLO https://github.com/intel/xess/releases/download/v3.0.2/XeSS_SDK_3.0.2.zip
unzip -q XeSS_SDK_3.0.2.zip -d XeSS_SDK_3.0.2

cmake -S sotr-native -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
```

CMake builds only the required [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) components and generates `build/ffx/ffx_shader_blobs.cpp` using [ETI Yami](https://github.com/sergen213/etiyami). [OpenUnderworld](https://github.com/sergen213/openunderworld) supplies the Anti-Lag helper and Daniel Isheden’s [CORTAO](https://github.com/theagentd/CORTAO). You don’t need to build either game.

FSR 4 uses the unofficial [fsr4up-vk](https://github.com/auz466/fsr4up-vk) native provider. The build reads the [AMD SDK 2.4.0](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v2.4.0) Vulkan upscaler DLL as data, verifies its hash and embeds the Full INT8 and Lite shaders and models in `sotr-native.so`. FSR 4 needs no Windows DLL at runtime.

The game stays on native Linux and Vulkan. [Intel’s XeSS SDK 3.0.2](https://github.com/intel/xess/releases/tag/v3.0.2) ships the implementation as Windows DLLs, not source code. The companion loads them unchanged without running Wine or Proton. XeSS upscaling uses Vulkan directly. XeSS Frame Generation uses D3D12, so a Linux build of vkd3d-proton translates those calls to Vulkan. [Download the corresponding vkd3d-proton source, submodules, patch and build instructions](https://github.com/sergen213/sotr-native/releases/download/v0.5.0/SOTR-Native-vkd3d-proton-source-0.5.0.tar.xz).

For existing checkouts, set `-DYAMI=/path/to/etiyami`, `-DUNDERWORLD=/path/to/openunderworld`, `-DFSR4UP=/path/to/fsr4up-vk`, `-DFSR4UP_AMD_DLL=/path/to/amd_fidelityfx_upscaler_vk.dll`, `-DVKD3D_PROTON=/path/to/vkd3d-proton` and `-DXESS_SDK=/path/to/XeSS_SDK_3.0.2` as needed. To reuse matching generated FSR 3 shaders, add `-DBLOBS=/absolute/path/to/ffx_shader_blobs.cpp`. The frame interpolation shaders are changed by `fsr3.patch` and always compiled. If CMake can’t find `volk.c`, add `-DVOLK_DIR=/absolute/path/to/volk`.

### Build the installer instead

On x86-64 Linux, also install Qt 6.4+ Widgets and Network with XCB, Wayland and OpenSSL plugins, OpenSSL 3 development files and CLI, `qmake6`, `linuxdeploy`, `file`, `desktop-file-utils` and `appimagetool`. Use a separate build directory so packaging never writes into the game. To build for other distributions, use an older compatible system such as Ubuntu 24.04 rather than a rolling-release host.

```sh
cmake -S sotr-native -B build-appimage -G Ninja -DCMAKE_BUILD_TYPE=Release -DSOTR_BUILD_INSTALLER=ON
cmake --build build-appimage -j4
ctest --test-dir build-appimage --output-on-failure
bash sotr-native/installer/package.sh build-appimage
```

The installer and its SHA-256 checksum appear in `build-appimage/`. For offline packaging, set `APPIMAGE_RUNTIME` to a local x86-64 AppImage type 2 runtime.

To package the optional Decky plugin, use Node 22.18+ and pnpm from `sotr-native/decky/`:

```sh
pnpm install --frozen-lockfile --ignore-scripts
pnpm test
pnpm run zip ../../build-appimage/SOTR-Native-Installer-x86_64.AppImage
```

Maintainers: set a higher project version in `CMakeLists.txt` for each release. Run `bash sotr-native/installer/sign.sh VERSION /path/to/private-key.pem build-appimage/SOTR-Native-Installer-x86_64.AppImage` using the key matching `installer/release-public.pem`. Upload the AppImage, `manifest.txt` and `manifest.sig` together to a stable GitHub release. **Never commit or upload the private key.**

## 3. Install and launch manually

Close the game. In Steam, choose **Manage → Browse local files**. If your library is elsewhere, change `game` below to that folder. Keep the quotes around the path.

```sh
game="$HOME/.local/share/Steam/steamapps/common/Shadow of the Tomb Raider"
install -Dm755 sotr-native/run "$game/bin/sotr-native/run"
install -Dm644 sotr-native/sotr.json "$game/bin/sotr-native/sotr.json"
install -Dm755 sotr-native.so "$game/bin/sotr-native.so"
install -Dm644 -t "$game/bin/sotr-native/xess" XeSS_SDK_3.0.2/{bin/lib{xess,xess_fg,xell}.dll,LICENSE.txt,third-party-programs.txt}
install -Dm755 -t "$game/bin/sotr-native/xess" build/xess/vkd3d/libvkd3d-proton-d3d12core.so
```

Without the last two lines everything except XeSS works.

Paste `./bin/sotr-native/run %command%` into Steam → **Properties → General → Launch Options**. Start the game from Steam. The wrapper can skip Feral’s launcher; look for the new options **in the game**.

## 4. Choose your settings

| In-game menu | What to expect |
| --- | --- |
| **Display → Upscaler**, below AMD FidelityFX CAS | Select **TAA** first, then **FSR 3.1.4**, **FSR 4.1.2 INT8**, **FSR 4.1.2 Lite** or **XeSS**. Lite is AMD’s smaller network: faster than INT8, with slightly less detail. XeSS is made by Intel and also runs on other cards. |
| **Display → Upscaler Quality** | How many pixels the game renders, from **Native AA** (all of them) to **Performance** (a quarter with FSR, a fifth with XeSS). It takes the place of the resolution modifier. AMD and Intel name the same size differently: when you switch the upscaler, the size stays and the name changes. |
| **Display → Frame Generation** | FSR 2x or 3x and XeSS 2x or 4x show one, two or three generated images between two rendered ones, with any upscaler. Enabling it turns on an upscaler, and turning that off turns off frame generation. The more generated images, the fewer rendered ones fit below the display’s refresh rate: 3x and 4x are for fast displays. XeSS 4x needs about 1.3 GB more video memory at 4K than 2x. Menus and loading screens don’t use generated frames. |
| **Display → Low Latency** | **AMD Anti-Lag 2** requires driver support for `VK_AMD_anti_lag`. **Intel XeLL** takes its place with XeSS frame generation. Both aim to reduce input delay when the GPU is the limit. **Off** keeps frame generation and its pacing but disables the vendor's latency limiter. |
| **Graphics → Ray-Traced Shadows** | Requires Vulkan ray queries. **Medium** targets spotlight contact shadows. **High** and **Ultra** also trace nearby sun shadows. Choose **Off** to unlock the original **Shadow Quality** control. |
| **Graphics → Ray-Traced Global Illumination** | Off by default. Light bounces off sunlit ground, walls and lamps and takes on their color, and corners and covered places get darker. It learns a place as you look around, so close-ups in cutscenes change the least. **High** looks further than **Medium**, and **Ultra** traces twice as many rays. [What it costs](docs/performance.md#global-illumination-and-reflections). |
| **Graphics → Ray-Traced Reflections** | Off by default. Wet, polished and metal surfaces also reflect what is outside the picture. Water keeps the game’s own reflections. Works with or without global illumination. |
| **Graphics → Adaptive Ray Tracing** | Off by default. Traces extra shadow rays only where light and shadow meet, uses fewer lamp rays where contacts are short and skips smoothing over several frames. Faster in places with several lamps; shadow edges can differ very slightly. |
| **Graphics → Ambient Occlusion** | Choose **CORTAO** for screen-space contact shading or **BTAO** for the original effect. Neither requires hardware ray tracing. |
| **Graphics → Performance Diagnostics** | Off by default. Writes the time of every frame and GPU pass to `~/.local/state/sotr-native` while you play, about 60 MB per hour. [How to read it](docs/performance.md#how-to-measure-it-yourself). |

FSR 3.1.4 remains the default. Both FSR 4.1.2 choices need Vulkan 1.3, FP16 and INT8 arithmetic, integer dot products, 32-wide compute subgroups, extended storage image formats and linear compute derivatives. If unavailable, the game uses FSR 3.1.4 where supported without erasing your FSR 4 preference. To force that fallback, use `SOTR_FSR4=0 ./bin/sotr-native/run %command%`. The same goes for XeSS and `SOTR_XESS=0`. [What each choice needs](docs/compatibility.md).

On supported hardware, ray-traced shadows start at **High**. Everything else in the Graphics menu that the companion adds starts off, and so do frame generation and Anti-Lag. The game stores the resolution modifier; the companion stores its choices in `$XDG_CONFIG_HOME/sotr-native.conf` (normally `~/.config/sotr-native.conf`). To reset the companion, close the game and rename that file.

## Disable or troubleshoot

- **Return to the stock game:** Restore your previous Steam launch options. If you changed **Upscaler Quality**, set **Upscaler** to **Off** in the game first to restore the previous resolution modifier.
- **Crash when minimizing or resizing, or a black picture with FSR 4.1.2:** Update to 0.3.0 or newer.
- **Window or input problems on Wayland:** Use `SOTR_WAYLAND=0 ./bin/sotr-native/run %command%` to keep the game's original display backend.
- **Startup problems or missing Feral launcher:** Prefix the launch option with `SOTR_STEAM_RUNTIME=1 ` to keep Steam’s runtime instead of using host libraries. To bypass just the layer, use `SOTR_DISABLE=1 ` instead.
- **No new menus:** Check that Steam launches the Linux executable, that `sotr-native.so` sits in `bin/` (not `bin/sotr-native/`), and that `run` is executable. The menu hook checks the executable’s build ID and original functions; an update can prevent it from loading.
- **No XeSS choices:** Check that `bin/sotr-native/xess/` contains `libxess.dll`, `libxess_fg.dll`, `libxell.dll` and `libvkd3d-proton-d3d12core.so`. To restore them, download the installer again and choose **Reinstall**.
- **An option is unavailable:** Support depends on the GPU, driver and presentation format. If you start Steam from a terminal, look for `[SOTR]` lines reporting the swapchain, Anti-Lag support and menu options.

## How it works

- [Performance](docs/performance.md): what was slow, what changed, before and after numbers, and what was tried and left out.
- [Compatibility](docs/compatibility.md): what each feature needs, what happens without it, and switches for troubleshooting.
- [The game's engine](docs/engine.md), [its render passes](docs/passes.md) and [what can be left out](docs/visibility.md).
- [Changelog](CHANGELOG.md)

## Contributing

Improvements are welcome here, as pull requests to this repository. Please don't publish your own version. [CONTRIBUTING.md](CONTRIBUTING.md) explains how.

## Licence

Source-available, all rights reserved. You may use SOTR Native for free, read its code, and fork it to prepare pull requests. You may not sell it, use it commercially, or publish copies or versions of your own. The [LICENSE](LICENSE) has the exact terms. Third-party parts keep their own licences.
