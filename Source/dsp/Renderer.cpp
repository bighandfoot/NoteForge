#include "Renderer.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nf
{
static float interpCurve (const std::vector<float>& c, double frame)
{
    if (c.empty())
        return 0.0f;
    const int k0 = std::clamp ((int) std::floor (frame), 0, (int) c.size() - 1);
    const int k1 = std::min (k0 + 1, (int) c.size() - 1);
    const float t = (float) std::clamp (frame - k0, 0.0, 1.0);
    return c[(size_t) k0] + (c[(size_t) k1] - c[(size_t) k0]) * t;
}

namespace
{
// The sequence of synthesis grains: where each one lands in the output and which analysis mark feeds it.
// Everything about it follows from the notes alone, so two renders can be compared without any audio.
struct GrainChain
{
    struct Grain { int centre, left, right; size_t pick; double frame; bool voiced; float ratio; double source; };

    GrainChain (const Analysis& an, const RenderCurves& c, const TimeMap& t) : a (an), curves (c), tm (t) {}

    Grain current()
    {
        const auto& marks = a.marks;
        const size_t numMarks = marks.size();
        const double ti = tm.toInput (om);
        while (m + 1 < numMarks && marks[m + 1] <= ti)
            ++m;
        size_t pick = m;
        if (m + 1 < numMarks && (marks[m + 1] - ti) < (ti - marks[m]))
            pick = m + 1;
        const int c = marks[pick];
        const int right = pick + 1 < numMarks ? marks[pick + 1] - c : (pick > 0 ? c - marks[pick - 1] : 256);
        const int left = pick > 0 ? c - marks[pick - 1] : right;
        const double frame = ti / a.hop;
        const bool voiced = a.markVoiced[pick] != 0;
        const float ratio = voiced ? std::exp2 (interpCurve (curves.shift, frame) / 12.0f) : 1.0f;

        // Slowing down means using grains more than once. For a pulse that is what keeps the pitch, but the
        // same scrap of noise repeated every few ms is heard as a buzz, so stretched noise is read from
        // slightly different places each time. (Deterministic, so partial renders still match full ones.)
        double source = (double) c;
        if (! voiced && pick > 0 && pick + 1 < numMarks && a.markVoiced[pick - 1] == 0 && a.markVoiced[pick + 1] == 0
            && tm.toOutput (ti + 64.0) - tm.toOutput (ti - 64.0) > 128.0 * 1.05)
        {
            ++noiseGrains;
            uint32_t v = noiseGrains * 2654435761u; // scrambled: a plain multiplicative sequence has constant steps
            v ^= v >> 15; v *= 2246822519u; v ^= v >> 13;
            const auto h = v >> 20; // 0..4095
            source = std::clamp (ti + ((double) h / 4095.0 - 0.5) * 2.0 * jitterSamples, 0.0, (double) a.numSamples - 1.0);
        }
        return { c, left, right, pick, frame, voiced, ratio, source };
    }

    void advance (const Grain& g)
    {
        double next = om + std::max (1.0, (double) g.right / g.ratio);
        // Where nothing changes pitch and time is not stretched, re-lock the chain onto the (time-mapped)
        // analysis marks. That undoes the sub-period offset an earlier edit leaves behind, so unedited
        // material is reproduced exactly. A voiced pulse may only move a little per period (more would be
        // heard as a pitch blip); noise has no pitch to disturb, so it locks at once. Pitch-shifted notes
        // cannot lock, which makes unvoiced moments the points where a chain becomes independent of any
        // edit made before them.
        if (g.ratio == 1.0f && g.pick + 1 < a.marks.size())
        {
            const double here = tm.toOutput ((double) g.centre), target = tm.toOutput ((double) a.marks[g.pick + 1]);
            if (std::abs ((target - here) - g.right) < 1.0)
            {
                const double limit = (g.voiced ? maxVoicedRelock : 0.5) * g.right;
                next = om + g.right + std::clamp (target - (om + g.right), -limit, limit);
            }
        }
        om = std::max (om + 1.0, next);
        // a cut between notes: no grains in the silence, and the next note starts exactly on time
        if (const double end = tm.holdEndAt (om); end >= 0.0)
            om = end;
    }

    static constexpr double maxVoicedRelock = 0.015; // about a quarter of a semitone
    static constexpr double jitterSamples = 220.0;
    uint32_t noiseGrains = 0;

    const Analysis& a;
    const RenderCurves& curves;
    const TimeMap& tm;
    size_t m = 0;
    double om = 0.0;
};
} // namespace

int findGrainChainRejoin (const Analysis& a, const std::vector<Note>& before, const std::vector<Note>& after, int from)
{
    const int n = a.numSamples;
    if (a.marks.size() < 2)
        return std::min (from, n);
    const auto curvesA = buildCurves (a, before), curvesB = buildCurves (a, after);
    TimeMap mapA, mapB;
    mapA.build (before, a.hop, n);
    mapB.build (after, a.hop, n);
    GrainChain ca (a, curvesA, mapA), cb (a, curvesB, mapB);
    while (ca.om < n && cb.om < n)
    {
        if (std::abs (ca.om - cb.om) < 1.0e-6)
        {
            if (ca.om >= from)
                return (int) std::ceil (ca.om);
            ca.advance (ca.current());
            cb.advance (cb.current());
        }
        else if (ca.om < cb.om)
            ca.advance (ca.current());
        else
            cb.advance (cb.current());
    }
    return n;
}

void renderTake (const float* x, const Analysis& a, const std::vector<Note>& notes, std::vector<float>& out)
{
    std::vector<std::vector<float>> outs;
    renderTake ({ x }, a, notes, outs);
    out = std::move (outs[0]);
}

void renderTake (const std::vector<const float*>& in, const Analysis& a, const std::vector<Note>& notes,
                 std::vector<std::vector<float>>& out, int begin, int end)
{
    const int n = a.numSamples;
    const int numCh = (int) in.size();
    out.resize ((size_t) numCh);
    for (auto& o : out)
        if ((int) o.size() != n) o.assign ((size_t) std::max (0, n), 0.0f);
    if (end < 0 || end > n) end = n;
    begin = std::clamp (begin, 0, n);
    if (n <= 0 || begin >= end)
        return;
    if (a.marks.size() < 2)
    {
        for (int c = 0; c < numCh; ++c)
            std::copy (in[(size_t) c] + begin, in[(size_t) c] + end, out[(size_t) c].begin() + begin);
        return;
    }

    const auto curves = buildCurves (a, notes);
    TimeMap tm;
    tm.build (notes, a.hop, n);
    const int hop = a.hop;

    // Work buffer covering the requested range plus the context the loudness matcher needs.
    const int lo = std::max (0, begin - 3 * hop), hi = std::min (n, end + 3 * hop);
    const int len = hi - lo;
    std::vector<std::vector<float>> acc ((size_t) numCh, std::vector<float> ((size_t) len, 0.0f));
    std::vector<float> wsum ((size_t) len, 0.0f);

    // The grain chain is always walked from the start so a partial render is sample-identical
    // to the same range of a full render; only grains that touch [lo, hi) are actually added.
    GrainChain chain (a, curves, tm);
    while (chain.om < n)
    {
        const auto g = chain.current();
        const int c = g.centre, left = g.left, right = g.right;
        const double frame = g.frame;
        const bool voiced = g.voiced;
        const float ratio = g.ratio;
        const float formantRatio = std::exp2 (interpCurve (curves.formant, frame) / 12.0f);

        const long long centre = (long long) std::llround (chain.om);
        const double reachL = left / formantRatio + 2.0, reachR = right / formantRatio + 2.0;
        if ((double) centre + reachR >= lo && (double) centre - reachL < hi)
        {
            float gain = interpCurve (curves.gain, frame);
            if (voiced)
                gain *= psolaLoudnessCompensation (ratio);
            for (int ch = 0; ch < numCh; ++ch)
            {
                const float* x = in[(size_t) ch];
                auto sample = [x, n] (double pos)
                {
                    const int i = (int) std::floor (pos);
                    const float fr = (float) (pos - i);
                    const float s0 = (i >= 0 && i < n) ? x[i] : 0.0f;
                    const float s1 = (i + 1 >= 0 && i + 1 < n) ? x[i + 1] : 0.0f;
                    return s0 + (s1 - s0) * fr;
                };
                // the window sum is the same for every channel, so only the first one accumulates it
                const GrainTarget t { acc[(size_t) ch].data(), ch == 0 ? wsum.data() : nullptr, len, -1 };
                addGrain (t, sample, g.source, left, right, centre - lo, formantRatio, gain);
            }
        }
        chain.advance (g);
    }

    for (int ch = 0; ch < numCh; ++ch)
        for (int i = 0; i < len; ++i)
            acc[(size_t) ch][(size_t) i] /= std::max (wsum[(size_t) i], 1.0f);

    // Loudness preservation: PSOLA changes the pulse density, so match the short-time RMS of the
    // output to that of the source material it was taken from (times the user's gain curve).
    const int win = hop * 2;
    auto energyAround = [&] (bool input, double from, double to)
    {
        const int s = std::max (input ? 0 : lo, (int) from);
        const int e = std::min (input ? n : hi, (int) to);
        double sum = 0.0;
        for (int ch = 0; ch < numCh; ++ch)
            for (int i = s; i < e; ++i)
            {
                const float v = input ? in[(size_t) ch][i] : acc[(size_t) ch][(size_t) (i - lo)];
                sum += (double) v * v;
            }
        return e > s ? std::sqrt (sum / ((e - s) * numCh)) : 0.0;
    };
    const int kb = std::max (0, begin / hop - 2), ke = std::min (n / hop + 1, end / hop + 3);
    std::vector<float> corr ((size_t) (ke - kb), 1.0f);
    for (int k = kb; k < ke; ++k)
    {
        const double t = (double) k * hop;
        if (tm.overlapsHold (t - win / 2, t + win / 2))
            continue; // part of this window is deliberate silence, so its level says nothing
        const double ti = tm.toInput (t);
        // compare over the same piece of the performance, however much of it time-stretching put in this window
        double w0 = tm.toInput (t - win / 2), w1 = tm.toInput (t + win / 2);
        if (w1 - w0 < win * 0.6) { w0 = ti - win * 0.5; w1 = ti + win * 0.5; } // heavy stretch: stay longer than a period
        const double desired = energyAround (true, w0, w1) * interpCurve (curves.gain, ti / hop);
        const double actual = energyAround (false, t - win / 2, t + win / 2);
        if (actual > 1.0e-5 && desired > 1.0e-5)
            corr[(size_t) (k - kb)] = (float) std::clamp (desired / actual, 0.5, 2.5);
    }
    std::vector<float> smooth = corr;
    for (size_t k = 1; k + 1 < corr.size(); ++k)
        smooth[k] = 0.25f * corr[k - 1] + 0.5f * corr[k] + 0.25f * corr[k + 1];

    for (int ch = 0; ch < numCh; ++ch)
        for (int i = begin; i < end; ++i)
            out[(size_t) ch][(size_t) i] = acc[(size_t) ch][(size_t) (i - lo)] * interpCurve (smooth, (double) i / hop - kb);
}
} // namespace nf
