#!/usr/bin/env python3
"""Builds the polyphonic detection benchmark: MIDI with exact notes -> audio rendered by fluidsynth with
the FluidR3 GM soundfont (sampled piano and guitars).

Output (default /home/claude/bench_data/<clip>.f32 mono float32 44.1 kHz + <clip>.json notes + index.json).
Material: Bach chorales, Joplin / Chopin excerpts (music21 corpus), generated piano comping (octave bass,
block chords, arpeggios) and guitar strums / fingerpicking of open and barre voicings. Each clip gets one
of three conditions in rotation: dry, reverb + chorus, mild noise (30 dB SNR). Split dev/test by piece.

usage: gen_data.py [outdir]
"""
import json, os, random, subprocess, sys, tempfile, zlib
import numpy as np
import pretty_midi
from scipy.io import wavfile

OUT = sys.argv[1] if len(sys.argv) > 1 else '/home/claude/bench_data'
SF2 = '/usr/share/sounds/sf2/FluidR3_GM.sf2'
SR = 44100
CLIP_S = 15.0
rng = random.Random(1234)


def render(notes, program, cond, name):
    """notes: list of (start, end, midi, velocity). Writes name.f32 / name.json."""
    pm = pretty_midi.PrettyMIDI()
    inst = pretty_midi.Instrument(program=program)
    for s, e, m, v in notes:
        inst.notes.append(pretty_midi.Note(velocity=int(v), pitch=int(m), start=float(s), end=float(e)))
    pm.instruments.append(inst)
    with tempfile.TemporaryDirectory() as td:
        mid, wav = os.path.join(td, 'a.mid'), os.path.join(td, 'a.wav')
        pm.write(mid)
        wet = '1' if cond == 'wet' else '0'
        subprocess.run(['fluidsynth', '-ni', '-q', '-g', '0.6', '-r', str(SR), '-R', wet, '-C', wet,
                        '-F', wav, SF2, mid], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        sr, y = wavfile.read(wav)
    assert sr == SR
    y = y.astype(np.float32)
    if y.dtype.kind == 'i' or np.abs(y).max() > 2.0:
        y /= 32768.0
    if y.ndim == 2:
        y = y.mean(axis=1)
    end = max(n[1] for n in notes) + 1.0
    y = y[: int(end * SR)]
    if cond == 'noise':
        nrng = np.random.default_rng(zlib.crc32(name.encode()))
        rms = np.sqrt(np.mean(y[np.abs(y) > 1e-4] ** 2))
        y = y + nrng.standard_normal(len(y)).astype(np.float32) * rms * 10 ** (-30 / 20)
    y *= 0.5 / max(1e-6, np.abs(y).max())
    y.astype(np.float32).tofile(os.path.join(OUT, name + '.f32'))
    gt = [{'t': round(s, 4), 'd': round(e - s, 4), 'm': int(m)} for s, e, m, v in sorted(notes)]
    json.dump(gt, open(os.path.join(OUT, name + '.json'), 'w'))


# ------------------------------------------------------------------ corpus material
def corpus_notes(path, start_q, bpm, transpose=0, lo=21, hi=108):
    from music21 import corpus
    s = corpus.parse(path).stripTies()
    qs = 60.0 / bpm
    out = []
    for el in s.flatten().notes:
        off = float(el.offset) - start_q
        if off < 0:
            continue
        t = off * qs
        if t >= CLIP_S:
            continue
        d = max(0.08, float(el.duration.quarterLength) * qs)
        for p in el.pitches:
            m = p.midi + transpose
            if lo <= m <= hi:
                out.append((t, min(t + d * 0.95, CLIP_S + 1.0), m, rng.randint(55, 105)))
    # identical pitch twice at one time (voices in unison) is one sounding note
    seen, uniq = set(), []
    for n in sorted(out):
        k = (round(n[0], 3), n[2])
        if k not in seen:
            seen.add(k)
            uniq.append(n)
    return uniq


# ------------------------------------------------------------------ generated material
PROGRESSIONS = [[0, 5, 7, 0], [0, 9, 5, 7], [2, 7, 0, 0], [0, 7, 9, 5], [9, 5, 0, 7], [0, 4, 5, 7]]
QUAL = {0: 'maj', 2: 'min', 4: 'min', 5: 'maj', 7: 'dom', 9: 'min'}
IV = {'maj': [0, 4, 7], 'min': [0, 3, 7], 'dom': [0, 4, 7, 10], 'maj7': [0, 4, 7, 11], 'min7': [0, 3, 7, 10]}


def chord_seq(key, bars):
    prog = rng.choice(PROGRESSIONS)
    out = []
    for b in range(bars):
        deg = prog[b % len(prog)]
        q = QUAL[deg]
        if rng.random() < 0.3:
            q = {'maj': 'maj7', 'min': 'min7'}.get(q, q)
        out.append((key + deg, IV[q]))
    return out


def piano_comp(style):
    bpm = rng.choice([72, 90, 104, 120])
    beat = 60.0 / bpm
    key = rng.randrange(12)
    bars = int(CLIP_S / (4 * beat))
    notes = []
    for b, (root, iv) in enumerate(chord_seq(key, bars)):
        t0 = b * 4 * beat
        bass = 36 + (root % 12)
        if bass > 43:
            bass -= 12
        rh_base = 60 + rng.randrange(-3, 5)
        rh = sorted({rh_base + ((root + i - rh_base) % 12) for i in iv})
        if len(rh) < 4 and rng.random() < 0.5:
            rh.append(rh[0] + 12)  # doubled top
        if style == 'block':  # octave bass + full chord on every two beats
            for k in (0, 2):
                t = t0 + k * beat
                for m in [bass, bass + 12] + rh:
                    notes.append((t, t + 2 * beat * 0.95, m, rng.randint(55, 105)))
        elif style == 'comp':  # bass on 1 and 3, right hand on 2 and 4 (stride-like)
            for k in range(4):
                t = t0 + k * beat
                ms = [bass, bass + 12] if k % 2 == 0 else rh
                if k % 2 == 0 and k == 2:
                    ms = [bass + 7, bass + 19] if bass + 19 < 64 else [bass + 7]
                for m in ms:
                    notes.append((t, t + beat * 0.9, m, rng.randint(55, 105)))
        else:  # arpeggio over a held octave bass, pedal-like: notes ring to the end of the bar
            for m in (bass, bass + 12):
                notes.append((t0, t0 + 4 * beat * 0.97, m, rng.randint(60, 100)))
            pat = rh + [rh[-2]] if len(rh) > 2 else rh
            for k in range(8):
                t = t0 + k * beat / 2
                notes.append((t, t0 + 4 * beat * 0.97, pat[k % len(pat)] + (12 if k >= 4 and rng.random() < 0.3 else 0), rng.randint(50, 95)))
    # same pitch struck again while still held: end the earlier one
    return dedupe(notes)


GUITAR = {  # MIDI per string low E..high e, None = not played
    'E': [40, 47, 52, 56, 59, 64], 'A': [None, 45, 52, 57, 61, 64], 'D': [None, None, 50, 57, 62, 66],
    'G': [43, 47, 50, 55, 59, 67], 'C': [None, 48, 52, 55, 60, 64], 'Am': [None, 45, 52, 57, 60, 64],
    'Em': [40, 47, 52, 55, 59, 64], 'Dm': [None, None, 50, 57, 62, 65], 'F': [41, 48, 53, 57, 60, 65],
    'Bm': [None, 47, 54, 59, 62, 66], 'B7': [None, 47, 51, 57, 59, 66], 'E7': [40, 47, 50, 56, 59, 64],
    'A7': [None, 45, 52, 55, 61, 64], 'G7': [43, 47, 50, 55, 59, 65], 'Cmaj7': [None, 48, 52, 55, 59, 64],
    'Fmaj7': [None, None, 53, 57, 60, 64], 'Bb': [None, 46, 53, 58, 62, 65], 'F#m': [42, 49, 54, 57, 61, 66],
}
GPROG = [['G', 'D', 'Em', 'C'], ['C', 'Am', 'F', 'G'], ['Am', 'F', 'C', 'G'], ['E', 'A', 'B7', 'E'],
         ['D', 'Bm', 'G', 'A'], ['Em', 'C', 'G', 'D'], ['A', 'F#m', 'D', 'E'], ['Cmaj7', 'Fmaj7', 'Dm', 'G7'],
         ['F', 'Bb', 'C', 'Dm'], ['Am', 'E7', 'Am', 'A7']]


def guitar_clip(style):
    bpm = rng.choice([80, 96, 110, 126])
    beat = 60.0 / bpm
    prog = rng.choice(GPROG)
    bars = int(CLIP_S / (4 * beat))
    notes = []
    for b in range(bars):
        ch = GUITAR[prog[b % len(prog)]]
        strings = [(i, m) for i, m in enumerate(ch) if m is not None]
        t0 = b * 4 * beat
        if style == 'strum':
            pattern = rng.choice([[0, 1, 2, 3], [0, 1.5, 2, 3], [0, 1, 1.5, 2.5, 3], [0, 2, 2.5, 3.5]])
            for k, pos in enumerate(pattern):
                t = t0 + pos * beat
                nxt = t0 + (pattern[k + 1] if k + 1 < len(pattern) else 4) * beat
                down = (pos == int(pos)) or rng.random() < 0.3
                ss = strings if down else list(reversed(strings))[: rng.randint(3, 4)]
                gap = rng.uniform(0.010, 0.040)
                base_v = rng.randint(60, 105)
                for j, (_, m) in enumerate(ss):
                    s = t + j * gap
                    notes.append((s, nxt - 0.02, m, max(30, min(127, base_v + rng.randint(-12, 8)))))
        else:  # fingerpicking: bass on the beat, treble strings between, notes ring until the chord changes
            end = t0 + 4 * beat - 0.02
            bass = strings[0][1]
            treble = [m for _, m in strings[-3:]]
            seq = [bass, treble[0], treble[1], treble[2], strings[1][1] if len(strings) > 4 else bass, treble[1], treble[2], treble[0]]
            for k, m in enumerate(seq):
                notes.append((t0 + k * beat / 2, end, m, rng.randint(55, 100)))
    return dedupe(notes)


def dedupe(notes):
    """A pitch struck again ends the earlier note of that pitch."""
    notes = sorted(notes)
    out = []
    last = {}
    for s, e, m, v in notes:
        if m in last:
            i = last[m]
            ps, pe, pm_, pv = out[i]
            if pe > s - 0.01:
                if s - ps < 0.03:
                    continue  # double strike within 30 ms: one note
                out[i] = (ps, s - 0.01, pm_, pv)
        last[m] = len(out)
        out.append((s, e, m, v))
    return [n for n in out if n[1] - n[0] > 0.05 and n[0] < CLIP_S]


def main():
    os.makedirs(OUT, exist_ok=True)
    from music21 import corpus
    chorales = list(corpus.chorales.Iterator(returnType='filename'))
    rng.shuffle(chorales)
    clips = []  # (name, instrument, split, notes, program)
    conds = ['dry', 'wet', 'noise']

    def add(name, inst, split, notes, program):
        if notes:
            clips.append((name, inst, split, notes, program))

    # piano: 16 chorales, 6 Chopin/Joplin excerpts (Chopin -> dev, Joplin -> test), 18 generated
    for i, ch in enumerate(chorales[:16]):
        add(f'p_chorale{i:02d}', 'piano', 'dev' if i % 2 == 0 else 'test',
            corpus_notes(ch, 0, rng.choice([70, 84, 96]), rng.choice([-12, 0, 0, 5])), rng.choice([0, 1]))
    for i, q in enumerate([0, 48, 96]):
        add(f'p_chopin{i}', 'piano', 'dev', corpus_notes('chopin/mazurka06-2.krn', q, 130), 0)
        add(f'p_joplin{i}', 'piano', 'test', corpus_notes('joplin/maple_leaf_rag.mxl', q * 2, 100), 0)
    for i in range(18):
        style = ['block', 'comp', 'arp'][i % 3]
        add(f'p_{style}{i:02d}', 'piano', 'dev' if (i // 3) % 2 == 0 else 'test', piano_comp(style), rng.choice([0, 1]))
    # guitar: 8 chorales on nylon (transposed into guitar range), 32 generated
    for i, ch in enumerate(chorales[16:24]):
        add(f'g_chorale{i:02d}', 'guitar', 'dev' if i % 2 == 0 else 'test',
            corpus_notes(ch, 0, rng.choice([70, 84]), 0, lo=40, hi=84), 24)
    for i in range(32):
        style = ['strum', 'pick'][i % 2]
        add(f'g_{style}{i:02d}', 'guitar', 'dev' if (i // 2) % 2 == 0 else 'test', guitar_clip(style), rng.choice([24, 25, 27]))

    index = []
    for k, (name, inst, split, notes, program) in enumerate(clips):
        cond = conds[k % 3]
        render(notes, program, cond, name)
        index.append({'name': name, 'instrument': inst, 'split': split, 'cond': cond, 'program': program})
        print(name, inst, split, cond, len(notes), flush=True)
    json.dump(index, open(os.path.join(OUT, 'index.json'), 'w'), indent=1)


if __name__ == '__main__':
    main()
