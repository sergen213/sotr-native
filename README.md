# sotr-native

An unofficial Vulkan layer for Feral Interactive’s **native Linux Steam release** of [Shadow of the Tomb Raider](https://store.steampowered.com/app/750920/). It adds FSR 3.1.4, frame generation, AMD Anti-Lag 2, ray-traced shadows and CORTAO to the game’s own menus.

You need an installed copy of the game. This is not a game port, a Proton mod or a recreation of the Windows renderer. It contains no game files. The shadow effects differ from the Windows version.

## 1. Prepare your system

- Use x86-64 Linux with a Vulkan 1.2 or newer driver. In Steam → **Properties → Compatibility**, don’t force Proton.
- Install Git, CMake 3.22+, Ninja, a C compiler, a C++20 compiler, Python 3.9+ and `glslangValidator`.
- Install SDL2, SPIR-V and Vulkan development headers (including `vk_layer.h` and `VK_AMD_anti_lag`), plus [volk](https://github.com/zeux/volk) **with both `volk.c` and `volk.h`**.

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

cmake -S sotr-native -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
```

CMake builds only the required [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) components and generates `build/ffx/ffx_shader_blobs.cpp` using [ETI Yami](https://github.com/sergen213/etiyami). [OpenUnderworld](https://github.com/sergen213/openunderworld) supplies the Anti-Lag helper and Daniel Isheden’s [CORTAO](https://github.com/theagentd/CORTAO). You don’t need to build either game.

For existing checkouts, add `-DYAMI=/absolute/path/to/etiyami` and `-DUNDERWORLD=/absolute/path/to/openunderworld` to the configure command. To reuse matching generated shaders instead of running Python, add `-DBLOBS=/absolute/path/to/ffx_shader_blobs.cpp`. If CMake can’t find `volk.c`, add `-DVOLK_DIR=/absolute/path/to/volk`.

## 3. Install and launch

Close the game. In Steam, choose **Manage → Browse local files**. If your library is elsewhere, change `game` below to that folder. Keep the quotes around the path.

```sh
game="$HOME/.local/share/Steam/steamapps/common/Shadow of the Tomb Raider"
install -Dm755 sotr-native/run "$game/bin/sotr-native/run"
install -Dm644 sotr-native/sotr.json "$game/bin/sotr-native/sotr.json"
install -Dm755 sotr-native.so "$game/bin/sotr-native.so"
printf '"%s/bin/sotr-native/run" %%command%%\n' "$game"
```

Copy the **line printed by `printf`**, including the quotes and `%command%`, into Steam → **Properties → General → Launch Options**. Start the game from Steam. The wrapper can skip Feral’s launcher; look for the new options **in the game**.

## 4. Choose your settings

| In-game menu | What to expect |
| --- | --- |
| **Display**, below AMD FidelityFX CAS | Select **TAA** for FSR and frame generation. While **AMD FSR 3.1.4** is on, use **FSR Quality** instead of the resolution modifier. **Native AA** renders at full resolution. |
| **Display → Frame Generation** | Enabling it turns on FSR. Turning off FSR turns off frame generation. Menus and loading screens don’t use generated frames. |
| **Display → AMD Anti-Lag 2** | Requires driver support for `VK_AMD_anti_lag` and a compatible game input hook. |
| **Graphics → Ray-Traced Shadows** | Requires Vulkan ray queries. **Medium** targets spotlight contact shadows. **High** and **Ultra** also trace nearby sun shadows. Choose **Off** to unlock the original **Shadow Quality** control. |
| **Graphics → Ambient Occlusion** | Choose **CORTAO** for screen-space contact shading or **BTAO** for the original effect. Neither requires hardware ray tracing. |

On supported hardware, the initial settings request FSR and **High** ray-traced shadows. Frame generation, Anti-Lag and CORTAO start off. The game stores the resolution modifier; the companion stores its choices in `$XDG_CONFIG_HOME/sotr-native.conf` (normally `~/.config/sotr-native.conf`). To reset the companion, close the game and rename that file.

## Disable or troubleshoot

- **Return to the stock game:** Restore your previous Steam launch options. If you changed FSR Quality, turn FSR off in the game first to restore the previous resolution modifier.
- **Startup problems or missing Feral launcher:** Prefix the launch option with `SOTR_STEAM_RUNTIME=1 ` to keep Steam’s runtime instead of using host libraries. To bypass just the layer, use `SOTR_DISABLE=1 ` instead.
- **No new menus:** Check that Steam launches the Linux executable, that `sotr-native.so` sits in `bin/` (not `bin/sotr-native/`), and that `run` is executable. The menu hook checks the executable’s build ID and original functions; an update can prevent it from loading.
- **An option is unavailable:** Support depends on the GPU, driver and presentation format. If you start Steam from a terminal, look for `[SOTR]` lines reporting the swapchain, Anti-Lag support and menu options.
