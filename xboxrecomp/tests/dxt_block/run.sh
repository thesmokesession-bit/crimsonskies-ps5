#!/bin/sh
# DXT block decoder vs per-texel decoder. Prints DXT_BLOCK_OK.
d=$(cd "$(dirname "$0")" && pwd); o=${TMPDIR:-/tmp}/dxt_block.$$
cc -O2 -w -I"$d/../../src/d3d" -o "$o" "$d/test_main.c" && "$o"
