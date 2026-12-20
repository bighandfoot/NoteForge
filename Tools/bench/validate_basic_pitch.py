#!/usr/bin/env python3
"""Checks NoteForge's C++ port of basic-pitch (Source/dsp/BasicPitch.cpp) against basic-pitch itself.

1. Posteriorgrams: the same 22050 Hz audio (resampled by librosa, as basic-pitch does) through onnxruntime
   (basic-pitch's run_inference with nmp.onnx) and through the port; max abs difference of note, onset and
   contour must be below 1e-3.
2. Note events: basic-pitch's predict() vs the port's note creation, (a) on that same 22050 Hz audio: start/end
   frame, pitch and pitch bends should be identical, amplitude equal to ~1e-4; (b) from the 44.1 kHz file with
   the port's own resampler, as the plugin runs it: nearly identical.

usage: validate_basic_pitch.py [--harness bp_harness] clip.f32 ...   (mono float32, 44.1 kHz)
The harness is built from this tree if --harness is not given.
"""
import argparse, os, subprocess, sys, tempfile, contextlib, io
import numpy as np

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.join(here, '..', '..')
ap = argparse.ArgumentParser()
ap.add_argument('clips', nargs='+')
ap.add_argument('--harness')
args = ap.parse_args()

work = tempfile.mkdtemp()
harness = args.harness
if not harness:
    harness = os.path.join(work, 'bp_harness')
    src = os.path.join(root, 'Source')
    subprocess.run(['g++', '-O3', '-DNDEBUG', '-std=c++17', '-I' + src, os.path.join(here, 'bp_harness.cpp'),
                    os.path.join(src, 'dsp', 'BasicPitch.cpp'), os.path.join(src, 'dsp', 'BasicPitchWeights.cpp'),
                    '-o', harness], check=True)

with contextlib.redirect_stderr(io.StringIO()):
    import librosa
    from scipy.io import wavfile
    from basic_pitch import ICASSP_2022_MODEL_PATH
    from basic_pitch.inference import Model, run_inference, predict
    from basic_pitch.note_creation import model_frames_to_time
    from basic_pitch.constants import AUDIO_SAMPLE_RATE

model = Model(ICASSP_2022_MODEL_PATH)
worst = {'note': 0.0, 'onset': 0.0, 'contour': 0.0}
ok = True


def harness_notes(path, rate):
    out = subprocess.run([harness, 'notes', path, str(rate)], capture_output=True, text=True, check=True).stdout
    ev = []
    for line in out.splitlines():
        head, bends = line.split('|')
        s, e, p, a = head.split()
        ev.append((int(s), int(e), int(p), float(a), [int(b) for b in bends.split()]))
    return ev


def compare_events(ref, mine, n_frames, label):
    """ref: predict() events (times); mine: frame events. Matched on (start time, end time, pitch)."""
    t = model_frames_to_time(n_frames + 1)
    key = lambda s, e, p: (round(float(s), 4), round(float(e), 4), int(p))
    rk = {key(s, e, p): (a, b) for s, e, p, a, b in ref}
    mk = {key(t[s], t[e], p): (a, b) for s, e, p, a, b in mine}
    common = set(rk) & set(mk)
    damp = max([abs(rk[k][0] - mk[k][0]) for k in common] or [0.0])
    bends_same = sum(1 for k in common if list(rk[k][1] or []) == list(mk[k][1]))
    print(f'    {label}: basic-pitch {len(rk)} notes, port {len(mk)}, identical {len(common)} '
          f'(only basic-pitch {len(set(rk) - set(mk))}, only port {len(set(mk) - set(rk))}), '
          f'max amplitude diff {damp:.1e}, same pitch bends {bends_same}/{len(common)}')
    return len(common), len(rk), len(mk)


for clip in args.clips:
    name = os.path.splitext(os.path.basename(clip))[0]
    y44 = np.fromfile(clip, np.float32)
    wav = os.path.join(work, name + '.wav')
    wavfile.write(wav, 44100, y44)
    with contextlib.redirect_stdout(io.StringIO()):
        ref = run_inference(wav, model)                       # onnxruntime, unwrapped like predict()
        _, _, ref_events = predict(wav, model)
    y22, _ = librosa.load(wav, sr=AUDIO_SAMPLE_RATE, mono=True)  # exactly what basic-pitch fed the model
    f22 = os.path.join(work, name + '_22k.f32')
    y22.astype(np.float32).tofile(f22)
    outp = os.path.join(work, name + '_post.f32')
    subprocess.run([harness, 'model', f22, outp], check=True, capture_output=True)
    v = np.fromfile(outp, np.float32)
    T = int(v[0]); v = v[1:]
    mine = {'note': v[:T * 88].reshape(T, 88), 'onset': v[T * 88:T * 176].reshape(T, 88), 'contour': v[T * 176:].reshape(T, 264)}
    print(f'{name}: {len(y44) / 44100:.1f} s, {T} frames')
    line = []
    for k in ('note', 'onset', 'contour'):
        assert ref[k].shape == mine[k].shape, (k, ref[k].shape, mine[k].shape)
        d = float(np.abs(ref[k] - mine[k]).max())
        worst[k] = max(worst[k], d)
        ok &= d < 1e-3
        line.append(f'{k} {d:.2e}')
    print('    max abs diff vs onnxruntime: ' + ', '.join(line))
    c, r, m = compare_events(ref_events, harness_notes(f22, AUDIO_SAMPLE_RATE), T, 'notes, same 22 kHz input')
    ok &= c == r == m
    compare_events(ref_events, harness_notes(clip, 44100), T, 'notes, port resampler ')

print('worst max abs diff: ' + ', '.join(f'{k} {v:.2e}' for k, v in worst.items()))
print('PASS' if ok else 'FAIL')
sys.exit(0 if ok else 1)
