// Port of Spotify's basic-pitch (Copyright 2022 Spotify AB, Apache License 2.0): the ICASSP 2022 network
// (its nmp.onnx graph, op for op), the windowing of basic_pitch/inference.py and the note creation of
// basic_pitch/note_creation.py. See BasicPitch.h and THIRD_PARTY_NOTICES.md.
#include "BasicPitch.h"
#include "BasicPitchWeights.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace nf::basicpitch
{
namespace
{
namespace w = weights;
constexpr double pi = 3.14159265358979323846;

// constant-Q front end (nnAudio's CQT2010v2 as exported): 9 octaves of 36 bins, the top octave from the input, each
// lower one after a 2:1 low-pass decimation, all with the same 256-tap kernels and a hop that halves per octave
constexpr int kOctaves = 9, kBinsPerOctave = 36, kKernel = 256;
constexpr int kCqtBins = 309;                                      // kept from the 324 computed: from A0 up
constexpr int kCqtSkip = kOctaves * kBinsPerOctave - kCqtBins;     // the 15 lowest are dropped
constexpr int kHarmonics = 8;
constexpr int kShifts[kHarmonics] = { -36, 0, 36, 57, 72, 84, 93, 101 }; // round (36 log2 h), h = 0.5, 1, 2 .. 7

struct Workspace
{
    std::vector<float> sig, padded, next, spec, stack, c1, contour, n1, note, o1, o33, planes;
};

// 2-D convolution as ONNX Conv computes it (cross-correlation, zero padding), time stride 1 and "same" time
// padding, frequency stride strideF with padF zeros on each side. in is [cin][T][F], out is [cout][T][Fo].
// The input is first split into strideF zero-padded phase planes, so the inner loop is a contiguous
// multiply-add over output bins that compilers vectorise.
void conv2d (const float* in, int cin, int T, int F, const float* wt, const float* bias, int cout, int KT, int KF,
             int padF, int strideF, int Fo, float* out, std::vector<float>& planes)
{
    const int padT = KT / 2, Tp = T + 2 * padT, J = Fo + (KF - 1) / strideF;
    planes.assign ((size_t) cin * (size_t) strideF * (size_t) Tp * (size_t) J, 0.0f);
    for (int ci = 0; ci < cin; ++ci)
        for (int r = 0; r < strideF; ++r)
            for (int t = 0; t < T; ++t)
            {
                float* dst = planes.data() + (((size_t) ci * (size_t) strideF + (size_t) r) * (size_t) Tp + (size_t) (t + padT)) * (size_t) J;
                const float* src = in + ((size_t) ci * (size_t) T + (size_t) t) * (size_t) F;
                for (int j = 0; j < J; ++j)
                {
                    const int x = strideF * j + r - padF;
                    if (x >= 0 && x < F)
                        dst[j] = src[x];
                }
            }
    for (int co = 0; co < cout; ++co)
    {
        float* o = out + (size_t) co * (size_t) T * (size_t) Fo;
        std::fill (o, o + (size_t) T * (size_t) Fo, bias[co]);
        for (int ci = 0; ci < cin; ++ci)
            for (int kt = 0; kt < KT; ++kt)
                for (int kf = 0; kf < KF; ++kf)
                {
                    const float wv = wt[(((size_t) co * (size_t) cin + (size_t) ci) * (size_t) KT + (size_t) kt) * (size_t) KF + (size_t) kf];
                    const float* src = planes.data() + (((size_t) ci * (size_t) strideF + (size_t) (kf % strideF)) * (size_t) Tp + (size_t) kt) * (size_t) J
                                       + (size_t) (kf / strideF);
                    for (int t = 0; t < T; ++t)
                    {
                        float* __restrict orow = o + (size_t) t * (size_t) Fo;
                        const float* __restrict srow = src + (size_t) t * (size_t) J;
                        for (int f = 0; f < Fo; ++f)
                            orow[f] += wv * srow[f];
                    }
                }
    }
}

// dot product with eight running sums, which compilers turn into vector code without reassociation flags
float dot (const float* a, const float* b, int n)
{
    float acc[8] = {};
    int i = 0;
    for (; i + 8 <= n; i += 8)
        for (int j = 0; j < 8; ++j)
            acc[j] += a[i + j] * b[i + j];
    for (; i < n; ++i)
        acc[0] += a[i] * b[i];
    return ((acc[0] + acc[4]) + (acc[1] + acc[5])) + ((acc[2] + acc[6]) + (acc[3] + acc[7]));
}

void relu (std::vector<float>& v) { for (auto& x : v) x = std::max (x, 0.0f); }
void sigmoid (float* v, size_t n) { for (size_t i = 0; i < n; ++i) v[i] = 1.0f / (1.0f + std::exp (-v[i])); }

// Harmonic CQT of one window: ws.stack = [kHarmonics][kWindowFrames][kContourBins], normalised log magnitude
void frontEnd (const float* audio, Workspace& ws)
{
    constexpr int T = kWindowFrames;
    ws.sig.assign (audio, audio + kWindow);
    ws.spec.assign ((size_t) T * kCqtBins, 0.0f);
    for (int oct = 0; oct < kOctaves; ++oct)
    {
        const int L = (int) ws.sig.size(), stride = kKernel >> oct, half = kKernel / 2;
        // reflect padding by half a kernel, so frame t is centred on sample t * stride
        ws.padded.resize ((size_t) (L + kKernel));
        for (int i = 0; i < L + kKernel; ++i)
        {
            int j = i - half;
            if (j < 0) j = -j;
            if (j >= L) j = 2 * (L - 1) - j;
            ws.padded[(size_t) i] = ws.sig[(size_t) std::clamp (j, 0, L - 1)];
        }
        const int frames = std::min (T, L / stride + 1);
        const int firstBin = (kOctaves - 1 - oct) * kBinsPerOctave - kCqtSkip;
        for (int t = 0; t < frames; ++t)
        {
            const float* s = ws.padded.data() + (size_t) t * (size_t) stride;
            for (int b = std::max (0, -firstBin); b < kBinsPerOctave; ++b)
            {
                const float re = dot (w::cqtKernelA + (size_t) b * kKernel, s, kKernel);
                const float im = dot (w::cqtKernelB + (size_t) b * kKernel, s, kKernel);
                const int bin = firstBin + b;
                const float sc = w::cqtBinScale[bin];
                const float mag = std::sqrt ((re * sc) * (re * sc) + (im * sc) * (im * sc));
                ws.spec[(size_t) t * kCqtBins + (size_t) bin] = mag * mag;
            }
        }
        if (oct == kOctaves - 1)
            break;
        // 2:1 decimation for the next octave: 256-tap low-pass, 127 zeros of padding on each side
        const int M = (L - 2) / 2 + 1;
        ws.next.assign ((size_t) M, 0.0f);
        for (int m = 0; m < M; ++m)
        {
            const int s0 = 2 * m - (kKernel / 2 - 1);
            const int i0 = std::max (0, -s0), i1 = std::min (kKernel, L - s0);
            ws.next[(size_t) m] = dot (w::cqtLowpass + i0, ws.sig.data() + s0 + i0, i1 - i0);
        }
        ws.sig.swap (ws.next);
    }

    // power in dB, scaled to 0..1 over the window, then the network's input batch norm
    float lo = std::numeric_limits<float>::max();
    for (auto& v : ws.spec)
    {
        v = std::log (v + 1.0e-10f) * 0.4342944622039795f * 10.0f;
        lo = std::min (lo, v);
    }
    float hi = 0.0f;
    for (auto& v : ws.spec)
    {
        v -= lo;
        hi = std::max (hi, v);
    }
    for (auto& v : ws.spec)
        v = (hi == 0.0f ? 0.0f : v / hi) * w::batchNormScale + w::batchNormOffset;

    // harmonic stacking: channel c holds the spectrum shifted down by the bins of harmonic c (zeros past its end)
    ws.stack.assign ((size_t) kHarmonics * T * kContourBins, 0.0f);
    for (int c = 0; c < kHarmonics; ++c)
        for (int t = 0; t < T; ++t)
            for (int f = 0; f < kContourBins; ++f)
            {
                const int src = f + kShifts[c];
                if (src >= 0 && src < kCqtBins)
                    ws.stack[((size_t) c * T + (size_t) t) * kContourBins + (size_t) f] = ws.spec[(size_t) t * kCqtBins + (size_t) src];
            }
}

void runWindowWith (const float* audio, float* note, float* onset, float* contour, Workspace& ws)
{
    constexpr int T = kWindowFrames, F = kContourBins, K = kKeys;
    frontEnd (audio, ws);
    // contour branch
    ws.c1.resize ((size_t) 8 * T * F);
    conv2d (ws.stack.data(), 8, T, F, w::contour1W, w::contour1B, 8, 3, 39, 19, 1, F, ws.c1.data(), ws.planes);
    relu (ws.c1);
    ws.contour.resize ((size_t) T * F);
    conv2d (ws.c1.data(), 8, T, F, w::contour2W, w::contour2B, 1, 5, 5, 2, 1, F, ws.contour.data(), ws.planes);
    sigmoid (ws.contour.data(), ws.contour.size());
    // note branch, from the contour posteriorgram
    ws.n1.resize ((size_t) 32 * T * K);
    conv2d (ws.contour.data(), 1, T, F, w::note1W, w::note1B, 32, 7, 7, 2, 3, K, ws.n1.data(), ws.planes);
    relu (ws.n1);
    ws.note.resize ((size_t) T * K);
    conv2d (ws.n1.data(), 32, T, K, w::note2W, w::note2B, 1, 7, 3, 1, 1, K, ws.note.data(), ws.planes);
    sigmoid (ws.note.data(), ws.note.size());
    // onset branch: its own features from the harmonic CQT, plus the note posteriorgram as channel 0
    ws.o1.resize ((size_t) 32 * T * K);
    conv2d (ws.stack.data(), 8, T, F, w::onset1W, w::onset1B, 32, 5, 5, 1, 3, K, ws.o1.data(), ws.planes);
    relu (ws.o1);
    ws.o33.resize ((size_t) 33 * T * K);
    std::copy (ws.note.begin(), ws.note.end(), ws.o33.begin());
    std::copy (ws.o1.begin(), ws.o1.end(), ws.o33.begin() + (std::ptrdiff_t) ws.note.size());
    conv2d (ws.o33.data(), 33, T, K, w::onset2W, w::onset2B, 1, 3, 3, 1, 1, K, onset, ws.planes);
    sigmoid (onset, (size_t) T * K);
    std::copy (ws.note.begin(), ws.note.end(), note);
    std::copy (ws.contour.begin(), ws.contour.end(), contour);
}

double besselI0 (double x)
{
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 50; ++k)
    {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
        if (term < sum * 1.0e-17) break;
    }
    return sum;
}
} // namespace

