#!/bin/bash
# D3D12 for Intel's DLLs: vkd3d-proton (LGPL-2.1) as a native Linux library, at one commit and with d3d12.patch.
#   build-vkd3d.sh <folder> [source tree]
# <folder> becomes: libvkd3d-proton-d3d12core.so (stripped, to be shipped beside sotr-native.so), include/ and
# source/, the patched source. The source tree has to be at the commit, submodules included; without one it is cloned.
# Needs: git, patch, meson 0.54+, ninja, gcc and g++, python3, glslangValidator, and widl from Wine or from
# mingw-w64-tools. Neither Wine's headers nor a Windows compiler.
set -euo pipefail
commit=f5210c14b390d2d8000f5d234a3e4d97b3e6d415
patch=$(dirname "$(realpath "$0")")/d3d12.patch
[[ $# -ge 1 ]] || { sed -n '2,8p' "$0"; exit 2; }
mkdir -p "$1"; out=$(realpath "$1"); tree=${2:-}
rm -rf "$out"/{source,build,include,widl.ini,libvkd3d-proton-d3d12core.so}
if [[ ! $tree ]]; then
    tree=$out/clone
    [[ -d $tree ]] || git clone https://github.com/HansKristian-Work/vkd3d-proton "$tree"
    git -C "$tree" checkout -q $commit
    git -C "$tree" submodule update --init --recursive
fi
[[ $(git -C "$tree" rev-parse HEAD) == "$commit" ]] || { echo "$tree is not at commit $commit" >&2; exit 1; }
mkdir "$out/source"
(cd "$tree" && cp -r include khronos libs programs subprojects meson.build meson_options.txt vkd3d_build.h.in vkd3d_version.h.in "$out/source")
patch --batch --fuzz=0 -p1 -d "$out/source" -i "$patch"
native=()
if ! command -v widl widl-stable > /dev/null; then
    printf '[binaries]\nwidl = '"'%s'\n" "$(command -v x86_64-w64-mingw32-widl)" > "$out/widl.ini"
    native=(--native-file "$out/widl.ini")
fi
# The C++ library goes inside: the game may run with an older one than this was built with.
meson setup --buildtype release "${native[@]}" -Dcpp_link_args="-static-libstdc++ -static-libgcc" "$out/build" "$out/source"
ninja -j6 -C "$out/build"
mkdir "$out/include"
cp "$out"/build/include/*.h "$out"/source/include/*.h "$out/include"
strip -o "$out/libvkd3d-proton-d3d12core.so" "$out/build/libs/d3d12core/libvkd3d-proton-d3d12core.so"
echo "Built $out/libvkd3d-proton-d3d12core.so, needs $(objdump -T "$out/libvkd3d-proton-d3d12core.so" | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1)"
