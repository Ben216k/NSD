#!/bin/bash
# SPDX-License-Identifier: MIT
# Tests the dumper's USB code on exFAT images. It needs macOS, whose fsck_exfat then checks them.
#   tests/usb_drive.sh [file to dump]
set -eu
cd "$(dirname "$0")/.."
T=$(mktemp -d)
trap 'rm -rf "${T:?}"' EXIT
FATFS=third_party/fatfs
cc -std=gnu11 -Wall -Wextra -g -O1 -fsanitize=address,undefined -o "$T/usb" tests/usb_drive.c dumper/source/{stage,usb_disk,usb_drive}.c $FATFS/ff.c $FATFS/ffunicode.c

FILE=${1:-$T/random.nsd}
[ $# -gt 0 ] || head -c 210000003 /dev/urandom > "$FILE"
SIZE=$(stat -f %z "$FILE")
MB=$((SIZE * 3 / 1000000 + 100))
NAME="It's a Test! & more [0400000000000000][v1.0].nsd"

attach() { hdiutil attach -nobrowse -noverify "$1" 2>/dev/null | grep /Volumes/ | grep -i "Windows_NTFS\|Basic Data\|^/dev/disk[0-9]*[[:space:]]*/Vol\|exfat" | tail -1; }
make() {  # name, layout
    hdiutil create -quiet -size "${MB}m" -fs ExFAT -volname "NSD$RANDOM" -layout "$2" -type UDIF "$T/$1.dmg"
    local mount; mount=$(attach "$T/$1.dmg" | sed 's/.*\(\/Volumes\/\)/\1/')
    mkdir "$mount/keep"
    for i in 1 2 3 4; do head -c $((i * 700001)) /dev/urandom > "$mount/keep/$i"; done
    if [ "$1" = pieces ]; then  # leaves only gaps
        head -c 40000000 /dev/zero > "$T/fill"
        for i in $(seq $((MB / 42))); do cp "$T/fill" "$mount/fill$i" 2>/dev/null || true; done
        for i in $(seq 1 2 $((MB / 42))); do rm -f "$mount/fill$i"; done
    fi
    (cd "$mount" && shasum keep/*) > "$T/$1.sums"
    hdiutil detach -quiet "$mount"
}
after() {
    local line mount disk; line=$(attach "$T/$1.dmg"); mount=/Volumes/${line#*/Volumes/}; disk=$(echo "$line" | cut -d' ' -f1)
    (cd "$mount" && shasum -c --quiet "$T/$1.sums") && echo "  the other files are the same"
    if [ "$2" = whole ]; then cmp "$FILE" "$mount/nsd-dump/$NAME" && echo "  the dump is the same"; fi
    ls "$mount/nsd-dump" | sed 's/^/  has: /'
    [ "$2" != whole ] || [ "$(date -r "$mount/nsd-dump/$NAME" +%Y%m%d)" = "$(date +%Y%m%d)" ] || echo "  WRONG: its date"
    diskutil quiet unmount "$mount"
    fsck_exfat -n "$disk" 2>&1 | tail -1 | sed 's/^/  /'
    hdiutil detach -quiet "${disk%s[0-9]*}"
}
dump() { "$T/usb" "$T/$1.dmg" "$FILE" "$NAME" "$2" ${3:-} > "$T/log" || true; grep -E "WRONG|Sanitizer|runtime|piece|^dumped|^failed|^refused" "$T/log" | sed 's/^/  /'; }

for layout in GPTSPUD MBRSPUD NONE; do
    echo "== $layout"
    make $layout $layout
    dump $layout $((SIZE * 2))
    after $layout whole
done
echo "== again, over the first"; dump NONE $((SIZE * 2)); after NONE whole
echo "== only small pieces are free"; make pieces GPTSPUD; dump pieces $((SIZE * 2)); after pieces whole
echo "== the file is larger than its first piece"; make outgrown GPTSPUD; dump outgrown $((SIZE / 3)); after outgrown whole
echo "== the drive goes away, then it is used again"; dump MBRSPUD $((SIZE * 2)) 300; after MBRSPUD whole; dump MBRSPUD $((SIZE * 2)); after MBRSPUD whole