std::vector<float> resample (const float* x, int n, double fromRate, double toRate)
{
    if (n <= 0 || ! (fromRate > 0.0) || ! (toRate > 0.0))
        return {};
    if (fromRate == toRate)
        return std::vector<float> (x, x + n);
    // the cut-off sits in the middle of the band where soxr's "HQ" setting (librosa's default, which basic-pitch
    // uses) rolls off, 0.913 .. 1.0 of the lower Nyquist frequency
    const double fc = 0.9565 * 0.5 * std::min (fromRate, toRate);
    const double zc = fromRate / (2.0 * fc);   // input samples per zero crossing of the sinc
    const double half = 80.0 * zc;             // kernel half-length
    const double beta = 10.0;                  // Kaiser window: ~100 dB stop band
    constexpr int over = 512;                  // table points per input sample, linearly interpolated
    const int tableLen = (int) std::ceil (half * over) + 2;
    std::vector<double> table ((size_t) tableLen, 0.0);
    const double i0b = besselI0 (beta);
    for (int i = 0; i < tableLen; ++i)
    {
        const double tau = (double) i / over;
        if (tau >= half) break;
        const double u = tau / half, s = tau / zc;
        const double sinc = s == 0.0 ? 1.0 : std::sin (pi * s) / (pi * s);
        table[(size_t) i] = sinc / zc * besselI0 (beta * std::sqrt (1.0 - u * u)) / i0b;
    }
    const auto kernel = [&] (double tau)
    {
        const double pos = std::abs (tau) * over;
        const int i = std::min ((int) pos, tableLen - 2);
        return table[(size_t) i] + (pos - i) * (table[(size_t) i + 1] - table[(size_t) i]);
    };
    // output sample m sits at input position m * from / to = base + phase. With integer rates the phases repeat
    // (just one at 44.1 kHz, 147 at 48 kHz), so each phase's taps are computed once.
    const int D = (int) std::ceil (half) + 1, taps = (2 * D + 1 + 7) / 8 * 8;
    const auto fi = (long long) fromRate, ti = (long long) toRate;
    long long g = fi, b = ti;
    while (b != 0) { const long long r = g % b; g = b; b = r; }
    const bool rational = (double) fi == fromRate && (double) ti == toRate && ti / g <= 4096;
    const int phases = rational ? (int) (ti / g) : 0;
    std::vector<float> coeffs ((size_t) std::max (1, phases) * (size_t) taps, 0.0f);
    for (int p = 0; p < phases; ++p)
        for (int d = 0; d < 2 * D + 1; ++d)
            coeffs[(size_t) p * (size_t) taps + (size_t) d] = (float) kernel ((double) p / phases - (d - D));
    const int outLen = (int) std::ceil ((double) n * toRate / fromRate);
    std::vector<float> y ((size_t) outLen);
    std::vector<float> c ((size_t) taps, 0.0f);
    for (int m = 0; m < outLen; ++m)
    {
        long long base;
        const float* cm;
        if (rational)
        {
            const long long num = (long long) m * fi;
            base = num / ti;
            cm = coeffs.data() + (size_t) ((num % ti) / g) * (size_t) taps;
        }
        else
        {
            const double t = m * (fromRate / toRate);
            base = (long long) std::floor (t);
            for (int d = 0; d < 2 * D + 1; ++d)
                c[(size_t) d] = (float) kernel (t - (double) base - (d - D));
            cm = c.data();
        }
        const long long start = base - D;
        if (start >= 0 && start + taps <= n)
            y[(size_t) m] = dot (cm, x + start, taps);
        else
        {
            float acc = 0.0f;
            for (int d = 0; d < taps; ++d)
                if (start + d >= 0 && start + d < n)
                    acc += cm[d] * x[start + d];
            y[(size_t) m] = acc;
        }
    }
    return y;
}

