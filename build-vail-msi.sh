#!/usr/bin/env bash
# Builds weaselway-vail.msi from a built weaselway-vail.exe with wixl
# (msitools), for example:
#   nix build .#sdl-freerdp
#   nix shell --inputs-from . nixpkgs#msitools -c ./build-vail-msi.sh 1.6.0 result/bin out.msi
# A newer VERSION upgrades an installed MSI.
set -euo pipefail

if [ $# -ne 3 ]; then
  echo "usage: $0 VERSION DIR-WITH-weaselway-vail.exe OUT.msi" >&2
  exit 2
fi
version=$1 bin=$2 out=$3
here=$(cd "$(dirname "$0")" && pwd)

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
cp "$bin/weaselway-vail.exe" "$stage/"
: > "$stage/weaselway-vail.log"

wixl -a x64 --ext ui -D Version="$version" -D Bin="$stage" -o "$out" \
  "$here/client/SDL/SDL3/weaselway-vail.wxs"
