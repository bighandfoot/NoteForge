#include "PolyAssign.h"
#include "FFT.h"
#include "Poly.h"
#include <algorithm>
#include <cmath>
#include <complex>

namespace nf
{
namespace
{
constexpr double twoPi = 6.283185307179586476925286766559;

int orderOf (int n) { int o = 0; while ((1 << o) < n) ++o; return o; }

float median (std::vector<float> v)
{
    if (v.empty()) return 0.0f;
    std::nth_element (v.begin(), v.begin() + (std::ptrdiff_t) (v.size() / 2), v.end());
    return v[v.size() / 2];
}
} // namespace

HarmonicProbe::HarmonicProbe (const AudioSpan& span, double rate)
    : audio (span), sr (rate), N (polyWindowSize (rate)), M (2 * N), fft (orderOf (M)), win ((size_t) N), mag ((size_t) M / 2 + 1),
      buf ((size_t) M)
{
    for (int i = 0; i < N; ++i)
        win[(size_t) i] = (float) (0.5 - 0.5 * std::cos (twoPi * i / N));
}

void HarmonicProbe::analyse (double centre)
{
    const int s0 = (int) std::lround (centre) - N / 2;
    for (int i = 0; i < N; ++i)
    {
        const int k = s0 + i - audio.begin;
        const float v = k >= 0 && k < audio.length ? audio.data[k] : 0.0f;
        buf[(size_t) i] = { v * win[(size_t) i], 0.0f };
    }
    std::fill (buf.begin() + N, buf.end(), std::complex<float> {}); // zero-padded: finer bins
    fft.forward (buf.data());
    for (size_t b = 0; b < mag.size(); ++b)
        mag[b] = std::abs (buf[b]);
}

float HarmonicProbe::level (float midi) const
{
    const double binHz = sr / M, f0 = 440.0 * std::pow (2.0, (midi - 69.0) / 12.0);
    const double fMax = std::min (6000.0, 0.45 * sr);
    double energy = 0.0;
    for (int h = 1; h <= 10 && h * f0 < fMax; ++h)
    {
        // the partial's peak, allowing for slightly off tuning and the stretched upper partials of strings and
        // pianos, but not reaching the next semitone's partial
        const double f = h * f0;
        const int lo = std::max (1, (int) std::lround (f * 0.99 / binHz));
        const int hi = std::min (M / 2 - 1, (int) std::lround (f * (1.005 + 0.0003 * h * h) / binHz));
        float peak = 0.0f;
        for (int b = lo; b <= hi; ++b)
            peak = std::max (peak, mag[(size_t) b]);
        energy += (double) peak * peak;
    }
    return (float) std::sqrt (energy) * 4.0f / (float) N; // |X| of a sinusoid -> its amplitude
}

float HarmonicProbe::refinePitch (float midi, float cents) const
{
    const double binHz = sr / M, f0 = 440.0 * std::pow (2.0, (midi - 69.0) / 12.0);
    const double fMax = std::min (6000.0, 0.45 * sr), spread = std::exp2 (cents / 1200.0);
    const int maxH = f0 < 150.0 ? 4 : 8; // low strings' and pianos' upper partials run sharp: trust the lowest ones
    double sum = 0.0, weight = 0.0;
    for (int h = 1; h <= maxH && h * f0 < fMax; ++h)
    {
        const int lo = std::max (1, (int) std::ceil (h * f0 / spread / binHz));
        const int hi = std::min (M / 2 - 2, (int) std::floor (h * f0 * spread / binHz));
        int k = -1;
        for (int b = lo; b <= hi; ++b)
            if (mag[(size_t) b] > 0.0f && mag[(size_t) b] >= mag[(size_t) b - 1] && mag[(size_t) b] >= mag[(size_t) b + 1]
                && (k < 0 || mag[(size_t) b] > mag[(size_t) k]))
                k = b;
        if (k < 0)
            continue; // no peak of its own there (e.g. the slope of a neighbour's peak)
        // parabolic interpolation on log magnitude
        const double l = std::log (mag[(size_t) k - 1] + 1.0e-12), c = std::log (mag[(size_t) k] + 1.0e-12),
                     r = std::log (mag[(size_t) k + 1] + 1.0e-12), d = l - 2.0 * c + r;
        const double kp = k + (d < 0.0 ? std::clamp (0.5 * (l - r) / d, -0.5, 0.5) : 0.0);
        sum += mag[(size_t) k] * std::log2 (kp * binHz / h);
        weight += mag[(size_t) k];
    }
    if (! (weight > 0.0))
        return 0.0f;
    const float m = (float) (69.0 + 12.0 * (sum / weight - std::log2 (440.0)));
    return std::abs (m - midi) * 100.0f <= cents ? m : 0.0f;
}

float harmonicLevel (const AudioSpan& audio, double sampleRate, double centre, float midi)
{
    HarmonicProbe probe (audio, sampleRate);
    return probe.level (centre, midi);
}

Note makePolyNote (const AudioSpan& audio, const Analysis& a, const std::vector<Note>& others,
                   double start, double end, float midi, double maxSeconds, double defaultSeconds)
{
    Note n;
    const int numFrames = a.numSamples / std::max (1, a.hop) + 1;
    n.startFrame = std::clamp ((int) std::lround (start / a.hop), 0, numFrames - 1);
    n.endFrame = n.startFrame;
    if (a.hop <= 0 || a.numSamples <= 0 || midi <= 0.0f)
        return n;
    HarmonicProbe probe (audio, a.sampleRate);

    // the level scale of the detected notes: polyAmp = sqrt (amplitude / loudest), so measure a few of them at their peak
    std::vector<float> refs;
    for (const auto& o : others)
    {
        if (! o.isPoly() || o.polyAmp.empty() || refs.size() >= 12)
            continue;
        const auto peak = std::max_element (o.polyAmp.begin(), o.polyAmp.end());
        const int k = o.startFrame + (int) (peak - o.polyAmp.begin());
        const double s = (double) k * a.hop;
        if (*peak < 0.05f || s < audio.begin || s >= audio.begin + audio.length)
            continue;
        const float m = noteRawMidi (a, o, k) > 0.0f ? noteRawMidi (a, o, k) : o.origCenter;
        refs.push_back (probe.level (s, m) / (*peak * *peak));
    }
    float loudest = median (refs);
    if (! (loudest > 0.0f))
        loudest = std::max (1.0e-4f, a.maxRms * 1.41421356f);

    // level every other frame (as the detector does), then per frame
    const int step = 2;
    const double minLen = minNoteSamples (a);
    const bool autoEnd = end <= start;
    const int lastFrame = autoEnd ? std::min (numFrames, n.startFrame + (int) std::ceil (maxSeconds * a.sampleRate / a.hop))
                                  : std::clamp ((int) std::lround (end / a.hop), n.startFrame + 1, numFrames);
    std::vector<float> raw;
    float peak = 0.0f;
    int quiet = 0, endFrame = lastFrame;
    const float noise = loudest * std::pow (10.0f, -42.0f / 20.0f);
    const int attack = (int) std::lround (0.15 * a.sampleRate / a.hop);
    for (int k = n.startFrame; k < lastFrame; k += step)
    {
        const float v = probe.level ((double) k * a.hop, midi);
        raw.push_back (v);
        if (k - n.startFrame <= attack)
            peak = std::max (peak, v);
        if (! autoEnd || k - n.startFrame <= attack)
            continue;
        // the note has died away once it stays 26 dB under its attack (or under the noise floor) for ~35 ms
        quiet = v < std::max (peak * 0.05f, noise) ? quiet + 1 : 0;
        if (quiet >= 3)
        {
            endFrame = k - (quiet - 1) * step;
            break;
        }
    }
    if (autoEnd && peak < noise)
        endFrame = std::min (numFrames, n.startFrame + (int) std::lround (defaultSeconds * a.sampleRate / a.hop));
    endFrame = std::min (numFrames, std::max (endFrame, n.startFrame + (int) std::ceil (minLen / a.hop)));
    if (endFrame - n.startFrame < 2)
        return n;

    n.endFrame = endFrame;
    const int len = n.endFrame - n.startFrame;
    n.polyMidi.assign ((size_t) len, midi);
    n.polyAmp.resize ((size_t) len);
    for (int i = 0; i < len; ++i)
    {
        const double u = (double) i / step;
        const int u0 = std::min ((int) u, (int) raw.size() - 1), u1 = std::min (u0 + 1, (int) raw.size() - 1);
        float v = raw.empty() ? 0.0f : raw[(size_t) u0] + (raw[(size_t) u1] - raw[(size_t) u0]) * (float) (u - u0);
        if (i >= (int) raw.size() * step) // a fixed end past what was measured: measure the rest
            v = probe.level ((double) (n.startFrame + i) * a.hop, midi);
        n.polyAmp[(size_t) i] = std::min (1.5f, std::sqrt (std::max (0.0f, v) / loudest));
    }
    n.origCenter = midi;
    n.outStart = n.inStart (a.hop);
    n.outEnd = n.inEnd (a.hop);
    return n;
}

bool polyNoteUntouched (const Note& n, const std::vector<Note>& candidates, int hop)
{
    if (n.polyId < 0 || n.polyId >= (int) candidates.size() || polyNoteEdited (n, hop))
        return false;
    // a split or merged note has other bounds; a re-assigned one another detected pitch
    const auto& c = candidates[(size_t) n.polyId];
    return n.startFrame == c.startFrame && n.endFrame == c.endFrame && n.origCenter == c.origCenter;
}

std::vector<Note> polyVisibleNotes (const std::vector<Note>& candidates, const std::vector<Note>& current,
                                    const std::set<int>& deleted, float sensitivity, int hop)
{
    std::vector<Note> out;
    std::vector<uint8_t> represented (candidates.size(), 0), selected (candidates.size(), 0);
    for (const auto& n : current)
    {
        const bool ownCandidate = n.polyId >= 0 && n.polyId < (int) candidates.size();
        if (! polyNoteUntouched (n, candidates, hop))
        {
            out.push_back (n);
            if (ownCandidate)
                represented[(size_t) n.polyId] = 1; // e.g. both halves of a split note stand for it
        }
        else if (n.selected)
            selected[(size_t) n.polyId] = 1; // stays selected if it stays visible
    }
    const size_t kept = out.size();
    const float threshold = polyConfidenceThreshold (sensitivity);
    for (size_t i = 0; i < candidates.size(); ++i)
    {
        const auto& c = candidates[i];
        if (represented[i] || deleted.count ((int) i) != 0 || c.polyConf < threshold)
            continue;
        // a candidate at the pitch of a kept note (e.g. one re-assigned to it) would sound the same partials twice
        bool doubles = false;
        for (size_t k = 0; k < kept && ! doubles; ++k)
            doubles = std::abs (out[k].origCenter - c.origCenter) < 0.5f && out[k].startFrame < c.endFrame
                      && c.startFrame < out[k].endFrame;
        if (doubles)
            continue;
        out.push_back (c);
        out.back().polyId = (int) i;
        out.back().selected = selected[i] != 0;
    }
    std::stable_sort (out.begin(), out.end(), [] (const Note& p, const Note& q)
                      { return p.startFrame != q.startFrame ? p.startFrame < q.startFrame : p.origCenter < q.origCenter; });
    return out;
}
} // namespace nf
