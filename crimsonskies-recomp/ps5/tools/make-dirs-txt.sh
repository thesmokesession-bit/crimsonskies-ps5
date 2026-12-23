#!/usr/bin/env bash
# Writes dirs.txt into a PS5 title folder: the folder listing that ps5-posix.c answers
# a refused opendir from, when the console will not list a folder for a title.
#
#   make-dirs-txt.sh <title-folder> [folder-inside-it]
#
# Lines are "<folder relative to the title folder>\t<name>\t<d|f>", plus one line for
# the listed folder itself with an empty parent. That is the format jsrf-ps5 writes
# while it unpacks its disc image; the reader here is ps5-posix.c (__wrap_opendir).
#
# Nothing in this build depends on it while the platform layer's opendir keeps working
# (it is tried first, see ps5-posix.c), and on a console where it does work this file is
# simply unused. If the contents of the listed folder change on the console, run this
# again: a stale listing answers a listing, not a stat.
set -euo pipefail

title=${1:?usage: make-dirs-txt.sh <title-folder> [folder-inside-it]}
rel=${2:-dump}
[ -d "$title" ] || { echo "make-dirs-txt.sh: no $title" >&2; exit 2; }
[ -d "$title/$rel" ] || { echo "make-dirs-txt.sh: no $title/$rel -- nothing listed" >&2; exit 2; }

part="$title/dirs.txt.part"
out="$title/dirs.txt"
{
    printf '\t%s\td\n' "$rel"
    # -print0 would be safer for names with newlines; disc filenames do not have them,
    # and the reader splits on tabs and newlines anyway.
    ( cd "$title" && find "$rel" -mindepth 1 | LC_ALL=C sort ) |
    while IFS= read -r path; do
        parent=${path%/*}
        name=${path##*/}
        if [ -d "$title/$path" ]; then kind=d; else kind=f; fi
        printf '%s\t%s\t%s\n' "$parent" "$name" "$kind"
    done
} > "$part"
mv -f "$part" "$out"
echo "make-dirs-txt.sh: $out ($(wc -l < "$out" | tr -d ' ') entries under $rel/)"
