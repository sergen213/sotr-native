#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
umask 077

name=SOTR-Native-Installer-x86_64.AppImage
if (( $# != 3 )); then
    echo "Usage: $0 VERSION PRIVATE_KEY /path/to/$name" >&2
    exit 2
fi
version=$1 key=$2 image=$3
number='(0|[1-9][0-9]{0,8})'
if [[ ! $version =~ ^$number\.$number\.$number$ || ${image##*/} != "$name" || ! -f $image || ! -s $image ]]; then
    echo "Expected a stable MAJOR.MINOR.PATCH version and nonempty $name" >&2
    exit 2
fi
if (( $(stat -Lc %s -- "$image") > 256 * 1024 * 1024 )); then
    echo 'AppImage exceeds the 256 MiB update limit' >&2
    exit 2
fi
public=$(dirname -- "$0")/release-public.pem
dir=$(dirname -- "$image")
if [[ $key -ef $dir/manifest.txt || $key -ef $dir/manifest.sig ]]; then
    echo 'Signing key conflicts with output path' >&2
    exit 2
fi
stage=$(mktemp -d -- "$dir/.sign-XXXXXXXX")
trap 'rm -f -- "$stage/manifest.txt" "$stage/manifest.sig"; rmdir -- "$stage"' EXIT
hash=$(sha256sum < "$image")
printf '%s %s %s\n' "$name" "$version" "${hash%% *}" > "$stage/manifest.txt"
openssl pkeyutl -sign -rawin -inkey "$key" -in "$stage/manifest.txt" -out "$stage/manifest.sig"
openssl pkeyutl -verify -rawin -pubin -inkey "$public" -in "$stage/manifest.txt" -sigfile "$stage/manifest.sig"
[[ $(stat -c %s -- "$stage/manifest.sig") == 64 ]]
mv -fT -- "$stage/manifest.sig" "$dir/manifest.sig"
mv -fT -- "$stage/manifest.txt" "$dir/manifest.txt"
