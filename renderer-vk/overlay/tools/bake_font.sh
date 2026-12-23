#!/bin/sh
# Re-bake overlay_font.h from fonts/ (host tool, cc). Deterministic: same fonts -> same header.
set -e
cd "$(dirname "$0")/.."
cc -O2 -w -o /tmp/ov_bake_font tools/bake_font.c -lm
/tmp/ov_bake_font "${1:-overlay_font.h}" fonts/Limelight-Regular.ttf 48 fonts/JosefinSans-Regular.ttf 32 fonts/JosefinSans-SemiBold.ttf 32
