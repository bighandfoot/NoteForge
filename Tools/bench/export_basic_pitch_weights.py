#!/usr/bin/env python3
"""Regenerates Source/dsp/BasicPitchWeights.{h,cpp} from basic-pitch's ICASSP 2022 model (nmp.onnx).

basic-pitch (https://github.com/spotify/basic-pitch) is Copyright 2022 Spotify AB, Apache License 2.0.

The script walks the ONNX graph and checks every structural assumption Source/dsp/BasicPitch.cpp makes
(CQT octave strides and shared kernels, bin slice, log/normalisation constants, harmonic shifts, conv
shapes, paddings and strides), so a different model file fails here instead of giving wrong results.

usage: export_basic_pitch_weights.py [nmp.onnx] [Source/dsp]
"""
import os, sys
import numpy as np
import onnx
from onnx import numpy_helper, helper

here = os.path.dirname(os.path.abspath(__file__))
default_model = None
try:
    import basic_pitch
    default_model = os.path.join(os.path.dirname(basic_pitch.__file__), 'saved_models', 'icassp_2022', 'nmp.onnx')
except ImportError:
    pass
model_path = sys.argv[1] if len(sys.argv) > 1 else default_model
out_dir = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, '..', '..', 'Source', 'dsp')

m = onnx.load(model_path)
g = m.graph
inits = {i.name: numpy_helper.to_array(i) for i in g.initializer}
nodes = list(g.node)
attrs = lambda n: {a.name: helper.get_attribute_value(a) for a in n.attribute}
const = lambda name: inits[name]

# ---- CQT front end: 9 octaves of 36 bins, top octave first, each a strided conv with the same two kernels ----
cqt = [n for n in nodes if n.op_type == 'Conv' and const(n.input[1]).shape == (36, 1, 1, 256)]
down = [n for n in nodes if n.op_type == 'Conv' and const(n.input[1]).shape == (1, 1, 1, 256)]
assert len(cqt) == 18 and len(down) == 8
kernels = sorted({n.input[1] for n in cqt})
assert len(kernels) == 2 and len({n.input[1] for n in down}) == 1
for n in cqt + down:
    assert np.all(const(n.input[2]) == 0), 'CQT biases are expected to be zero'
    assert attrs(n)['kernel_shape'] == [1, 256] and 'pads' not in attrs(n)
for k in range(9):
    pair = cqt[2 * k: 2 * k + 2]
    assert {p.input[1] for p in pair} == set(kernels) and all(attrs(p)['strides'] == [1, 256 >> k] for p in pair)
for n in down:
    assert attrs(n)['strides'] == [1, 2]
pads = [n for n in nodes if n.op_type == 'Pad' and n.input[1] in inits and const(n.input[1]).size == 6]
reflect = [const(p.input[1]).tolist() for p in pads if attrs(p).get('mode', b'constant') == b'reflect']
zero = [const(p.input[1]).tolist() for p in pads if attrs(p).get('mode', b'constant') != b'reflect']
assert len(reflect) == 9 and all(sorted(r) == [0, 0, 0, 0, 128, 128] for r in reflect)
assert len(zero) == 8 and all(sorted(z) == [0, 0, 0, 0, 127, 127] for z in zero)
# the 324 bins are kept from bin 15 on (309 bins from A0), then scaled per bin
sl = [n for n in nodes if n.op_type == 'Slice' and n.input[1] in inits and const(n.input[1]).tolist() == [0, -309, 0, 0]]
assert len(sl) == 1
muls = [n for n in nodes if n.op_type == 'Mul' and any(i in inits and inits[i].shape == (309, 1, 1) for i in n.input)]
assert len(muls) == 1
scale = const([i for i in muls[0].input if i in inits][0]).reshape(309)
# 10 log10 (power + 1e-10), then min/max normalised per window, then batch norm (a scalar scale and offset)
scalars = {}
for n in nodes:
    if n.op_type in ('Mul', 'Add'):
        for i in n.input:
            if i in inits and inits[i].size == 1:
                scalars.setdefault(n.op_type, []).append(float(inits[i].reshape(-1)[0]))
assert np.allclose(scalars['Add'][0], 1e-10) and np.allclose(scalars['Mul'][:2], [0.4342944622039795, 10.0])
bn_scale, bn_offset = scalars['Mul'][2], scalars['Add'][1]

