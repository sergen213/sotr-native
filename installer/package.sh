#!/usr/bin/env bash
# Usage: bash installer/package.sh <SOTR_BUILD_INSTALLER build directory>
set -euo pipefail
src=$(cd -- "$(dirname -- "$0")" && pwd)
build=$(cd -- "${1:?Pass the installer build directory}" && pwd)
appdir=$(mktemp -d "$build/AppDir.XXXXXXXX")
trap 'rm -rf -- "$appdir"' EXIT
export APPIMAGE_EXTRACT_AND_RUN=1
name=SOTR-Native-Installer-x86_64.AppImage
cmake --install "$build" --prefix "$appdir" --strip
cd "$appdir"
test -x usr/bin/sotr-native-installer && test -s usr/share/sotr-native/sotr-native.so || {
    echo 'Configure with -DSOTR_BUILD_INSTALLER=ON and build first.' >&2
    exit 1
}
plugins=$(qmake6 -query QT_INSTALL_PLUGINS)
for lib in "$plugins"/platforms/libq{xcb,wayland*}.so "$plugins"/wayland-shell-integration/libxdg-shell.so \
           "$plugins"/wayland-decoration-client/*.so "$plugins"/wayland-graphics-integration-client/libqt-plugin-wayland-egl.so \
           "$plugins"/tls/libqopensslbackend.so; do
    [[ -f $lib ]] || continue
    install -Dm755 "$lib" "usr/lib/qt6/plugins/${lib#"$plugins"/}"
done
plugins=usr/lib/qt6/plugins
if [[ ! -f $plugins/platforms/libqxcb.so || ! -f $plugins/tls/libqopensslbackend.so ]] ||
   ! compgen -G "$plugins/platforms/libqwayland*.so" >/dev/null; then
    echo 'Missing Qt XCB, Wayland or OpenSSL plugin.' >&2
    exit 1
fi
printf '[Paths]\nPrefix = ..\nPlugins = lib/qt6/plugins\n' > usr/bin/qt.conf
# The Vulkan layer runs in the game, not under the installer’s Qt library path.
NO_STRIP=1 linuxdeploy --appdir "$appdir" --deploy-deps-only "$appdir/usr/bin" \
    --deploy-deps-only "$appdir/$plugins" --exclude-library 'libstdc++*' --exclude-library 'libgcc_s*' \
    --desktop-file usr/share/applications/sotr-native.desktop \
    --icon-file usr/share/icons/hicolor/256x256/apps/sotr-native.png --custom-apprun "$src/AppRun"

# Include the build distribution's notices for the shared libraries in the AppImage.
if command -v dpkg-query >/dev/null; then
    for lib in usr/lib/*.so*; do
        pkg=$(dpkg-query -S "*/${lib##*/}" 2>/dev/null | sed -n '1s/:.*//p' || true)
        if [[ -n $pkg && -f /usr/share/doc/$pkg/copyright ]]; then
            install -Dm644 "/usr/share/doc/$pkg/copyright" "usr/share/doc/$pkg/copyright"
        fi
    done
    install -Dm644 /usr/share/common-licenses/{LGPL-3,GPL-3,Apache-2.0} -t usr/share/common-licenses
fi
# Intel's DLLs may only be passed on unchanged.
sdk=$(sed -n 's/^XESS_SDK:PATH=//p' "$build/CMakeCache.txt")
for dll in libxess libxess_fg libxell; do
    cmp "$sdk/bin/$dll.dll" "usr/share/sotr-native/xess/$dll.dll"
done
(cd usr/share/sotr-native && sha256sum sotr-native.so sotr.json run xess/* > SHA256SUMS)
cd "$build"
runtime=()
if [[ -n ${APPIMAGE_RUNTIME:-} ]]; then runtime=(--runtime-file "$APPIMAGE_RUNTIME"); fi
# Installed updaters up to 0.4.0 give a download two minutes: every megabyte costs players with a slow line their update.
squash=()
for option in -b 1M -Xcompression-level 22; do squash+=(--mksquashfs-opt "$option"); done
ARCH=x86_64 appimagetool --no-appstream "${runtime[@]}" "${squash[@]}" "$appdir" "$name"
sha256sum "$name" > "$name.sha256"
printf 'Installer: %s/%s\n' "$build" "$name"
