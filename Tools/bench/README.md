# Polyphonic detection benchmark

Measures how well Polyphonic and Dense-chords analysis find the notes of piano and guitar recordings with
exactly known notes, next to Spotify's open-source basic-pitch as a reference.

Data: MIDI with exact notes (Bach chorales, Chopin and Joplin excerpts from the music21 corpus; generated
piano comping with octave bass, block chords, arpeggios; guitar strums with 10-40 ms string stagger and
fingerpicking of open and barre voicings) rendered by fluidsynth with the FluidR3 GM soundfont (sampled
pianos, nylon / steel / electric guitars). Each clip is dry, with reverb + chorus, or with mild noise
(30 dB SNR). 79 clips of ~15 s, split dev / test by piece: tune on dev, report test.

Metrics (pooled over clips): note precision / recall / F with mir_eval (onset only, 50 ms, 50 cents);
frame F on 10 ms frames; oct% = detected notes that are wrong but one or two octaves from a played note.

## Setup (Linux)

    apt-get install -y fluidsynth fluid-soundfont-gm
    pip install music21 pretty_midi mir_eval scipy numpy
    pip install --no-deps basic-pitch && pip install onnxruntime librosa resampy   # reference only

## Run

    python3 Tools/bench/gen_data.py /home/claude/bench_data          # ~1 min, deterministic
    Tools/bench/build.sh . /home/claude/bench_data/nf_detect          # standalone detector, no JUCE
    python3 Tools/bench/run_bench.py --bin /home/claude/bench_data/nf_detect --tag mine --split test [--basic-pitch]

Outputs are cached per tag in `bench_data/out/<tag>/`; use a new tag after changing the detector.
`--split dev` for tuning, `-v` for per-clip scores, `--extra sens=0.75` for the editor's detection sensitivity
(0..1, default 0.5), `--extra classic` for the classical detector (`psens=X` sets its internal sensitivity).

## basic-pitch port

The default detector is a C++ port of basic-pitch (`Source/dsp/BasicPitch.*`, Apache-2.0, Spotify AB).

    pip install onnx                                                       # for the exporter only
    python3 Tools/bench/export_basic_pitch_weights.py                      # regenerates Source/dsp/BasicPitchWeights.*
    python3 Tools/bench/validate_basic_pitch.py /home/claude/demo_dl/waltz20.f32 /home/claude/bench_data/p_joplin1.f32 ...

The exporter checks the ONNX graph's structure before writing the weights. The validator runs nmp.onnx with
onnxruntime and the port (`bp_harness.cpp`) on the same 22050 Hz audio and requires the note, onset and contour
posteriorgrams to agree within 1e-3 (they agree within ~2e-4), then compares note events with `predict()`.

Test split, 39 clips (note F / P / R; sensitivity 0.5 = basic-pitch's own thresholds):

| detector | piano F | guitar F | all F | P | R |
|---|---|---|---|---|---|
| classical (before) | 0.706 | 0.610 | 0.656 | 0.672 | 0.642 |
| model, sensitivity 0.25 | 0.702 | 0.696 | 0.699 | 0.918 | 0.565 |
| model, sensitivity 0.5 (default) | 0.777 | 0.672 | 0.718 | 0.647 | 0.806 |
| model, sensitivity 0.75 | 0.783 | 0.617 | 0.689 | 0.584 | 0.841 |
| model, sensitivity 1 (all candidates) | 0.728 | 0.538 | 0.618 | 0.486 | 0.846 |
| basic-pitch 0.4.0 `predict()` | 0.771 | 0.666 | 0.712 | 0.642 | 0.800 |

The default is slightly above basic-pitch because note times are exact (basic-pitch's `model_frames_to_time`
approximates where its overlapping windows join, up to ~10 ms off) and notes start one model frame earlier
(the onset frame's centre is ~6 ms after the attack on average).
