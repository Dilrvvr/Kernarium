#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
CDPATH= cd -- "$(dirname -- "$0")"

encode() {
	ffmpeg -hide_banner -loglevel error -y -filter_complex_threads 1 \
		-f lavfi -i 'testsrc2=size=192x128:rate=16' \
		-f lavfi -i 'mandelbrot=size=160x96:rate=16:start_scale=3:end_scale=0.4:end_pts=32' \
		-filter_complex 'overlay=(W-w)/2:(H-h)/2,format=yuv420p' \
		-frames:v 16 -g 16 -threads 2 "$@" -f ivf
}

encode -c:v libvpx-vp9 -deadline good -cpu-used 2 -lag-in-frames 0 -crf 30 -b:v 0 vp9.ivf
encode -c:v libsvtav1 -preset 8 -svtav1-params lp=2 -crf 30 av1.ivf
