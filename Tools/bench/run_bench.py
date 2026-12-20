#!/usr/bin/env python3
"""Scores NoteForge's polyphonic detector (and Spotify basic-pitch as a reference) on the benchmark.

usage: run_bench.py --bin nf_detect --tag NAME [--split dev|test|all] [--basic-pitch] [--data DIR] [-v]

Detector outputs are cached in DATA/out/<tag>/<mode>/ (delete to re-run). Metrics, pooled over clips:
  note P/R/F   mir_eval.transcription, onset only, 50 ms onset tolerance, 50 cent pitch tolerance
  frame F      10 ms frames, pitches rounded to semitones (= mir_eval.multipitch's 50 cent tolerance)
  oct%         estimated notes that are wrong but match a reference note's onset one or two octaves away
"""
import argparse, json, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
import numpy as np
import mir_eval

ap = argparse.ArgumentParser()
ap.add_argument('--bin')
ap.add_argument('--tag', default='nf')
ap.add_argument('--split', default='test')
ap.add_argument('--data', default='/home/claude/bench_data')
ap.add_argument('--basic-pitch', action='store_true')
ap.add_argument('--modes', default='poly,dense')
ap.add_argument('--extra', default='', help='extra nf_detect options, e.g. sens=1.5')
ap.add_argument('-v', action='store_true')
args = ap.parse_args()

index = json.load(open(os.path.join(args.data, 'index.json')))
clips = [c for c in index if args.split == 'all' or c['split'] == args.split]


def hz(m):
    return 440.0 * 2.0 ** ((np.asarray(m, float) - 69.0) / 12.0)


def load_gt(name):
    g = json.load(open(os.path.join(args.data, name + '.json')))
    return np.array([[n['t'], n['t'] + n['d']] for n in g]), np.array([n['m'] for n in g], float)


def run_nf(name, mode):
    d = os.path.join(args.data, 'out', args.tag, mode)
    os.makedirs(d, exist_ok=True)
    out = os.path.join(d, name + '.txt')
    if not os.path.exists(out):
        cmd = [args.bin, os.path.join(args.data, name + '.f32')] + (['dense'] if mode == 'dense' else []) + args.extra.split()
        p = subprocess.run(cmd, capture_output=True, text=True, check=True)
        sec = float(p.stderr.split()[1].rstrip('s,'))
        open(out, 'w').write(f'# {sec}\n' + p.stdout)
    rows = [list(map(float, l.split())) for l in open(out) if not l.startswith('#')]
    sec = float(open(out).readline().split()[1])
    return rows, sec


def run_bp(name):
    d = os.path.join(args.data, 'out', 'basicpitch')
    os.makedirs(d, exist_ok=True)
    out = os.path.join(d, name + '.txt')
    if not os.path.exists(out):
        import tempfile
        from scipy.io import wavfile
        from basic_pitch.inference import predict
        y = np.fromfile(os.path.join(args.data, name + '.f32'), np.float32)
        with tempfile.NamedTemporaryFile(suffix='.wav') as tf:
            wavfile.write(tf.name, 44100, y)
            _, _, ev = predict(tf.name)
        open(out, 'w').write('# 0\n' + ''.join(f'{s:.4f} {e:.4f} {p} {a:.3f}\n' for s, e, p, a, _ in ev))
    return [list(map(float, l.split())) for l in open(out) if not l.startswith('#')], 0.0


def score(name, rows):
    ri, rp = load_gt(name)
    if rows:
        ei = np.array([[r[0], max(r[1], r[0] + 0.01)] for r in rows]); ep = np.array([r[2] for r in rows])
    else:
        ei = np.zeros((0, 2)); ep = np.zeros(0)
    match = mir_eval.transcription.match_notes(ri, hz(rp), ei, hz(ep), onset_tolerance=0.05, offset_ratio=None)
    tp = len(match)
    matched_est = {j for _, j in match}
    octv = 0
    for j in range(len(ep)):
        if j in matched_est:
            continue
        near = np.abs(ri[:, 0] - ei[j, 0]) <= 0.05
        diff = np.round(ep[j]) - rp[near]
        if np.any(np.isin(np.abs(diff), [12, 24])) and not np.any(np.abs(diff) < 0.5):
            octv += 1
    # frame level
    T = max(ri[:, 1].max(), ei[:, 1].max() if len(ei) else 0) + 0.1
    nfr = int(T / 0.01) + 1
    R = np.zeros((nfr, 128), bool); E = np.zeros((nfr, 128), bool)
    for (s, e), m in zip(ri, rp):
        R[int(round(s / 0.01)):int(round(e / 0.01)), int(round(m))] = True
    for (s, e), m in zip(ei, ep):
        E[int(round(s / 0.01)):int(round(e / 0.01)), int(np.clip(round(m), 0, 127))] = True
    ftp = int((R & E).sum())
    return dict(tp=tp, nref=len(rp), nest=len(ep), octv=octv, ftp=ftp, fref=int(R.sum()), fest=int(E.sum()))


def summary(stats):
    s = {k: sum(x[k] for x in stats) for k in stats[0]}
    P = s['tp'] / max(1, s['nest']); Rr = s['tp'] / max(1, s['nref'])
    fP = s['ftp'] / max(1, s['fest']); fR = s['ftp'] / max(1, s['fref'])
    return dict(F=2 * P * Rr / max(1e-9, P + Rr), P=P, R=Rr, frameF=2 * fP * fR / max(1e-9, fP + fR),
                oct=s['octv'] / max(1, s['nest']), n=len(stats))


systems = [(m, lambda c, m=m: run_nf(c, m)) for m in args.modes.split(',') if m and args.bin]
if args.basic_pitch:
    systems.append(('basic-pitch', run_bp))

print(f'split={args.split} clips={len(clips)} tag={args.tag}')
print(f"{'system':12} {'instrument':8} {'noteF':>6} {'P':>6} {'R':>6} {'frameF':>7} {'oct%':>6}")
results = {}
for sname, fn in systems:
    workers = 1 if sname == 'basic-pitch' else 2
    with ThreadPoolExecutor(workers) as ex:
        outs = list(ex.map(lambda c: fn(c['name']), clips))
    per = {}
    secs = []
    for c, (rows, sec) in zip(clips, outs):
        st = score(c['name'], rows)
        per.setdefault(c['instrument'], []).append(st)
        per.setdefault('all', []).append(st)
        secs.append(sec)
        if args.v:
            sm = summary([st])
            print(f"   {c['name']:14} {c['cond']:6} F={sm['F']:.3f} P={sm['P']:.3f} R={sm['R']:.3f} fF={sm['frameF']:.3f}")
    for inst in ('piano', 'guitar', 'all'):
        if inst in per:
            sm = summary(per[inst])
            results[(sname, inst)] = sm
            print(f"{sname:12} {inst:8} {sm['F']:6.3f} {sm['P']:6.3f} {sm['R']:6.3f} {sm['frameF']:7.3f} {100 * sm['oct']:6.1f}")
    if sname != 'basic-pitch':
        print(f"{'':12} mean analysis time {np.mean(secs):.2f}s per clip (~{np.mean([c for c in secs]) / 15 * 20:.2f}s per 20 s)")
json.dump({f'{a}|{b}': v for (a, b), v in results.items()},
          open(os.path.join(args.data, f'results_{args.tag}_{args.split}.json'), 'w'), indent=1)
