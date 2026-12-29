#!/bin/bash
# Build a local Finder app with the reference-board ROMs and optional boot media.
set -euo pipefail

fail() {
    printf '%s\n' "$*" >&2
    exit 1
}

[[ $(uname -s) = Darwin ]] || fail 'This script requires macOS.'
[[ $# -le 1 ]] || fail "Usage: $0 [boot-floppy.img]"
floppy=
if [[ $# -eq 1 ]]; then
    [[ -f $1 && -r $1 ]] || fail "Cannot read floppy image: $1"
    floppy=$(cd -- "$(dirname -- "$1")" && pwd -P)/$(basename -- "$1")
    bytes=$(stat -Lf %z "$floppy")
    (( bytes >= 512 && bytes % 512 == 0 )) || fail "Invalid floppy image size: $bytes bytes"
fi

cd -- "$(dirname -- "$0")/.."
bios=assets/bios/EP-ZXA.bin
vga=assets/vga/S3Trio64_1_14-04.bin
[[ -r $bios && $(stat -Lf %z "$bios") -eq 262144 ]] || fail "Supply the 256 KiB BIOS at $bios (see docs/macos.md)."
[[ -r $vga && $(stat -Lf %z "$vga") -eq 32768 ]] || fail "Supply the 32 KiB S3 ROM at $vga (see docs/macos.md)."

cmake --preset macos-release
cmake --build --preset macos-release --parallel --target oldbox

build=build/macos
mkdir -p temp
stage=$(mktemp -d temp/oldbox-app.XXXXXXXX)
trap 'rm -rf -- "$stage"' EXIT
app=$stage/OldBox.app
contents=$app/Contents
resources=$contents/Resources
frameworks=$contents/Frameworks
executable=$contents/MacOS/oldbox
mkdir -p "$contents/MacOS" "$resources" "$frameworks"
install -m 755 "$build/oldbox" "$executable"
install -m 644 "$build/OldBox-Info.plist" "$contents/Info.plist"
install -m 444 "$bios" "$vga" "$resources/"
install -m 444 assets/audio/1mgm.sf2 "$resources/"
mkdir -p "$resources/fonts"
install -m 444 assets/fonts/PTSans-Regular.ttf assets/fonts/PTSans-Bold.ttf \
    assets/fonts/SawarabiGothic-Regular.ttf "$resources/fonts/"
if [[ -n $floppy ]]; then
    install -m 444 "$floppy" "$resources/boot.img"
fi

linked_libraries() {
    otool -L "$1" | sed -nE 's/^[[:space:]]+(.*) \(compatibility version .*/\1/p'
}

sdl=$(linked_libraries "$executable" | sed -nE '/\/libSDL3[^/]*\.dylib$/p')
if [[ -n $sdl ]]; then
    [[ $sdl = /* && -f $sdl ]] || fail "Cannot locate the linked SDL3 library: $sdl"
    name=$(basename -- "$sdl")
    install -m 755 "$sdl" "$frameworks/$name"
    install_name_tool -id "@rpath/$name" "$frameworks/$name"
    install_name_tool -change "$sdl" "@executable_path/../Frameworks/$name" "$executable"
    codesign --force --sign - "$frameworks/$name"
fi

# Refuse a package that would still need non-system libraries from the build host.
check_libraries() {
    local libraries library
    libraries=$(linked_libraries "$1")
    while IFS= read -r library; do
        case $library in
            /usr/lib/*|/System/Library/*) ;;
            "$2") ;;
            *) fail "Unbundled dependency in $1: $library" ;;
        esac
    done <<< "$libraries"
}
if [[ -n $sdl ]]; then
    check_libraries "$frameworks/$name" "@rpath/$name"
    check_libraries "$executable" "@executable_path/../Frameworks/$name"
else
    check_libraries "$executable" ''
fi

plutil -lint "$contents/Info.plist"
codesign --force --sign - "$app"
codesign --verify --deep --strict "$app"

# Replace the build output only after the new bundle has passed validation.
rm -rf -- "$build/OldBox.app"
mv -- "$app" "$build/OldBox.app"
printf 'Built %s/%s/OldBox.app\n' "$PWD" "$build"