void runWindow (const float* audio, float* note, float* onset, float* contour)
{
    Workspace ws;
    runWindowWith (audio, note, onset, contour, ws);
}

bool runModel (const float* audio, int numSamples, Posteriors& out, std::atomic<float>* progress,
               const std::atomic<bool>* cancel, float progressFrom, float progressTo)
{
    constexpr int overlap = kOverlapFrames * kHop, hop = kWindow - overlap, keep0 = kOverlapFrames / 2,
                  keep = kWindowFrames - kOverlapFrames;
    const int n = std::max (0, numSamples);
    // as basic-pitch: frames up to floor (n * 86 / 22050), 86 being its integer frame rate 22050 // 256
    const int frames = (int) std::floor ((double) n * ((double) (kSampleRate / kHop) / (double) kSampleRate));
    out.frames = frames;
    out.note.assign ((size_t) frames * kKeys, 0.0f);
    out.onset.assign ((size_t) frames * kKeys, 0.0f);
    out.contour.assign ((size_t) frames * kContourBins, 0.0f);
    const int padded = n + overlap / 2;
    const int windows = (padded + hop - 1) / hop;
    Workspace ws;
    std::vector<float> chunk ((size_t) kWindow), note ((size_t) kWindowFrames * kKeys), onset (note.size()),
                       contour ((size_t) kWindowFrames * kContourBins);
    for (int wi = 0; wi < windows && wi * keep < frames; ++wi)
    {
        if (cancel != nullptr && cancel->load())
            return false;
        for (int i = 0; i < kWindow; ++i)
        {
            const int s = wi * hop + i - overlap / 2; // the take is preceded by half an overlap of silence
            chunk[(size_t) i] = s >= 0 && s < n ? audio[s] : 0.0f;
        }
        runWindowWith (chunk.data(), note.data(), onset.data(), contour.data(), ws);
        for (int j = 0; j < keep; ++j)
        {
            const int f = wi * keep + j;
            if (f >= frames) break;
            const int src = keep0 + j;
            std::copy_n (note.begin() + (std::ptrdiff_t) src * kKeys, kKeys, out.note.begin() + (std::ptrdiff_t) f * kKeys);
            std::copy_n (onset.begin() + (std::ptrdiff_t) src * kKeys, kKeys, out.onset.begin() + (std::ptrdiff_t) f * kKeys);
            std::copy_n (contour.begin() + (std::ptrdiff_t) src * kContourBins, kContourBins,
                         out.contour.begin() + (std::ptrdiff_t) f * kContourBins);
        }
        if (progress != nullptr)
            *progress = progressFrom + (progressTo - progressFrom) * (float) (wi + 1) / (float) windows;
    }
    return true;
}

