#!/usr/bin/env bash
# Regenerates clip.ivf, the svg_video example's video: clip.svg rendered with Donner at 320x180,
# 24 frames per second for 48 frames, then encoded once to AV1 in an IVF container with aomenc.
#
# The encode is an offline step because no AV1 encoder is practical as a Bazel dependency; the
# decode, render and test steps are hermetic. Run from the repository root:
#
#   examples/svg_video/make_clip.sh <scratch-dir>
#
# The committed clip was produced on macOS arm64 with aomenc from libaom 3.14.1 ("AOMedia Project
# AV1 Encoder 3.14.1"), rendering the frames with the default TinySkia backend.
#
# Settings:
#   --lag-in-frames=0       no hidden reference frames, so every IVF frame shows exactly one picture
#   --kf-max-dist=48        one key frame for the clip
#   --end-usage=q, --cq-level=30, --cpu-used=6, --threads=1
#                           constant quality, single-threaded so the output is reproducible
#   --color-primaries, --transfer-characteristics, --matrix-coefficients=bt709
#                           the frames are BT.709 limited range, as the example converts back
set -euo pipefail

scratch="${1:?usage: make_clip.sh <scratch-dir>}"
mkdir -p "${scratch}"
frames="$(cd "${scratch}" && pwd)/clip.y4m"

# BAZEL may name a bazel command with startup options.
${BAZEL:-bazel} run //examples:svg_video_clip_frames -- examples/svg_video/clip.svg "${frames}"
aomenc --ivf --passes=1 --end-usage=q --cq-level=30 --cpu-used=6 --threads=1 \
  --lag-in-frames=0 --kf-max-dist=48 \
  --color-primaries=bt709 --transfer-characteristics=bt709 --matrix-coefficients=bt709 \
  --limit=48 -o examples/svg_video/clip.ivf "${frames}"
ls -l examples/svg_video/clip.ivf
