#!/bin/sh
# Builds the standalone detector harness from a source tree (default: this repository).
# usage: build.sh [repo_root] [output_binary]
ROOT=${1:-$(cd "$(dirname "$0")/../.." && pwd)}
OUT=${2:-/home/claude/bench_data/nf_detect}
S=$ROOT/Source
g++ -O3 -DNDEBUG -std=c++17 -I"$S" "$(dirname "$0")/nf_detect.cpp" "$S/dsp/Poly.cpp" "$S/dsp/PolyAssign.cpp" \
    "$S/dsp/BasicPitch.cpp" "$S/dsp/BasicPitchWeights.cpp" "$S/dsp/FFT.cpp" "$S/dsp/Analysis.cpp" \
    "$S/dsp/PitchDetector.cpp" "$S/model/NoteModel.cpp" "$S/model/Scale.cpp" -o "$OUT"