# ---- harmonic stacking: shifts of round (36 log2 h) bins for h = 0.5, 1, 2 .. 7, then the first 264 bins ----
cat = [n for n in nodes if n.op_type == 'Concat' and len(n.input) == 8][0]
prod = {o: n for n in nodes for o in n.output}
shifts = []
for name in cat.input:
    p = prod[name]
    if p.op_type == 'Pad':
        s = prod[p.input[0]]
        st = const(s.input[1]).tolist(); en = const(s.input[2]).tolist()
        shifts.append(st[2] if st[2] > 0 else -abs(en[2]))
    else:
        shifts.append(0)
assert shifts == [-36, 0, 36, 57, 72, 84, 93, 101], shifts

# ---- the network ----
def conv(shape):
    c = [n for n in nodes if n.op_type == 'Conv' and const(n.input[1]).shape == shape]
    assert len(c) == 1, shape
    a = attrs(c[0])
    return const(c[0].input[1]), const(c[0].input[2]).reshape(-1), a['strides'], a['pads']

convs = {
    'contour1': ((8, 8, 3, 39), [1, 1], [1, 19, 1, 19]),
    'contour2': ((1, 8, 5, 5), [1, 1], [2, 2, 2, 2]),
    'note1': ((32, 1, 7, 7), [1, 3], [3, 2, 3, 2]),
    'note2': ((1, 32, 7, 3), [1, 1], [3, 1, 3, 1]),
    'onset1': ((32, 8, 5, 5), [1, 3], [2, 1, 2, 1]),
    'onset2': ((1, 33, 3, 3), [1, 1], [1, 1, 1, 1]),
}
weights = {}
for name, (shape, strides, pads_) in convs.items():
    w, b, st, pd = conv(shape)
    assert st == strides and pd == pads_, (name, st, pd)
    weights[name + 'W'] = w
    weights[name + 'B'] = b
# onset2 reads [note posterior, onset1 features] in that channel order
o2 = [n for n in nodes if n.op_type == 'Conv' and const(n.input[1]).shape == (1, 33, 3, 3)][0]
c33 = prod[o2.input[0]]
assert c33.op_type == 'Concat' and prod[c33.input[0]].op_type == 'Sigmoid' and prod[c33.input[1]].op_type == 'Relu'

arrays = [('cqtKernelA', const(kernels[0])), ('cqtKernelB', const(kernels[1])),
          ('cqtLowpass', const(down[0].input[1])), ('cqtBinScale', scale)] + list(weights.items())


def fmt(v):
    s = str(np.float32(v))  # numpy prints the shortest string that round-trips to the same float
    if 'e' not in s and '.' not in s and 'n' not in s:
        s += '.0'
    return s + 'f'


hdr = ['// Generated by Tools/bench/export_basic_pitch_weights.py from basic-pitch\'s nmp.onnx. Do not edit.',
       '// Model weights: basic-pitch, Copyright 2022 Spotify AB, Apache License 2.0 (see THIRD_PARTY_NOTICES.md).',
       '#pragma once', '', 'namespace nf::basicpitch::weights', '{']
src = ['// Generated by Tools/bench/export_basic_pitch_weights.py from basic-pitch\'s nmp.onnx. Do not edit.',
       '// Model weights: basic-pitch, Copyright 2022 Spotify AB, Apache License 2.0 (see THIRD_PARTY_NOTICES.md).',
       '#include "BasicPitchWeights.h"', '', 'namespace nf::basicpitch::weights', '{']
hdr.append(f'constexpr float batchNormScale = {fmt(bn_scale)}, batchNormOffset = {fmt(bn_offset)};')
total = 0
for name, a in arrays:
    flat = a.astype(np.float32).reshape(-1)
    total += flat.size
    hdr.append(f'extern const float {name}[{flat.size}]; // {tuple(a.shape)}')
    src.append(f'const float {name}[{flat.size}] = {{')
    for i in range(0, flat.size, 10):
        src.append('    ' + ', '.join(fmt(v) for v in flat[i:i + 10]) + ',')
    src.append('};')
hdr += ['} // namespace nf::basicpitch::weights', '']
src += ['} // namespace nf::basicpitch::weights', '']
open(os.path.join(out_dir, 'BasicPitchWeights.h'), 'w', newline='\n').write('\n'.join(hdr))
open(os.path.join(out_dir, 'BasicPitchWeights.cpp'), 'w', newline='\n').write('\n'.join(src))
print(f'{len(arrays)} arrays, {total} floats written to {out_dir}')