double frameTime (int frame)
{
    constexpr int keep = kWindowFrames - kOverlapFrames, hop = kWindow - kOverlapFrames * kHop;
    // frame j of window w is centred on sample w * hop + j * kHop of the padded take, i.e. (frame * kHop - w * lag)
    // of the take, where lag = keep * kHop - hop (188 samples): each window's frames run a little ahead
    const int win = frame / keep, lag = keep * kHop - hop;
    return ((double) frame * kHop - (double) win * lag) / kSampleRate;
}

std::vector<NoteEvent> createNotes (const Posteriors& p, double onsetThreshold, double frameThreshold, int minNoteFrames)
{
    constexpr int K = kKeys, energyTol = 11;
    const int T = p.frames;
    std::vector<NoteEvent> events;
    if (T < 3)
        return events;
    const auto at = [] (int t, int k) { return (size_t) t * K + (size_t) k; };

    // onsets inferred from rises of the note posteriorgram, scaled to the onset maximum, combined with the
    // predicted onsets (in double precision, as numpy computes it)
    double maxOnset = 0.0, maxDiff = 0.0;
    for (float v : p.onset) maxOnset = std::max (maxOnset, (double) v);
    std::vector<double> diff ((size_t) T * K, 0.0);
    for (int t = 2; t < T; ++t)
        for (int k = 0; k < K; ++k)
        {
            const double v = p.note[at (t, k)];
            const double d = std::min (v - p.note[at (t - 1, k)], v - p.note[at (t - 2, k)]);
            diff[at (t, k)] = std::max (0.0, d);
            maxDiff = std::max (maxDiff, diff[at (t, k)]);
        }
    std::vector<double> onsets (p.onset.begin(), p.onset.end());
    if (maxDiff > 0.0)
        for (size_t i = 0; i < onsets.size(); ++i)
            onsets[i] = std::max (onsets[i], maxOnset * diff[i] / maxDiff);
    // basic-pitch divides by maxDiff; with no rise anywhere its onsets become NaN and no onset starts a note
    if (maxDiff > 0.0)
    {
        // peaks in time (strictly above both neighbours) above the threshold, latest first, high keys first
        std::vector<std::pair<int, int>> peaks;
        for (int t = 1; t < T - 1; ++t)
            for (int k = 0; k < K; ++k)
            {
                const double v = onsets[at (t, k)];
                if (v > onsets[at (t - 1, k)] && v > onsets[at (t + 1, k)] && v >= onsetThreshold)
                    peaks.push_back ({ t, k });
            }
        diff.assign (p.note.begin(), p.note.end()); // from here on: the remaining energy
        for (auto it = peaks.rbegin(); it != peaks.rend(); ++it)
        {
            const int t0 = it->first, k = it->second;
            if (t0 >= T - 1)
                continue;
            int i = t0 + 1, quiet = 0;
            while (i < T - 1 && quiet < energyTol)
            {
                quiet = diff[at (i, k)] < frameThreshold ? quiet + 1 : 0;
                ++i;
            }
            i -= quiet;
            if (i - t0 <= minNoteFrames)
                continue;
            double sum = 0.0;
            for (int t = t0; t < i; ++t)
            {
                diff[at (t, k)] = 0.0;
                if (k < K - 1) diff[at (t, k + 1)] = 0.0;
                if (k > 0) diff[at (t, k - 1)] = 0.0;
                sum += p.note[at (t, k)];
            }
            events.push_back ({ t0, i, k + kMidiOffset, (float) (sum / (i - t0)), (float) onsets[at (t0, k)] });
        }
    }
    else
    {
        diff.assign (p.note.begin(), p.note.end());
    }

    // "melodia trick": notes grown from the strongest remaining frame energy, in both directions
    auto& energy = diff;
    std::vector<double> rowMax ((size_t) T);
    std::vector<int> rowArg ((size_t) T);
    const auto updateRow = [&] (int t)
    {
        const double* r = energy.data() + at (t, 0);
        const auto m = std::max_element (r, r + K); // first of equal maxima, as numpy's argmax
        rowMax[(size_t) t] = *m;
        rowArg[(size_t) t] = (int) (m - r);
    };
    for (int t = 0; t < T; ++t)
        updateRow (t);
    for (;;)
    {
        int tMid = 0;
        for (int t = 1; t < T; ++t)
            if (rowMax[(size_t) t] > rowMax[(size_t) tMid]) tMid = t;
        if (! (rowMax[(size_t) tMid] > frameThreshold))
            break;
        const int k = rowArg[(size_t) tMid];
        energy[at (tMid, k)] = 0.0;
        const auto clear = [&] (int t)
        {
            energy[at (t, k)] = 0.0;
            if (k < K - 1) energy[at (t, k + 1)] = 0.0;
            if (k > 0) energy[at (t, k - 1)] = 0.0;
        };
        int i = tMid + 1, quiet = 0;
        while (i < T - 1 && quiet < energyTol)
        {
            quiet = energy[at (i, k)] < frameThreshold ? quiet + 1 : 0;
            clear (i);
            ++i;
        }
        const int iEnd = i - 1 - quiet, lastTouched = i - 1;
        i = tMid - 1;
        quiet = 0;
        while (i > 0 && quiet < energyTol)
        {
            quiet = energy[at (i, k)] < frameThreshold ? quiet + 1 : 0;
            clear (i);
            --i;
        }
        const int iStart = i + 1 + quiet;
        for (int t = std::max (0, i + 1); t <= std::max (tMid, lastTouched); ++t)
            updateRow (t);
        if (iEnd - iStart <= minNoteFrames)
            continue;
        double sum = 0.0;
        for (int t = iStart; t < iEnd; ++t)
            sum += p.note[at (t, k)];
        events.push_back ({ iStart, iEnd, k + kMidiOffset, (float) (sum / (iEnd - iStart)), (float) onsets[at (iStart, k)] });
    }
    return events;
}

std::vector<float> pitchBends (const Posteriors& p, const NoteEvent& e, bool fine, int tol)
{
    const int c = 3 * (e.pitch - kMidiOffset); // the key's contour bin
    const int lo = std::max (c - tol, 0), hi = std::min (kContourBins, c + tol + 1);
    std::vector<float> bends;
    for (int t = std::max (0, e.start); t < std::min (e.end, p.frames); ++t)
    {
        const float* row = p.contour.data() + (size_t) t * kContourBins;
        const auto weighted = [&] (int j) { const double d = (j - c) / 5.0; return (double) row[j] * std::exp (-0.5 * d * d); };
        int best = lo;
        double bestV = weighted (lo);
        for (int j = lo + 1; j < hi; ++j)
            if (weighted (j) > bestV) { best = j; bestV = weighted (j); }
        double frac = 0.0;
        if (fine && best > lo && best < hi - 1)
        {
            const double l = weighted (best - 1), r = weighted (best + 1), d = l - 2.0 * bestV + r;
            if (d < 0.0)
                frac = std::clamp (0.5 * (l - r) / d, -0.5, 0.5);
        }
        bends.push_back ((float) (best - c + frac));
    }
    return bends;
}
} // namespace nf::basicpitch
