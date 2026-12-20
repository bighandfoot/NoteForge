#include "Poly.h"
#include "BasicPitch.h"
#include "FFT.h"
#include "PolyAssign.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <numeric>

namespace nf
{
namespace
{
constexpr double pi = 3.14159265358979323846;
using cpx = std::complex<float>;

int orderOf (int n)
{
    int o = 0;
    while ((1 << o) < n)
        ++o;
    return o;
}

std::vector<float> periodicHann (int n)
{
    std::vector<float> w ((size_t) n);
    for (int i = 0; i < n; ++i)
        w[(size_t) i] = (float) (0.5 - 0.5 * std::cos (2.0 * pi * i / n));
    return w;
}

double hzOf (double midi) { return 440.0 * std::exp2 ((midi - 69.0) / 12.0); }
double midiOfHz (double hz) { return 69.0 + 12.0 * std::log2 (hz / 440.0); }

// parabolic interpolation of a peak on log magnitude; returns the fractional bin
double refinePeak (const float* mag, int k)
{
    const double l = std::log (mag[k - 1] + 1.0e-12), c = std::log (mag[k] + 1.0e-12), r = std::log (mag[k + 1] + 1.0e-12);
    const double d = l - 2.0 * c + r;
    if (d >= 0.0)
        return k;
    return k + std::clamp (0.5 * (l - r) / d, -0.5, 0.5);
}

// ------------------------------------------------------------------ multi-pitch estimation
struct Candidate
{
    float midi, salience, amp;
    float ampLow; // level of the 1st and 2nd partials only: another note landing on a high partial can't fake a re-strike
};

struct Track
{
    int t0 = 0;
    std::vector<float> midi, sal, amp, low;
    int lastSeen = 0;
    bool startFound = false; // t0 placed by the note's own onset cue, not by the spectral flux
    int t1() const { return t0 + (int) midi.size() - 1; }
    float lastMidi() const { return midi.back(); }
};

float median (std::vector<float> v)
{
    if (v.empty())
        return 0.0f;
    std::nth_element (v.begin(), v.begin() + (long) (v.size() / 2), v.end());
    return v[v.size() / 2];
}
} // namespace

float polyConfidenceThreshold (float sensitivity)
{
    // see Poly.h: the default sensitivity's threshold is exactly 0.5, where the sure notes start
    const float s = std::clamp (sensitivity, 0.0f, 1.0f);
    return s >= kPolyDefaultSensitivity ? 0.5f * (1.0f - s) / (1.0f - kPolyDefaultSensitivity)
                                        : 0.5f + 0.45f * (kPolyDefaultSensitivity - s) / kPolyDefaultSensitivity;
}

int polyWindowSize (double sr) { return sr > 50000.0 ? 8192 : 4096; } // ~90 ms: resolves low guitar and piano notes

namespace
{
// ---- the model detector ----

// Thresholds of the second note-creation pass that finds weaker candidates (basic-pitch's defaults: 0.5, 0.3). On
// the benchmark's dev split they add 37% more notes, about 8% of them real, recall +3.6%.
constexpr double kWeakOnset = 0.3, kWeakFrame = 0.2;

// How strongly the network saw a note, 0..1: the geometric mean of its mean note posterior and the onset at its
// start (dev split: area under ROC 0.89 for telling real notes from false ones, vs 0.81 for the posterior alone).
// Sure notes with a score of 0.6 were 88% real, 0.7: 97%.
float modelScore (const basicpitch::NoteEvent& e)
{
    return std::sqrt (std::max (0.0f, e.amplitude * e.onsetPeak));
}

// Fills result.notes from basic-pitch: its notes at its default thresholds are the sure set (polyConf >= 0.5), a
// pass at lower thresholds adds candidates where none of them is (polyConf < 0.5). Each note's pitch curve follows
// the network's contour output near its key, refined on the partials' spectral peaks (the contour has 33-cent
// bins); its level curve is the harmonic level of that pitch in the audio, on the classical detector's scale.
void modelNotes (const float* x, int n, AnalysisResult& result, std::atomic<float>* progress, const std::atomic<bool>* cancel)
{
    namespace bp = basicpitch;
    auto& a = result.analysis;
    const double sr = a.sampleRate;
    bp::Posteriors post;
    {
        const auto y = bp::resample (x, n, sr, bp::kSampleRate);
        if (! bp::runModel (y.data(), (int) y.size(), post, progress, cancel, 0.0f, 0.85f))
            return;
    }
    auto events = bp::createNotes (post);
    const size_t sure = events.size();
    for (const auto& e : bp::createNotes (post, kWeakOnset, kWeakFrame))
    {
        // basic-pitch clears the keys next to a note too, so a candidate there is that note's smear
        bool taken = false;
        for (size_t i = 0; i < sure && ! taken; ++i)
            taken = std::abs (events[i].pitch - e.pitch) <= 1 && events[i].start < e.end && e.start < events[i].end;
        if (! taken)
            events.push_back (e);
    }

    // per model frame of each note: pitch (contour peak within a semitone of the key, then spectral peaks within
    // 40 cents of that) and harmonic level, one spectrum per frame for all notes sounding in it
    const int T = post.frames;
    std::vector<std::vector<int>> sounding ((size_t) T);
    std::vector<std::vector<float>> pitch (events.size()), level (events.size());
    for (size_t i = 0; i < events.size(); ++i)
    {
        const auto& e = events[i];
        pitch[i] = bp::pitchBends (post, e, true, 3);
        for (auto& b : pitch[i])
            b = (float) e.pitch + b / 3.0f;
        level[i].assign (pitch[i].size(), 0.0f);
        for (int t = e.start; t < e.end; ++t)
            sounding[(size_t) t].push_back ((int) i);
    }
    HarmonicProbe probe ({ x, 0, n }, sr);
    for (int t = 0; t < T; ++t)
    {
        if (sounding[(size_t) t].empty())
            continue;
        if (cancel != nullptr && cancel->load())
            return;
        probe.analyse (bp::frameTime (t) * sr);
        for (int i : sounding[(size_t) t])
        {
            float& m = pitch[(size_t) i][(size_t) (t - events[(size_t) i].start)];
            const float refined = probe.refinePitch (m, 40.0f);
            if (refined > 0.0f)
                m = refined;
            level[(size_t) i][(size_t) (t - events[(size_t) i].start)] = probe.level (m);
        }
        if (progress != nullptr && (t & 63) == 0)
            *progress = 0.85f + 0.15f * (float) t / (float) T;
    }
    float maxLevel = 0.0f;
    for (const auto& l : level)
        for (float v : l) maxLevel = std::max (maxLevel, v);

    const int numFrames = n / a.hop + 1;
    auto& notes = result.notes;
    for (size_t i = 0; i < events.size(); ++i)
    {
        const auto& e = events[i];
        auto& pc = pitch[i];
        // a 3-frame median keeps a single stray estimate (a neighbour's partial) out of the curve
        if (pc.size() >= 3)
        {
            const auto raw = pc;
            for (size_t j = 1; j + 1 < raw.size(); ++j)
                pc[j] = std::max (std::min (raw[j - 1], raw[j]), std::min (std::max (raw[j - 1], raw[j]), raw[j + 1]));
        }
        Note nt;
        // the onset frame's centre lies on average 6 ms after the attack (benchmark): start a frame earlier, so the
        // note's strike is inside it, as the classical detector's notes start just before the attack
        const double start = std::max (0.0, bp::frameTime (e.start) - (double) bp::kHop / bp::kSampleRate);
        nt.startFrame = std::clamp ((int) std::lround (start * sr / a.hop), 0, numFrames - 1);
        nt.endFrame = std::clamp ((int) std::lround (bp::frameTime (e.end) * sr / a.hop), 0, numFrames);
        if (nt.endFrame - nt.startFrame < 2)
            continue;
        const int len = nt.endFrame - nt.startFrame;
        nt.polyMidi.resize ((size_t) len);
        nt.polyAmp.resize ((size_t) len);
        // model frames -> analysis frames, by time (model frames are not evenly spaced across window joins)
        int j = e.start;
        for (int k = 0; k < len; ++k)
        {
            const double t = (double) (nt.startFrame + k) * a.hop / sr;
            while (j < e.end - 1 && bp::frameTime (j + 1) <= t) ++j;
            const size_t u = (size_t) (j - e.start);
            float f = 0.0f;
            if (j < e.end - 1 && t > bp::frameTime (j))
                f = (float) ((t - bp::frameTime (j)) / (bp::frameTime (j + 1) - bp::frameTime (j)));
            const size_t u1 = std::min (u + 1, pc.size() - 1);
            nt.polyMidi[(size_t) k] = pc[u] + (pc[u1] - pc[u]) * f;
            const float v = level[i][u] + (level[i][u1] - level[i][u]) * f;
            nt.polyAmp[(size_t) k] = maxLevel > 0.0f ? std::sqrt (std::max (0.0f, v) / maxLevel) : 0.0f; // as the classical path
        }
        const float s = modelScore (e);
        nt.polyConf = i < sure ? 0.5f + 0.5f * std::clamp ((s - 0.4f) / 0.5f, 0.0f, 1.0f)
                               : 0.5f * std::clamp ((s - 0.1f) / 0.5f, 0.02f, 0.98f);
        nt.origCenter = polyCenter (nt);
        nt.outStart = nt.inStart (a.hop);
        nt.outEnd = nt.inEnd (a.hop);
        notes.push_back (std::move (nt));
    }
    std::sort (notes.begin(), notes.end(), [] (const Note& p, const Note& q)
               { return p.startFrame != q.startFrame ? p.startFrame < q.startFrame : p.origCenter < q.origCenter; });
    if (progress != nullptr)
        *progress = 1.0f;
}
} // namespace

// One analysis pass. The classical detector leaves a raw 0..1 score in polyConf (see analyzePolyphonic).
static AnalysisResult analyzeOnce (const float* x, int n, double sr, std::atomic<float>* progress, const std::atomic<bool>* cancel,
                                   const PolySettings& set, float progressFrom, float progressTo)
{
    AnalysisResult result;
    auto& a = result.analysis;
    a.sampleRate = sr;
    a.hop = analysisHopFor (sr);
    a.numSamples = n;
    a.poly = true;
    const int numFrames = n / a.hop + 1;
    a.midi.assign ((size_t) numFrames, 0.0f);
    a.voiced.assign ((size_t) numFrames, 0);
    a.rawHz.assign ((size_t) numFrames, 0.0f);
    a.aperiodicity.assign ((size_t) numFrames, 1.0f);
    a.rms.assign ((size_t) numFrames, 0.0f);

    // prefix sums of energy for quick windowed RMS
    std::vector<double> e2 ((size_t) n + 1, 0.0);
    for (int i = 0; i < n; ++i)
        e2[(size_t) i + 1] = e2[(size_t) i] + (double) x[i] * x[i];
    auto rmsOver = [&] (int c, int half)
    {
        const int s = std::clamp (c - half, 0, n), e = std::clamp (c + half, 0, n);
        return e > s ? (float) std::sqrt ((e2[(size_t) e] - e2[(size_t) s]) / (2.0 * half)) : 0.0f;
    };
    for (int k = 0; k < numFrames; ++k)
        a.rms[(size_t) k] = rmsOver (k * a.hop, a.hop);
    a.maxRms = numFrames > 0 ? *std::max_element (a.rms.begin(), a.rms.end()) : 0.0f;
    if (n < a.hop * 8)
        return result;
    if (set.useModel)
    {
        modelNotes (x, n, result, progress, cancel);
        return result;
    }

    // tuned on randomised piano and plucked-string chord material, then (odd/even, fundamental, octave and
    // re-strike values) on rendered piano and guitar recordings of chorales, comping and strums (Tools/bench)
    constexpr double P_nu = 0.33,      // spectral whitening strength
                     P_gamma = 0.75,   // how quickly the per-frame search stops adding notes
                     P_fund = 0.25,    // a weak fundamental still counts if this strong relative to the partials
                     P_first = 0.1,    // weakest note relative to the strongest in a frame
                     P_short = 0.3, P_long = 0.08, // how much a short / long note must stand out to be kept
                     P_oddeven = 0.6,  // odd vs even partial balance below which a note is an octave ghost
                     P_pen = 0.35,     // salience penalty for ghost-like candidates
                     P_octLow = 0.7;   // salience the note an octave or a twelfth below needs to take over
    constexpr float P_restrike = -1.0f,     // per-note re-strike score (log deviation + log level rise) at an onset
                    P_restrikeLevel = -0.7f; // level a re-strike must reach, relative to the note's loudest (log)
    const int N = polyWindowSize (sr);
    const int M = 2 * N; // zero-padded for finer peak positions
    const FFT fft (orderOf (M));
    const auto win = periodicHann (N);
    const double binHz = sr / M;
    const int kMax = std::min (M / 2 - 2, (int) (std::min (8000.0, 0.45 * sr) / binHz));
    const int H = 2 * a.hop; // detection hop (~11.6 ms at 44.1 kHz)
    const int T = n / H + 1;
    const float ampScale = 4.0f / (float) N; // |X| of a sinusoid -> its amplitude

    // ---- spectral whitening bands (critical-band-like, Klapuri 2006) ----
    std::vector<double> centres;
    for (int b = 0;; ++b)
    {
        const double c = 229.0 * (std::pow (10.0, (b + 1) / 21.4) - 1.0);
        centres.push_back (c);
        if (c > kMax * binHz)
            break;
    }
    const int B = (int) centres.size();

    // ---- candidate grid: 1/5 semitone ----
    std::vector<double> grid;
    for (double m = set.minMidi; m <= set.maxMidi + 1.0e-6; m += 0.2)
        grid.push_back (m);

    constexpr double alpha = 27.0, beta = 320.0; // harmonic weights for a ~93 ms window
    const double gridHalf = std::exp2 (0.1 / 12.0) - 1.0;
    std::vector<uint8_t> peakFlag ((size_t) kMax + 2, 0);
    // Value of each partial of f0: the strongest real spectral peak within tolerance (0 if none).
    auto partials = [&] (const std::vector<float>& Y, double f0, int maxH, std::vector<int>& bins, std::vector<float>& vals)
    {
        bins.assign ((size_t) maxH, -1);
        vals.assign ((size_t) maxH, 0.0f);
        for (int m = 1; m <= maxH; ++m)
        {
            const double fm = m * f0;
            const double tolHz = std::min (fm * (gridHalf + 0.0001 * m * m), 0.3 * f0); // strings run sharp higher up
            const int lo = std::max (1, (int) std::floor ((fm - tolHz) / binHz) - 1), hi = std::min (kMax, (int) std::ceil ((fm + tolHz) / binHz) + 1);
            if (lo > kMax) break;
            int best = -1;
            for (int k = lo; k <= hi; ++k)
                if (peakFlag[(size_t) k] && Y[(size_t) k] > 0.0f && (best < 0 || Y[(size_t) k] > Y[(size_t) best])) best = k;
            if (best >= 0)
            {
                bins[(size_t) m - 1] = best;
                vals[(size_t) m - 1] = Y[(size_t) best];
            }
        }
    };
    std::vector<int> pb;
    std::vector<float> pv;
    auto salienceAt = [&] (const std::vector<float>& Y, double f0, int maxH)
    {
        partials (Y, f0, maxH, pb, pv);
        double s = 0.0, odd = 0.0, even = 0.0;
        for (int m = 1; m <= maxH; ++m)
        {
            const double v = pv[(size_t) m - 1];
            s += (f0 + alpha) / (m * f0 + beta) * v;
            if (m <= 8) (m % 2 ? odd : even) += v;
        }
        // a real string or piano note has its fundamental (it can be weak and smeared, so look at the level
        // there, not just for a clean peak); a "note" an octave below a real one only has even partials
        if (pv[0] <= 0.0f)
        {
            const int k1 = (int) std::lround (f0 / binHz);
            float atF = 0.0f, strongest = 0.0f;
            for (int k = std::max (1, k1 - 1); k <= std::min (kMax, k1 + 1); ++k) atF = std::max (atF, Y[(size_t) k]);
            for (float v : pv) strongest = std::max (strongest, v);
            if (atF >= (float) P_fund * strongest && strongest > 0.0f)
            {
                s += (f0 + alpha) / (f0 + beta) * atF;
                odd += atF;
            }
            else
                s *= P_pen;
        }
        if (odd < P_oddeven * even) s *= P_pen;
        return s;
    };
    auto harmonicsFor = [&] (double f0) { return std::max (1, std::min (30, (int) (kMax * binHz / f0))); };

    // lobe of the zero-padded Hann window (offsets in padded bins)
    const float lobe[] = { 1.0f, 0.849f, 0.5f, 0.17f, 0.02f };

    std::vector<std::vector<Candidate>> found ((size_t) T);
    struct Peak { float hz, mag; };
    std::vector<std::vector<Peak>> framePeaks ((size_t) T); // for following notes after detection loses them
    std::vector<float> flux ((size_t) T, 0.0f);
    std::vector<cpx> buf ((size_t) M);
    std::vector<float> mag ((size_t) kMax + 2), Y ((size_t) kMax + 2), YR ((size_t) kMax + 2), YD ((size_t) kMax + 2),
        logMag ((size_t) kMax + 2), prevLog ((size_t) kMax + 2, 0.0f), gamma ((size_t) kMax + 2);
    std::vector<double> sal (grid.size());

    float maxWinRms = 0.0f;
    for (int t = 0; t < T; ++t)
        maxWinRms = std::max (maxWinRms, rmsOver (t * H, N / 2));
    const float gate = maxWinRms * std::pow (10.0f, -55.0f / 20.0f);
    const float sigmaFloor = 1.0e-4f / ampScale;

    for (int t = 0; t < T; ++t)
    {
        if (cancel != nullptr && cancel->load())
            return result;
        if (progress != nullptr && (t & 31) == 0)
            *progress = progressFrom + (progressTo - progressFrom) * 0.9f * (float) t / (float) T;

        const int c = t * H;
        for (int i = 0; i < M; ++i)
        {
            const int s = c - N / 2 + i;
            buf[(size_t) i] = (i < N && s >= 0 && s < n) ? cpx (x[s] * win[(size_t) i], 0.0f) : cpx (0.0f, 0.0f);
        }
        fft.forward (buf.data());
        for (int k = 0; k <= kMax + 1; ++k)
            mag[(size_t) k] = std::abs (buf[(size_t) k]);

        // onset strength: compressed spectral flux
        double fl = 0.0;
        for (int k = 1; k <= kMax; ++k)
        {
            logMag[(size_t) k] = std::log1p (1000.0f * mag[(size_t) k] * ampScale);
            fl += std::max (0.0f, logMag[(size_t) k] - prevLog[(size_t) k]);
        }
        flux[(size_t) t] = (float) fl;
        std::swap (logMag, prevLog);

        if (rmsOver (c, N / 2) < gate)
            continue;

        // whitening: flatten the spectral envelope so every note's partials count, loud or soft
        std::vector<double> bandGain ((size_t) B, 1.0);
        for (int b = 0; b < B; ++b)
        {
            const double lo = b > 0 ? centres[(size_t) b - 1] : 0.0, mid = centres[(size_t) b],
                         hi = b + 1 < B ? centres[(size_t) b + 1] : mid * 1.3;
            double sum = 0.0, wsum = 0.0;
            for (int k = std::max (1, (int) (lo / binHz)); k <= std::min (kMax, (int) (hi / binHz)); ++k)
            {
                const double f = k * binHz;
                const double w = f < mid ? (f - lo) / std::max (1.0, mid - lo) : (hi - f) / std::max (1.0, hi - mid);
                if (w <= 0.0) continue;
                sum += w * mag[(size_t) k] * mag[(size_t) k];
                wsum += w;
            }
            const double sigma = std::max ((double) sigmaFloor, std::sqrt (sum / std::max (1.0e-9, wsum)));
            bandGain[(size_t) b] = std::pow (sigma, P_nu - 1.0);
        }
        for (int k = 0; k <= kMax + 1; ++k)
        {
            const double f = k * binHz;
            int b = 0;
            while (b + 1 < B && centres[(size_t) b + 1] < f) ++b;
            double g;
            if (f <= centres[0]) g = bandGain[0];
            else if (b + 1 >= B) g = bandGain[(size_t) B - 1];
            else
            {
                const double u = (f - centres[(size_t) b]) / (centres[(size_t) b + 1] - centres[(size_t) b]);
                g = bandGain[(size_t) b] * (1.0 - u) + bandGain[(size_t) b + 1] * u;
            }
            gamma[(size_t) k] = (float) g;
            Y[(size_t) k] = (float) g * mag[(size_t) k];
        }

        // real spectral peaks above the local noise floor
        {
            std::vector<float> sorted (mag.begin() + 1, mag.begin() + kMax);
            std::nth_element (sorted.begin(), sorted.begin() + (long) (sorted.size() / 2), sorted.end());
            const float floorMag = 4.0f * sorted[sorted.size() / 2];
            std::fill (peakFlag.begin(), peakFlag.end(), 0);
            for (int k = 2; k < kMax; ++k)
                if (mag[(size_t) k] > floorMag && mag[(size_t) k] >= mag[(size_t) k - 1] && mag[(size_t) k] > mag[(size_t) k + 1])
                {
                    peakFlag[(size_t) k] = 1;
                    framePeaks[(size_t) t].push_back ({ (float) (refinePeak (mag.data(), k) * binHz), mag[(size_t) k] });
                }
        }

        // iterative estimation and cancellation
        YR = Y;
        std::fill (YD.begin(), YD.end(), 0.0f);
        double sumSal = 0.0, prevScore = 0.0, firstSal = 0.0;
        for (int j = 0; j < set.maxPolyphony; ++j)
        {
            size_t best = 0;
            for (size_t gi = 0; gi < grid.size(); ++gi)
            {
                const double f0 = hzOf (grid[gi]);
                sal[gi] = salienceAt (YR, f0, harmonicsFor (f0));
                if (sal[gi] > sal[best]) best = gi;
            }
            double bestMidi = grid[best], bestSal = sal[best];
            for (double d = -0.2; d <= 0.2001; d += 0.025)
            {
                const double m = grid[best] + d, f0 = hzOf (m);
                const double s = salienceAt (YR, f0, harmonicsFor (f0));
                if (s > bestSal) { bestSal = s; bestMidi = m; }
            }
            // Octave check: the partials of a note are also the even partials of the note an octave below,
            // and the weighting can favour the upper one. If the lower note has partials of its own in
            // between, it is the real note.
            for (int d : { 2, 3 })
            {
                const double fLow = hzOf (bestMidi) / d;
                if (midiOfHz (fLow) < set.minMidi - 0.01) continue;
                partials (YR, hzOf (bestMidi), 4, pb, pv);
                double own = 0.0;
                for (float v : pv) own += v;
                const float ownFundamental = pv[0];
                partials (YR, fLow, 8, pb, pv);
                double between = 0.0;
                for (int m = 2; m <= 8; ++m)
                    if (m % d != 0) between += pv[(size_t) m - 1];
                const bool lowPeak = pv[0] > 0.0f;
                float lowF = pv[0];
                {
                    const int k1 = (int) std::lround (fLow / binHz);
                    for (int k = std::max (1, k1 - 1); k <= std::min (kMax, k1 + 1); ++k) lowF = std::max (lowF, YR[(size_t) k]);
                }
                between += lowF;
                const double sl = salienceAt (YR, fLow, harmonicsFor (fLow));
                const bool convincing = d == 2 ? (lowF >= 0.15f * ownFundamental && between >= 0.3 * own)
                                               : (lowPeak && lowF >= 0.5f * ownFundamental && between >= 0.5 * own);
                if (convincing && sl >= P_octLow * bestSal)
                {
                    bestMidi = midiOfHz (fLow);
                    bestSal = sl;
                    for (double dd = -0.1; dd <= 0.1001; dd += 0.025)
                    {
                        const double s2 = salienceAt (YR, hzOf (midiOfHz (fLow) + dd), harmonicsFor (fLow));
                        if (s2 > bestSal) { bestSal = s2; bestMidi = midiOfHz (fLow) + dd; }
                    }
                    break;
                }
            }
            if (bestSal <= 0.0)
                break;
            const double score = (sumSal + bestSal) / std::pow ((double) (j + 1), P_gamma);
            // Dense-chord mode keeps going while a candidate is still strong: finds notes doubled on a strong
            // bass note's partials (common piano and open-guitar voicings), at the cost of some octave ghosts.
            const bool strongEnough = set.denseChords && bestSal >= 0.5 * firstSal;
            if (j > 0 && (score <= prevScore || bestSal < P_first * firstSal / std::max (0.25f, set.sensitivity)) && ! strongEnough)
                break;
            if (j == 0) firstSal = bestSal;
            sumSal += bestSal;
            prevScore = score;

            const double f0 = hzOf (bestMidi);
            const int maxH = harmonicsFor (f0);
            partials (YR, f0, maxH, pb, pv);
            const auto bins = pb;
            const auto vals = pv;

            // refined pitch from the strongest low partials; level from the part of each partial not yet explained
            double fsum = 0.0, fw = 0.0, energy = 0.0, energyLow = 0.0;
            const int refineUpTo = f0 < 150.0 ? 4 : 8; // low strings' upper partials run sharp; trust the lowest ones
            for (int m = 0; m < maxH; ++m)
            {
                const int k = bins[(size_t) m];
                if (k < 0) continue;
                const float share = Y[(size_t) k] > 0.0f ? std::min (1.0f, YR[(size_t) k] / Y[(size_t) k]) : 0.0f;
                if (m < 20)
                    energy += (double) mag[(size_t) k] * mag[(size_t) k] * share * share;
                if (m < 2)
                    energyLow += (double) mag[(size_t) k] * mag[(size_t) k] * share * share;
                if (m < refineUpTo)
                {
                    const double w = YR[(size_t) k];
                    fsum += w * refinePeak (mag.data(), k) * binHz / (double) (m + 1);
                    fw += w;
                }
            }
            const double refined = fw > 0.0 ? midiOfHz (fsum / fw) : bestMidi;
            // what is left of a note already found this frame is not a second note at the same pitch
            bool duplicate = false;
            for (const auto& prior : found[(size_t) t])
                if (std::abs (prior.midi - bestMidi) < 0.6) duplicate = true;
            if (! duplicate)
                found[(size_t) t].push_back ({ (float) (std::abs (refined - bestMidi) < 0.3 ? refined : bestMidi),
                                           (float) bestSal, (float) std::sqrt (energy) * ampScale, (float) std::sqrt (energyLow) * ampScale });

            // cancel this note from the residual, but only as much of each partial as a smooth spectrum allows:
            // a partial it shares with another note keeps that note's part
            for (int m = 0; m < maxH; ++m)
            {
                const int k = bins[(size_t) m];
                if (k < 0) continue;
                double nsum = 0.0;
                int ncnt = 0;
                for (int q = std::max (0, m - 1); q <= std::min (maxH - 1, m + 1); ++q)
                    if (bins[(size_t) q] >= 0) { nsum += vals[(size_t) q]; ++ncnt; }
                const float smooth = std::min (vals[(size_t) m], (float) (nsum / std::max (1, ncnt)));
                const float v = (float) ((f0 + alpha) / ((m + 1) * f0 + beta) / ((f0 + alpha) / (f0 + beta))) * smooth;
                for (int d = -4; d <= 4; ++d)
                {
                    const int kk = k + d;
                    if (kk < 0 || kk > kMax + 1) continue;
                    YD[(size_t) kk] += v * lobe[std::abs (d)];
                }
            }
            for (int k = 0; k <= kMax + 1; ++k)
                YR[(size_t) k] = std::max (0.0f, Y[(size_t) k] - YD[(size_t) k]);
        }

    }

    // ---- onsets: peaks of the spectral flux above a moving median ----
    std::vector<uint8_t> onset ((size_t) T, 0);
    {
        float fmax = *std::max_element (flux.begin(), flux.end());
        for (int t = 2; t < T - 2; ++t)
        {
            std::vector<float> around;
            for (int u = std::max (0, t - 10); u <= std::min (T - 1, t + 10); ++u) around.push_back (flux[(size_t) u]);
            const float thr = 1.5f * median (around) + 0.04f * fmax;
            const float f = flux[(size_t) t];
            if (f > thr && f >= flux[(size_t) t - 1] && f >= flux[(size_t) t + 1] && f > flux[(size_t) t - 2] && f >= flux[(size_t) t + 2])
                onset[(size_t) t] = 1;
        }
    }

    // ---- track candidates over time ----
    std::vector<Track> open, done;
    const int maxGap = std::max (3, (int) std::lround (0.07 * sr / H));
    for (int t = 0; t < T; ++t)
    {
        auto cands = found[(size_t) t];
        std::sort (cands.begin(), cands.end(), [] (const Candidate& p, const Candidate& q) { return p.salience > q.salience; });
        std::vector<uint8_t> used (open.size(), 0);
        for (auto& cd : cands)
        {
            int best = -1;
            float bestD = 0.55f;
            for (size_t i = 0; i < open.size(); ++i)
            {
                if (used[i]) continue;
                const float d = std::abs (cd.midi - open[i].lastMidi());
                if (d < bestD) { bestD = d; best = (int) i; }
            }
            if (best >= 0)
            {
                auto& tr = open[(size_t) best];
                // fill a short dropout by holding the last values
                while (tr.t1() < t - 1)
                {
                    tr.midi.push_back (tr.midi.back());
                    tr.sal.push_back (tr.sal.back() * 0.5f);
                    tr.amp.push_back (tr.amp.back());
                    tr.low.push_back (tr.low.back());
                }
                tr.midi.push_back (cd.midi);
                tr.sal.push_back (cd.salience);
                tr.amp.push_back (cd.amp);
                tr.low.push_back (cd.ampLow);
                tr.lastSeen = t;
                used[(size_t) best] = 1;
            }
            else
            {
                Track tr;
                tr.t0 = t;
                tr.lastSeen = t;
                tr.midi.push_back (cd.midi);
                tr.sal.push_back (cd.salience);
                tr.amp.push_back (cd.amp);
                tr.low.push_back (cd.ampLow);
                open.push_back (std::move (tr));
                used.push_back (1);
            }
        }
        for (size_t i = 0; i < open.size();)
        {
            if (open[i].lastSeen < t - maxGap)
            {
                done.push_back (std::move (open[i]));
                open.erase (open.begin() + (long) i);
            }
            else
                ++i;
        }
    }
    for (auto& tr : open) done.push_back (std::move (tr));
    for (auto& tr : done) // drop held values after the last real detection
    {
        const int keep = tr.lastSeen - tr.t0 + 1;
        tr.midi.resize ((size_t) keep);
        tr.sal.resize ((size_t) keep);
        tr.amp.resize ((size_t) keep);
        tr.low.resize ((size_t) keep);
    }

    // ---- join fragments of one note (a dropout, or a frame or two of an octave confusion) ----
    std::sort (done.begin(), done.end(), [] (const Track& p, const Track& q) { return p.t0 < q.t0; });
    {
        const int joinGap = (int) std::lround (0.4 * sr / H); // a held note can't vanish and come back unless struck again
        for (size_t i = 0; i < done.size(); ++i)
        {
            if (done[i].midi.empty()) continue;
            for (size_t j = i + 1; j < done.size(); ++j)
            {
                auto& p = done[i];
                auto& q = done[j];
                if (q.midi.empty()) continue;
                if (q.t0 > p.t1() + joinGap) break;
                if (q.t0 <= p.t1() - 2) continue;
                if (std::abs (median (q.midi) - median (p.midi)) > 0.4f) continue;
                // a real re-strike: an onset at the join and the level jumps up
                bool restruck = false;
                for (int t = std::max (0, q.t0 - 3); t <= std::min (T - 1, q.t0 + 2); ++t)
                    if (onset[(size_t) t]) restruck = true;
                const float before = p.low.back();
                const float after = *std::max_element (q.low.begin(), q.low.begin() + std::min<long> ((long) (0.5 * N / H) + 2, (long) q.low.size()));
                if (restruck && after > 1.35f * before) continue;
                while (p.t1() < q.t0 - 1)
                {
                    p.midi.push_back (p.midi.back());
                    p.sal.push_back (p.sal.back() * 0.5f);
                    p.amp.push_back (p.amp.back());
                    p.low.push_back (p.low.back());
                }
                const int skip = p.t1() - q.t0 + 1;
                for (size_t u = (size_t) std::max (0, skip); u < q.midi.size(); ++u)
                {
                    p.midi.push_back (q.midi[u]);
                    p.sal.push_back (q.sal[u]);
                    p.amp.push_back (q.amp[u]);
                    p.low.push_back (q.low[u]);
                }
                p.lastSeen = std::max (p.lastSeen, q.lastSeen);
                q.midi.clear();
            }
        }
        done.erase (std::remove_if (done.begin(), done.end(), [] (const Track& tr) { return tr.midi.empty(); }), done.end());
    }

    // ---- split re-struck notes at onsets ----
    std::vector<Track> tracks;
    for (auto& tr : done)
    {
        Track cur = tr;
        for (;;)
        {
            int cut = -1;
            // the long window smears an attack over ~half a window, so look that far ahead for the rise
            const int ahead = std::max (4, (int) std::lround (0.5 * N / H) + 2);
            for (int t = cur.t0 + 4; t <= cur.t1() - 4; ++t)
            {
                if (! onset[(size_t) t]) continue;
                const int i = t - cur.t0;
                float pre = 0.0f, post = 0.0f;
                for (int u = i - 4; u < i; ++u) pre += cur.low[(size_t) u];
                pre /= 4.0f;
                for (int u = i; u < std::min ((int) cur.low.size(), i + ahead); ++u) post = std::max (post, cur.low[(size_t) u]);
                if (post > 1.35f * pre) { cut = i; break; }
            }
            if (cut < 0) break;
            Track first = cur, second;
            first.midi.resize ((size_t) cut); first.sal.resize ((size_t) cut); first.amp.resize ((size_t) cut); first.low.resize ((size_t) cut);
            second.t0 = cur.t0 + cut;
            second.midi.assign (cur.midi.begin() + cut, cur.midi.end());
            second.sal.assign (cur.sal.begin() + cut, cur.sal.end());
            second.amp.assign (cur.amp.begin() + cut, cur.amp.end());
            second.low.assign (cur.low.begin() + cut, cur.low.end());
            second.lastSeen = cur.lastSeen;
            tracks.push_back (std::move (first));
            cur = std::move (second);
        }
        tracks.push_back (std::move (cur));
    }

    // ---- clean up: too short, too quiet, or a harmonic ghost of a louder note ----
    float maxAmp = 0.0f;
    for (auto& tr : tracks)
        for (float v : tr.amp) maxAmp = std::max (maxAmp, v);
    const int minLen = std::max (4, (int) std::lround (0.075 * sr / H));
    // loudest note level per frame, to judge how much each note stands out
    std::vector<float> frameMax ((size_t) T, 0.0f);
    for (auto& tr : tracks)
        for (size_t u = 0; u < tr.amp.size(); ++u)
            frameMax[(size_t) tr.t0 + u] = std::max (frameMax[(size_t) tr.t0 + u], tr.amp[u]);
    std::vector<uint8_t> keep (tracks.size(), 1);
    std::vector<float> standOut (tracks.size(), 0.0f); // the note's mean level relative to the loudest note with it
    for (size_t i = 0; i < tracks.size(); ++i)
    {
        const auto& tr = tracks[i];
        const float peak = *std::max_element (tr.amp.begin(), tr.amp.end());
        if ((int) tr.midi.size() < minLen || peak < maxAmp * std::pow (10.0f, -42.0f / 20.0f) / std::max (0.25f, set.sensitivity))
            keep[i] = 0;
        // a short note far below everything sounding with it is usually a stray partial
        double rel = 0.0;
        for (size_t u = 0; u < tr.amp.size(); ++u)
            rel += tr.amp[u] / std::max (1.0e-9f, frameMax[(size_t) tr.t0 + u]);
        rel /= (double) tr.amp.size();
        standOut[i] = (float) rel;
        const bool shortNote = (double) tr.midi.size() * H < 0.25 * sr;
        if (rel < (shortNote ? P_short : P_long) / std::max (0.25f, set.sensitivity))
            keep[i] = 0;
    }
    for (size_t i = 0; i < tracks.size(); ++i)
    {
        if (! keep[i]) continue;
        const auto& hi = tracks[i];
        const float hm = median (hi.midi);
        for (size_t j = 0; j < tracks.size() && keep[i]; ++j)
        {
            if (i == j || ! keep[j]) continue;
            const auto& lo = tracks[j];
            const float interval = hm - median (lo.midi);
            bool harmonic = false;
            for (float h : { 12.0f, 19.02f, 24.0f, 27.86f, 31.02f })
                if (std::abs (interval - h) < 0.35f) harmonic = true;
            if (! harmonic) continue;
            const int s = std::max (hi.t0, lo.t0), e = std::min (hi.t1(), lo.t1());
            if (e - s + 1 < 0.6 * (double) hi.midi.size()) continue;
            float ah = 0.0f, al = 0.0f;
            for (int t = s; t <= e; ++t) { ah += hi.amp[(size_t) (t - hi.t0)]; al += lo.amp[(size_t) (t - lo.t0)]; }
            if (ah < 0.18f * al)
                keep[i] = 0;
        }
    }

    // ---- follow each note for as long as its own partials are still there ----
    // The frame-by-frame search stops reporting a note once louder ones dominate (an upper string of a strum
    // dies away faster than the bass); its partials are still clearly present, so keep it going until they
    // are gone, another note's harmonics make it ambiguous, or it is struck again.
    {
        auto peakNear = [&] (int t, double hz, double cents) -> float
        {
            float best = 0.0f;
            for (const auto& pk : framePeaks[(size_t) t])
                if (std::abs (1200.0 * std::log2 (pk.hz / hz)) < cents) best = std::max (best, pk.mag);
            return best;
        };
        auto ambiguous = [&] (size_t self, int t, double hz)
        {
            for (size_t j = 0; j < tracks.size(); ++j)
            {
                if (j == self || ! keep[j]) continue;
                const auto& o = tracks[j];
                if (t < o.t0 || t > o.t1()) continue;
                const double fo = hzOf (o.midi[(size_t) (t - o.t0)]);
                for (int h = 2; h <= 8; ++h)
                    if (std::abs (1200.0 * std::log2 (h * fo / hz)) < 40.0) return true;
            }
            return false;
        };
        auto restruckAt = [&] (size_t self, int t, float m)
        {
            for (size_t j = 0; j < tracks.size(); ++j)
                if (j != self && keep[j] && tracks[j].t0 == t && std::abs (median (tracks[j].midi) - m) < 0.5f) return true;
            return false;
        };
        for (size_t i = 0; i < tracks.size(); ++i)
        {
            if (! keep[i]) continue;
            auto& tr = tracks[i];
            const float m = tr.midi.back();
            const double hz = hzOf (m);
            // reference level of the fundamental and 2nd partial near the end of the detected part
            float ref1 = 0.0f, ref2 = 0.0f;
            for (int t = std::max (tr.t0, tr.t1() - 4); t <= tr.t1(); ++t)
            {
                ref1 = std::max (ref1, peakNear (t, hz, 35.0));
                ref2 = std::max (ref2, peakNear (t, 2.0 * hz, 35.0));
            }
            if (ref1 <= 0.0f) continue;
            int misses = 0;
            for (int t = tr.t1() + 1; t < T; ++t)
            {
                if (restruckAt (i, t, m) || ambiguous (i, t, hz)) break;
                const float p1 = peakNear (t, hz, 35.0), p2 = peakNear (t, 2.0 * hz, 35.0);
                const bool present = p1 >= 0.03f * ref1 && (ref2 <= 0.0f || p2 >= 0.02f * ref2 || p1 >= 0.3f * ref1);
                if (! present)
                {
                    if (++misses > 2) break;
                }
                else misses = 0;
                const float decay = std::min (1.0f, p1 / std::max (1.0e-9f, peakNear (tr.t1(), hz, 35.0) + 1.0e-9f));
                tr.midi.push_back (m);
                tr.sal.push_back (0.0f);
                tr.amp.push_back (tr.amp.back() * decay);
                tr.low.push_back (tr.low.back() * decay);
            }
            while (! tr.amp.empty() && tr.sal.back() == 0.0f && peakNear (tr.t1(), hz, 35.0) < 0.03f * ref1)
            {
                tr.midi.pop_back(); tr.sal.pop_back(); tr.amp.pop_back(); tr.low.pop_back();
            }
            if (tr.midi.empty()) { keep[i] = 0; continue; }
            // and back to where it was struck, if the long window found it late
            const int earliest = std::max (0, tr.t0 - (int) std::lround (0.3 * sr / H));
            while (tr.t0 > earliest)
            {
                const int t = tr.t0 - 1;
                if (ambiguous (i, t, hz)) break;
                const float p1 = peakNear (t, hz, 35.0);
                if (p1 < 0.1f * ref1) break;
                tr.t0 = t;
                tr.midi.insert (tr.midi.begin(), tr.midi.front());
                tr.sal.insert (tr.sal.begin(), 0.0f);
                tr.amp.insert (tr.amp.begin(), tr.amp.front());
                tr.low.insert (tr.low.begin(), tr.low.front());
                if (onset[(size_t) t]) break;
            }
        }
    }

    // ---- re-struck notes: per-note onsets ----
    // The same pitch struck again while it still rings (repeated chords, strums, a melody repeating a note)
    // seldom shows as a level jump through the long window, and the note following above runs straight
    // through it. Two cues of the note's own partials do show it: their phase stops following a steady
    // sinusoid (complex-domain onset detection, Bello et al. 2004) and their level dips (dampers, a pick
    // touching the string) and rises again. Another note struck at the same time disturbs the partials it
    // shares with this one, so those are left out.
    {
        constexpr int numH = 6;
        using Row = std::array<float, numH>;
        struct Cue
        {
            std::vector<Row> dev; // deviation of each partial from a steady sinusoid (< 0: lost in the noise)
            std::vector<Row> lm;  // log level of each partial
        };
        std::vector<Cue> cues (tracks.size());
        for (size_t i = 0; i < tracks.size(); ++i)
            if (keep[i])
            {
                cues[i].dev.assign (tracks[i].midi.size(), Row {});
                cues[i].lm.assign (tracks[i].midi.size(), Row {});
            }
        std::vector<cpx> X0 ((size_t) kMax + 2), X1 ((size_t) kMax + 2), X2 ((size_t) kMax + 2);
        std::vector<float> A0 ((size_t) kMax + 2);
        for (int t = 0; t < T; ++t)
        {
            if (cancel != nullptr && cancel->load())
                return result;
            bool needed = false;
            for (size_t i = 0; i < tracks.size() && ! needed; ++i)
                needed = keep[i] && t >= tracks[i].t0 - 2 && t <= tracks[i].t1();
            std::swap (X2, X1);
            std::swap (X1, X0);
            if (! needed)
            {
                std::fill (X0.begin(), X0.end(), cpx (0.0f, 0.0f));
                continue;
            }
            const int c = t * H;
            for (int i = 0; i < M; ++i)
            {
                const int s = c - N / 2 + i;
                buf[(size_t) i] = (i < N && s >= 0 && s < n) ? cpx (x[s] * win[(size_t) i], 0.0f) : cpx (0.0f, 0.0f);
            }
            fft.forward (buf.data());
            for (int k = 0; k <= kMax + 1; ++k)
            {
                X0[(size_t) k] = buf[(size_t) k];
                A0[(size_t) k] = std::abs (buf[(size_t) k]);
            }
            for (size_t i = 0; i < tracks.size(); ++i)
            {
                const auto& tr = tracks[i];
                if (! keep[i] || t < tr.t0 || t > tr.t1()) continue;
                const double f0 = hzOf (tr.midi[(size_t) (t - tr.t0)]);
                auto& lm = cues[i].lm[(size_t) (t - tr.t0)];
                auto& dev = cues[i].dev[(size_t) (t - tr.t0)];
                int kp[numH] = {};
                float strongest = 0.0f;
                for (int h = 0; h < numH; ++h)
                {
                    const int k = (int) std::lround ((h + 1) * f0 / binHz);
                    if (k + 2 > kMax)
                    {
                        lm[(size_t) h] = h > 0 ? lm[(size_t) h - 1] : 0.0f;
                        continue;
                    }
                    int best = k;
                    for (int kk = std::max (1, k - 2); kk <= k + 2; ++kk)
                        if (A0[(size_t) kk] > A0[(size_t) best]) best = kk;
                    lm[(size_t) h] = std::log (A0[(size_t) best] + sigmaFloor);
                    kp[h] = best;
                    strongest = std::max (strongest, std::abs (X1[(size_t) best]));
                }
                for (int h = 0; h < numH; ++h)
                {
                    const int k = kp[h];
                    const float a1 = k > 0 ? std::abs (X1[(size_t) k]) : 0.0f;
                    dev[(size_t) h] = -1.0f; // partials lost in the noise have a random phase
                    if (a1 < 0.05f * strongest || a1 <= sigmaFloor) continue;
                    const cpx pred = std::polar (a1, 2.0f * std::arg (X1[(size_t) k]) - std::arg (X2[(size_t) k]));
                    dev[(size_t) h] = std::abs (X0[(size_t) k] - pred) / a1;
                }
            }
        }

        // re-strike score of track i at its frame u, leaving out the partials in mask
        auto scoreAt = [&] (size_t i, int u, unsigned mask)
        {
            const auto& cu = cues[i];
            if (u < 4 || u + 7 >= (int) cu.lm.size()) return -1.0e9f;
            float devs[numH], rises[numH];
            int nd = 0, nr = 0;
            for (int h = 0; h < numH; ++h)
            {
                if (mask & (1u << h)) continue;
                float hi = -1.0e9f, lo = 1.0e9f, d = -1.0f;
                for (int v = u; v <= u + 7; ++v) hi = std::max (hi, cu.lm[(size_t) v][(size_t) h]);
                for (int v = u - 4; v <= u + 2; ++v) lo = std::min (lo, cu.lm[(size_t) v][(size_t) h]);
                for (int v = u - 2; v <= u + 6; ++v) d = std::max (d, cu.dev[(size_t) v][(size_t) h]);
                rises[nr++] = hi - lo;
                if (d >= 0.0f && nd < 3) devs[nd++] = d; // the lowest partials: the clearest phase
            }
            if (nr < 2 || nd < 1) return -1.0e9f;
            std::sort (devs, devs + nd);
            std::sort (rises, rises + nr);
            const float rise = nr % 2 ? rises[nr / 2] : 0.5f * (rises[nr / 2 - 1] + rises[nr / 2]);
            const float dv = nd % 2 ? devs[nd / 2] : 0.5f * (devs[nd / 2 - 1] + devs[nd / 2]);
            return std::log (dv + 1.0e-3f) + rise;
        };
        // partials of track i that a note starting near frame t (track j) shares
        auto sharedWith = [&] (size_t i, size_t j)
        {
            const double fi = hzOf (median (tracks[i].midi)), fj = hzOf (median (tracks[j].midi));
            unsigned mask = 0;
            for (int h = 0; h < numH; ++h)
                for (int m = 1; m <= 16; ++m)
                    if (std::abs (1200.0 * std::log2 ((h + 1) * fi / (m * fj))) < 50.0) mask |= 1u << h;
            return mask;
        };

        // first pass: candidates at spectral-flux onsets
        struct Cut { size_t track; int u; float score; };
        const int reach = 6; // frames after a flux onset: the strings of a strum sound one after another
        std::vector<Cut> cands;
        const int edge = std::max (6, minLen / 2);
        for (size_t i = 0; i < tracks.size(); ++i)
        {
            if (! keep[i]) continue;
            const int len = (int) tracks[i].midi.size();
            for (int u = edge; u < len - edge; ++u)
            {
                const int t = tracks[i].t0 + u;
                if (! onset[(size_t) t]) continue;
                float best = -1.0e9f;
                for (int v = u - 2; v <= u + reach; ++v) // the cue may peak off the flux onset (strummed strings)
                    best = std::max (best, scoreAt (i, v, 0));
                if (best >= P_restrike) cands.push_back ({ i, u, best });
            }
        }
        // second pass: leave out the partials shared with a note that starts there; the cut goes where the
        // note's own cue peaks, which also places the new note's start
        std::vector<std::vector<int>> cuts (tracks.size());
        for (const auto& cd : cands)
        {
            const int t = tracks[cd.track].t0 + cd.u;
            unsigned mask = 0;
            for (size_t j = 0; j < tracks.size(); ++j)
                if (j != cd.track && keep[j] && tracks[j].t0 >= t - 10 && tracks[j].t0 <= t + 4)
                    mask |= sharedWith (cd.track, j);
            float best = -1.0e9f;
            int at = cd.u;
            for (int v = cd.u - 2; v <= cd.u + reach; ++v)
            {
                const float sc = scoreAt (cd.track, v, mask);
                if (sc > best) { best = sc; at = v; }
            }
            if (best < -1.0e8f) // every partial shared with a note struck with it (an octave): judge them all
                for (int v = cd.u - 2; v <= cd.u + reach; ++v)
                {
                    const float sc = scoreAt (cd.track, v, 0);
                    if (sc > best) { best = sc; at = v; }
                }
            const int len = (int) cues[cd.track].lm.size();
            if (at < edge || at > len - edge) continue;
            // a re-strike brings the note back near its full level; a late bump in a dying tail is something else
            const auto& cu = cues[cd.track];
            float post = -1.0e9f, top = -1.0e9f;
            for (size_t v = 0; v < cu.lm.size(); ++v)
                for (int h = 0; h < 3; ++h) top = std::max (top, cu.lm[v][(size_t) h]);
            for (int v = at; v <= std::min (len - 1, at + 7); ++v)
                for (int h = 0; h < 3; ++h) post = std::max (post, cu.lm[(size_t) v][(size_t) h]);
            auto& cs = cuts[cd.track];
            if (best >= P_restrike && post - top >= P_restrikeLevel && (cs.empty() || at - cs.back() >= edge))
                cs.push_back (at);
        }
        for (size_t i = 0; i < cuts.size(); ++i)
        {
            for (int ci = (int) cuts[i].size() - 1; ci >= 0; --ci)
            {
                auto& tr = tracks[i];
                const int cut = cuts[i][(size_t) ci];
                Track second;
                second.t0 = tr.t0 + cut;
                second.midi.assign (tr.midi.begin() + cut, tr.midi.end());
                second.sal.assign (tr.sal.begin() + cut, tr.sal.end());
                second.amp.assign (tr.amp.begin() + cut, tr.amp.end());
                second.low.assign (tr.low.begin() + cut, tr.low.end());
                second.lastSeen = tr.lastSeen;
                second.startFound = true;
                tr.midi.resize ((size_t) cut); tr.sal.resize ((size_t) cut); tr.amp.resize ((size_t) cut); tr.low.resize ((size_t) cut);
                tracks.push_back (std::move (second)); // may reallocate: tr is not used after this
                keep.push_back (1);
                standOut.push_back (standOut[i]); // a re-strike of the same note
            }
        }
    }

    // a brief "note" an octave or a twelfth under a longer one that starts with it is the attack of that
    // note seen through the long window, not a note of its own
    for (size_t i = 0; i < tracks.size(); ++i)
    {
        if (! keep[i]) continue;
        const auto& lo = tracks[i];
        const float lm = median (lo.midi);
        for (size_t j = 0; j < tracks.size(); ++j)
        {
            if (i == j || ! keep[j]) continue;
            const auto& up = tracks[j];
            const float interval = median (up.midi) - lm;
            if (std::abs (interval - 12.0f) > 0.35f && std::abs (interval - 19.02f) > 0.35f && std::abs (interval - 24.0f) > 0.35f) continue;
            const bool startsWith = std::abs (up.t0 - lo.t0) * H <= 0.08 * sr && up.midi.size() >= 2 * lo.midi.size();
            // or it sits inside the longer note with no attack of its own
            bool ownAttack = false;
            for (int t = std::max (0, lo.t0 - 3); t <= std::min (T - 1, lo.t0 + 3); ++t)
                if (onset[(size_t) t]) ownAttack = true;
            const bool inside = lo.t0 >= up.t0 + 2 && lo.t1() <= up.t1() + 3 && ! ownAttack;
            if (! startsWith && ! inside) continue;
            keep[i] = 0;
            break;
        }
    }

    // two notes at the same pitch at the same time are one note
    for (size_t i = 0; i < tracks.size(); ++i)
    {
        if (! keep[i]) continue;
        for (size_t j = i + 1; j < tracks.size(); ++j)
        {
            if (! keep[j] || std::abs (median (tracks[i].midi) - median (tracks[j].midi)) > 0.5f) continue;
            const int s = std::max (tracks[i].t0, tracks[j].t0), e = std::min (tracks[i].t1(), tracks[j].t1());
            const int shorter = (int) std::min (tracks[i].midi.size(), tracks[j].midi.size());
            if (e - s + 1 < shorter / 2) continue;
            keep[tracks[i].midi.size() < tracks[j].midi.size() ? i : j] = 0;
            if (! keep[i]) break;
        }
    }

    // ---- notes ----
    auto& notes = result.notes;
    for (size_t i = 0; i < tracks.size(); ++i)
    {
        if (! keep[i]) continue;
        const auto& tr = tracks[i];
        // the note starts at the onset just before its first detection (the long window detects it late)
        int t0 = tr.t0;
        const int back = (int) std::lround (0.12 * sr / H);
        for (int t = tr.t0 + 1; t >= std::max (0, tr.t0 - back) && ! tr.startFound; --t)
            if (t < T && onset[(size_t) t]) { t0 = std::min (t, tr.t0); break; }
        Note nt;
        nt.startFrame = std::max (0, 2 * t0);
        nt.endFrame = std::min (numFrames, 2 * tr.t1() + 2);
        if (nt.endFrame - nt.startFrame < 2) continue;
        const int len = nt.endFrame - nt.startFrame;
        nt.polyMidi.resize ((size_t) len);
        nt.polyAmp.resize ((size_t) len);
        for (int k = 0; k < len; ++k)
        {
            const double u = std::clamp ((double) (nt.startFrame + k) / 2.0 - tr.t0, 0.0, (double) tr.midi.size() - 1.0);
            const int u0 = (int) u, u1 = std::min (u0 + 1, (int) tr.midi.size() - 1);
            const float f = (float) (u - u0);
            nt.polyMidi[(size_t) k] = tr.midi[(size_t) u0] * (1.0f - f) + tr.midi[(size_t) u1] * f;
            nt.polyAmp[(size_t) k] = tr.amp[(size_t) u0] * (1.0f - f) + tr.amp[(size_t) u1] * f;
        }
        nt.origCenter = polyCenter (nt);
        nt.outStart = nt.inStart (a.hop);
        nt.outEnd = nt.inEnd (a.hop);
        nt.polyConf = std::clamp (standOut[i], 0.01f, 1.0f);
        notes.push_back (std::move (nt));
    }
    // levels for drawing: loudness-like scale, loudest note = 1
    for (auto& nt : notes)
        for (auto& v : nt.polyAmp) v = maxAmp > 0.0f ? std::sqrt (v / maxAmp) : 0.0f;
    std::sort (notes.begin(), notes.end(), [] (const Note& p, const Note& q)
               { return p.startFrame != q.startFrame ? p.startFrame < q.startFrame : p.origCenter < q.origCenter; });
    if (progress != nullptr)
        *progress = progressTo;
    return result;
}

AnalysisResult analyzePolyphonic (const float* x, int n, double sr, std::atomic<float>* progress,
                                  const std::atomic<bool>* cancel, const PolySettings& set)
{
    if (set.useModel)
        return analyzeOnce (x, n, sr, progress, cancel, set, 0.0f, 1.0f);
    // Classical: the notes found at the given settings are the sure set, ranked by how much they stand out from
    // what sounds with them; a second pass at twice the sensitivity adds weaker candidates where it found nothing.
    auto result = analyzeOnce (x, n, sr, progress, cancel, set, 0.0f, 0.5f);
    if (cancel != nullptr && cancel->load())
        return result;
    auto looser = set;
    looser.sensitivity *= 2.0f;
    auto weak = analyzeOnce (x, n, sr, progress, cancel, looser, 0.5f, 1.0f);
    auto& notes = result.notes;
    for (auto& nt : notes)
        nt.polyConf = 0.5f + 0.5f * nt.polyConf;
    const size_t sure = notes.size();
    for (auto& w : weak.notes)
    {
        bool found = false;
        for (size_t i = 0; i < sure && ! found; ++i)
            found = std::abs (notes[i].origCenter - w.origCenter) < 0.5f && notes[i].startFrame < w.endFrame && w.startFrame < notes[i].endFrame;
        if (found)
            continue;
        w.polyConf = std::min (0.49f, 0.25f + 0.25f * w.polyConf);
        notes.push_back (std::move (w));
    }
    std::sort (notes.begin(), notes.end(), [] (const Note& p, const Note& q)
               { return p.startFrame != q.startFrame ? p.startFrame < q.startFrame : p.origCenter < q.origCenter; });
    return result;
}

// ------------------------------------------------------------------ rendering
namespace
{
constexpr double tailSeconds = 0.35;   // strings and pianos ring on after the detected note ends
constexpr double attackSeconds = 0.04; // hammer / pick noise at the start of a note
constexpr int maxHarmonic = 60;

struct NoteSpan
{
    int index;
    double s0, s1; // samples of the take this note may own partials in
};

std::vector<NoteSpan> spansFor (const Analysis& a, const std::vector<Note>& notes, int N)
{
    std::vector<NoteSpan> spans;
    for (size_t i = 0; i < notes.size(); ++i)
    {
        const auto& nt = notes[i];
        const double dur = nt.inEnd (a.hop) - nt.inStart (a.hop);
        double s1 = nt.inEnd (a.hop) + std::min (tailSeconds * a.sampleRate, std::max (0.1 * a.sampleRate, dur));
        // the ring of a note ends where the same pitch is struck again
        for (const auto& o : notes)
            if (o.startFrame > nt.startFrame && std::abs (o.origCenter - nt.origCenter) < 0.5f)
                s1 = std::min (s1, o.inStart (a.hop));
        spans.push_back ({ (int) i, nt.inStart (a.hop) - N / 4, std::max (nt.inEnd (a.hop), s1) });
    }
    return spans;
}

// pitch of the note at take sample s, held at the ends
float rawAt (const Analysis& a, const Note& nt, double s, bool edited, const std::vector<float>& slow)
{
    const int k = std::clamp ((int) std::lround (s / a.hop), nt.startFrame, nt.endFrame - 1);
    for (int d = 0; d < nt.endFrame - nt.startFrame; ++d)
        for (int kk : { k - d, k + d })
        {
            if (kk < nt.startFrame || kk >= nt.endFrame) continue;
            const float v = edited ? editedPitch (a, nt, slow, kk) : noteRawMidi (a, nt, kk);
            if (v > 0.0f) return v;
        }
    return edited ? nt.center() : nt.origCenter;
}

// Where a moved note's audio is read from: output sample -> take sample. The strike (the first half window
// after the onset) and the ring after the note's end keep their speed, so the attack stays crisp and the
// decay natural; only the body between them is stretched.
struct TimeWarp
{
    double is = 0.0, ie = 0.0, os = 0.0, oe = 0.0, keep = 0.0;

    double toInput (double t) const
    {
        if (t < os + keep) return t - os + is;
        if (t >= oe) return t - oe + ie;
        return is + keep + (t - os - keep) * (ie - is - keep) / (oe - os - keep);
    }
};

TimeWarp warpFor (const Note& n, int hop, int N)
{
    TimeWarp w;
    w.is = n.inStart (hop);
    w.ie = std::max (n.inEnd (hop), w.is + 1.0);
    w.os = n.outStart;
    w.oe = std::max (n.outEnd, n.outStart + 1.0);
    w.keep = std::min (N / 2.0, 0.3 * std::min (w.ie - w.is, w.oe - w.os));
    return w;
}

struct Match { int peak; int note; int h; float weight; double kp; };

// one analysed STFT frame of the take
struct Frame
{
    std::vector<std::vector<cpx>> X;
    std::vector<float> mag, weightSum;
    std::vector<uint8_t> isPeak;
    std::vector<Match> matches;
};

// a partial of one note in a frame: the bins [lo, hi] around its peak and the note's share of them
struct Part { int h, lo, hi; float share; double kp; };

struct Renderer
{
    const std::vector<const float*>& inputs;
    const Analysis& a;
    const std::vector<Note>& notes;
    int len, numCh, N;
    double sr, binHz;
    FFT fft;
    std::vector<float> win;
    std::vector<NoteSpan> spans;

    Renderer (const std::vector<const float*>& in, const Analysis& an, const std::vector<Note>& ns)
        : inputs (in), a (an), notes (ns), len (an.numSamples), numCh ((int) in.size()),
          N (polyWindowSize (an.sampleRate)), sr (an.sampleRate), binHz (an.sampleRate / N),
          fft (orderOf (N)), win (periodicHann (N)), spans (spansFor (an, ns, N))
    {
    }

    void prepare (Frame& fr) const
    {
        fr.X.assign ((size_t) numCh, std::vector<cpx> ((size_t) N));
        fr.mag.assign ((size_t) N / 2 + 1, 0.0f);
        fr.weightSum.assign ((size_t) N / 2 + 1, 0.0f);
        fr.isPeak.assign ((size_t) N / 2 + 1, (uint8_t) 0);
    }

    // spectrum of the frame centred at take sample c (zero-phase: the window centre is sample 0 of the FFT),
    // then, if asked, its peaks assigned to the partials of every note sounding there
    void analyse (int c, Frame& fr, bool withMatches) const
    {
        for (int ch = 0; ch < numCh; ++ch)
        {
            auto& xb = fr.X[(size_t) ch];
            for (int i = 0; i < N; ++i)
            {
                const int s = c - N / 2 + i;
                const float v = (s >= 0 && s < len) ? inputs[(size_t) ch][s] * win[(size_t) i] : 0.0f;
                xb[(size_t) ((i + N / 2) % N)] = cpx (v, 0.0f);
            }
            fft.forward (xb.data());
        }
        float peakMag = 0.0f;
        for (int k = 0; k <= N / 2; ++k)
        {
            float m = 0.0f;
            for (int ch = 0; ch < numCh; ++ch) m += std::abs (fr.X[(size_t) ch][(size_t) k]);
            fr.mag[(size_t) k] = m;
            peakMag = std::max (peakMag, m);
        }
        fr.matches.clear();
        if (! withMatches)
            return;
        const auto& mag = fr.mag;
        auto& isPeak = fr.isPeak;
        std::fill (isPeak.begin(), isPeak.end(), (uint8_t) 0);
        for (int k = 2; k <= N / 2 - 2; ++k)
        {
            const float m = mag[(size_t) k];
            if (m > mag[(size_t) k - 1] && m >= mag[(size_t) k + 1] && m > mag[(size_t) k - 2] && m >= mag[(size_t) k + 2]
                && m > peakMag * 1.0e-5f)
                isPeak[(size_t) k] = 1;
        }

        // assign spectral peaks to the partials of every note sounding now
        for (const auto& sp : spans)
        {
            if (c < sp.s0 || c > sp.s1) continue;
            const auto& nt = notes[(size_t) sp.index];
            const int k = std::clamp ((int) std::lround ((double) c / a.hop), nt.startFrame, nt.endFrame - 1);
            const double f0 = hzOf (rawAt (a, nt, c, false, {}));
            float level = noteLevel (a, nt, k);
            if (c > nt.inEnd (a.hop)) level *= 0.5f;
            // brief detections are less trustworthy owners of a shared partial than sustained notes
            level *= (float) std::min (1.0, (nt.inEnd (a.hop) - nt.inStart (a.hop)) / (0.3 * sr));
            level = std::max (level, 1.0e-3f);
            double inharm = 0.0;
            int misses = 0;
            for (int h = 1; h <= maxHarmonic; ++h)
            {
                const double e = h * f0 * std::sqrt (1.0 + inharm * h * h);
                if (e > 0.45 * sr || e > 12000.0) break;
                const double eb = e / binHz;
                const double tol = std::max (1.6, std::min (0.42 * f0 / binHz, eb * 0.025));
                const int lo = std::max (2, (int) std::floor (eb - tol)), hi = std::min (N / 2 - 2, (int) std::ceil (eb + tol));
                int best = -1;
                for (int b = lo; b <= hi; ++b)
                    if (isPeak[(size_t) b] && (best < 0 || mag[(size_t) b] > mag[(size_t) best])) best = b;
                if (best < 0)
                {
                    if (++misses > 6 && h > 10) break;
                    continue;
                }
                misses = 0;
                const double kp = refinePeak (mag.data(), best);
                if (h >= 3)
                {
                    const double ratio = kp * binHz / (h * f0);
                    const double bNew = std::clamp ((ratio * ratio - 1.0) / (h * h), 0.0, 0.003);
                    inharm = 0.7 * inharm + 0.3 * bNew;
                }
                // how well the peak fits this partial: a peak 25 cents off is more likely another note's
                const double cents = 1200.0 * std::log2 (std::max (1.0e-9, kp * binHz / e));
                const float fit = (float) std::exp (-(cents / 25.0) * (cents / 25.0));
                fr.matches.push_back ({ best, sp.index, h, level / std::sqrt ((float) h) * (0.05f + fit), kp });
            }
        }
        std::fill (fr.weightSum.begin(), fr.weightSum.end(), 0.0f);
        for (auto& m : fr.matches)
            fr.weightSum[(size_t) m.peak] += m.weight;
    }

    // the bins of a peak: down both slopes, at most 4 bins and not into the next peak
    std::pair<int, int> regionOf (const Frame& fr, int peak) const
    {
        const auto& mag = fr.mag;
        int lo = peak, hi = peak;
        while (lo > peak - 4 && lo > 1 && mag[(size_t) lo - 1] < mag[(size_t) lo] && ! fr.isPeak[(size_t) lo - 1]) --lo;
        while (hi < peak + 4 && hi < N / 2 - 1 && mag[(size_t) hi + 1] < mag[(size_t) hi] && ! fr.isPeak[(size_t) hi + 1]) ++hi;
        return { lo, hi };
    }

    void partsOf (const Frame& fr, int note, std::vector<Part>& parts) const
    {
        parts.clear();
        for (const auto& m : fr.matches)
        {
            if (m.note != note) continue;
            float share = m.weight / std::max (1.0e-12f, fr.weightSum[(size_t) m.peak]);
            // tiny or near-total shares flicker from frame to frame; settle them, which is heard as less roughness
            if (share < 0.12f) continue;
            if (share > 0.88f) share = 1.0f;
            const auto [lo, hi] = regionOf (fr, m.peak);
            parts.push_back ({ m.h, lo, hi, share, m.kp });
        }
    }

    // Level change of each partial for a formant shift: the note's spectral envelope (its own partial levels,
    // interpolated over frequency and smoothed across neighbouring partials in the log domain) is stretched
    // by `ratio` along the note's harmonics, i.e. partial at f gets env(f / ratio) / env(f).
    void formantGains (const Frame& fr, const std::vector<Part>& parts, double ratio, std::vector<float>& g) const
    {
        g.assign (parts.size(), 1.0f);
        const size_t n = parts.size();
        if (std::abs (ratio - 1.0) < 1.0e-9 || n < 2)
            return;
        std::vector<double> L (n), S (n);
        for (size_t i = 0; i < n; ++i)
            L[i] = std::log (parts[i].share * fr.mag[(size_t) std::lround (parts[i].kp)] + 1.0e-9);
        for (size_t i = 0; i < n; ++i)
            S[i] = 0.25 * L[i > 0 ? i - 1 : i] + 0.5 * L[i] + 0.25 * L[i + 1 < n ? i + 1 : i];
        auto env = [&] (double k)
        {
            if (k <= parts[0].kp) return S[0];
            for (size_t j = 0; j + 1 < n; ++j)
                if (k <= parts[j + 1].kp)
                {
                    const double span = parts[j + 1].kp - parts[j].kp;
                    return span > 1.0e-9 ? S[j] + (S[j + 1] - S[j]) * (k - parts[j].kp) / span : S[j + 1];
                }
            return S[n - 1];
        };
        for (size_t i = 0; i < n; ++i)
            g[i] = (float) std::exp (std::clamp (env (parts[i].kp / ratio) - env (parts[i].kp), -2.0, 2.0));
    }
};

// everything the renderer needs about one edited note
struct Edit
{
    int note = 0;
    bool moved = false;
    float gain = 1.0f;
    double formant = 1.0;            // envelope stretch
    int fA = 0, fB = -1;             // frames of the take where the note owns partials
    std::vector<float> slow, ratio;  // ratio, phase: per frame fA..fB (in-place edits)
    std::vector<double> phase;

    // attack: the broadband strike, judged against the spectrum just before the onset
    double onset = 0.0;
    float attackShare = 0.0f;
    std::vector<float> ref;

    // moved notes: output frames gA..gB read the take through `warp`, with per-partial phase propagation
    TimeWarp warp;
    int gA = 0, gB = -1, next = 0, lastCi = 0;
    std::vector<double> theta, lastF;
};

// pitch ratio of the edit at take sample s
float ratioAt (const Analysis& a, const Note& nt, const Edit& e, double s)
{
    return (float) std::exp2 ((rawAt (a, nt, s, true, e.slow) - rawAt (a, nt, s, false, {})) / 12.0);
}

// Fraction of each bin that is the edited note's strike, for the frame centred at take sample c: the rise above
// the spectrum just before the onset (with a 6 dB margin, so steady noise and the decay of held notes stay),
// split between the notes struck together. Every window that still holds the first ~40 ms takes part, else
// the strike would linger at the window edges. Partials of the note itself (moved by their shares) and of
// every note struck since shortly before the onset (they rise too) are left alone. The mask is smoothed
// across frequency: a ragged mask smears the strike over the whole window (pre-echo).
// Returns false if the frame holds none.
bool attackMask (const Renderer& rd, const Edit& e, const Frame& fr, int c, std::vector<float>& alpha)
{
    if (e.attackShare <= 0.0f) return false;
    const int N = rd.N;
    const double ta = attackSeconds * rd.sr;
    if (c < e.onset - N / 4 || c >= e.onset + ta + N / 2) return false;
    double wt = 1.0;
    if (c > e.onset + ta + N / 4) wt = 0.5 + 0.5 * std::cos (pi * (c - e.onset - ta - N / 4) / (N / 4));
    const float scale = (float) wt * e.attackShare;
    std::vector<float> raw ((size_t) N / 2 + 1, 0.0f);
    for (int k = 1; k < N / 2; ++k)
    {
        const float m = fr.mag[(size_t) k];
        const float rise = m - 2.0f * e.ref[(size_t) k];
        if (rise > 0.0f) raw[(size_t) k] = rise / m;
    }
    for (const auto& m : fr.matches)
    {
        if (m.note != e.note && rd.notes[(size_t) m.note].inStart (rd.a.hop) < e.onset - N) continue;
        const auto [lo, hi] = rd.regionOf (fr, m.peak);
        std::fill (raw.begin() + lo, raw.begin() + hi + 1, -1.0f);
    }
    alpha.assign ((size_t) N / 2 + 1, 0.0f);
    constexpr int w = 3;
    for (int k = 1; k < N / 2; ++k)
    {
        if (raw[(size_t) k] < 0.0f) continue; // protected bins stay exactly as they are
        float sum = 0.0f;
        for (int j = std::max (1, k - w); j <= std::min (N / 2 - 1, k + w); ++j) sum += std::max (0.0f, raw[(size_t) j]);
        alpha[(size_t) k] = scale * sum / (2 * w + 1);
    }
    return true;
}
} // namespace

bool polyNoteEdited (const Note& n)
{
    if (n.pitchOffset != 0.0f || n.modScale != 1.0f || n.driftScale != 1.0f || n.gainDb != 0.0f || n.muted || n.formant != 0.0f)
        return true;
    for (float b : n.bend)
        if (b != 0.0f)
            return true;
    return false;
}

bool polyNoteMoved (const Note& n, int hop)
{
    return std::abs (n.outStart - n.inStart (hop)) > 0.5 || std::abs (n.outEnd - n.inEnd (hop)) > 0.5;
}

bool polyNoteEdited (const Note& n, int hop) { return polyNoteEdited (n) || polyNoteMoved (n, hop); }

std::pair<int, int> polyNoteReach (const Analysis& a, const Note& n)
{
    const int N = polyWindowSize (a.sampleRate);
    const double after = tailSeconds * a.sampleRate + N;
    double s0 = n.inStart (a.hop) - N / 4 - N, s1 = n.inEnd (a.hop) + after;
    if (polyNoteMoved (n, a.hop))
    {
        // the note leaves its old place and sounds at the new one
        s0 = std::min (s0, n.outStart - N / 4 - N);
        s1 = std::max (s1, std::max (n.outEnd, n.outStart + 1.0) + after);
    }
    const int lo = std::clamp ((int) std::floor (s0), 0, a.numSamples);
    return { lo, std::clamp ((int) std::ceil (s1), lo, a.numSamples) };
}

void renderPolyphonic (const std::vector<const float*>& inputs, const Analysis& a, const std::vector<Note>& notes,
                       std::vector<std::vector<float>>& outputs, int begin, int end)
{
    const int len = a.numSamples;
    const int numCh = (int) inputs.size();
    if (end < 0 || end > len) end = len;
    begin = std::clamp (begin, 0, end);
    outputs.resize ((size_t) numCh);
    for (int ch = 0; ch < numCh; ++ch)
    {
        outputs[(size_t) ch].resize ((size_t) len, 0.0f);
        std::copy (inputs[(size_t) ch] + begin, inputs[(size_t) ch] + end, outputs[(size_t) ch].begin() + begin);
    }

    std::vector<int> editedIdx;
    for (size_t i = 0; i < notes.size(); ++i)
        if (polyNoteEdited (notes[i], a.hop))
            editedIdx.push_back ((int) i);
    if (editedIdx.empty() || end <= begin)
        return;

    const Renderer rd (inputs, a, notes);
    const int N = rd.N;
    const int R = N / 8;
    const double sr = a.sampleRate, binHz = rd.binHz;
    const auto& spans = rd.spans;
    const auto& win = rd.win;

    Frame cur, src;
    rd.prepare (cur);
    rd.prepare (src);

    std::vector<Edit> edits;
    for (int i : editedIdx)
    {
        const auto& nt = notes[(size_t) i];
        const auto& sp = spans[(size_t) i];
        Edit e;
        e.note = i;
        e.moved = polyNoteMoved (nt, a.hop);
        e.fA = (int) std::floor (sp.s0 / R);
        e.fB = (int) std::ceil (sp.s1 / R);
        e.gain = nt.muted ? 0.0f : std::pow (10.0f, nt.gainDb / 20.0f);
        e.formant = std::exp2 ((double) nt.formant / 12.0);
        e.slow = slowPitch (a, nt);
        if (! e.moved)
        {
            // per frame pitch ratio and accumulated phase rotation of the fundamental (partial h turns h times as fast)
            double cum = 0.0;
            for (int f = e.fA; f <= e.fB; ++f)
            {
                const double c = (double) f * R;
                const float orig = rawAt (a, nt, c, false, e.slow);
                const float edit = rawAt (a, nt, c, true, e.slow);
                const float r = (float) std::exp2 ((edit - orig) / 12.0);
                cum += 2.0 * pi * R / sr * (r - 1.0) * hzOf (orig);
                cum = std::fmod (cum, 2.0 * pi); // wrapping by 2*pi keeps every h*cum the same
                e.ratio.push_back (r);
                e.phase.push_back (cum);
            }
        }
        else
        {
            e.warp = warpFor (nt, a.hop, N);
            e.gA = (int) std::floor ((e.warp.os - (e.warp.is - sp.s0)) / R);
            e.gB = (int) std::ceil ((e.warp.oe + (sp.s1 - e.warp.ie)) / R);
            e.next = e.gA;
            e.theta.assign ((size_t) maxHarmonic + 1, 0.0);
            e.lastF.assign ((size_t) maxHarmonic + 1, 0.0);
        }

        // the strike belongs to the notes that start together, in proportion to their level
        e.onset = nt.inStart (a.hop);
        auto levelOf = [&] (const Note& o) { return std::max (1.0e-3f, noteLevel (a, o, std::min (o.startFrame + 2, o.endFrame - 1))); };
        float total = 0.0f;
        for (const auto& o : notes)
            if (std::abs (o.inStart (a.hop) - e.onset) <= 0.03 * sr) total += levelOf (o);
        e.attackShare = levelOf (nt) / std::max (1.0e-6f, total);
        rd.analyse ((int) std::lround (e.onset) - N / 2 - R, src, false); // window ends just before the onset
        e.ref = src.mag;
        edits.push_back (std::move (e));
    }

    const int fFirst = (int) std::floor ((double) (begin - N / 2) / R);
    const int fLast = (int) std::ceil ((double) (end + N / 2) / R);
    const int accStart = fFirst * R - N / 2;
    const int accLen = (fLast - fFirst) * R + N;
    std::vector<std::vector<double>> acc ((size_t) numCh, std::vector<double> ((size_t) accLen, 0.0));
    std::vector<double> wsum ((size_t) accLen, 0.0);
    std::vector<std::vector<cpx>> Yo ((size_t) numCh, std::vector<cpx> ((size_t) N));
    std::vector<Part> parts;
    std::vector<float> fg, alpha;
    std::vector<double> measured ((size_t) maxHarmonic + 1);

    // A moved note's partials are re-synthesised frame by frame from its own start, so the phases at any
    // output frame do not depend on the range being rendered. Adds the note at output frame g (if `add`).
    auto stepMoved = [&] (Edit& e, int g, bool add)
    {
        const auto& nt = notes[(size_t) e.note];
        const auto& sp = spans[(size_t) e.note];
        const int ci = (int) std::lround (e.warp.toInput ((double) g * R));
        const float r = ratioAt (a, nt, e, ci);
        const bool inside = ci >= sp.s0 && ci <= sp.s1;
        parts.clear();
        if (inside)
        {
            rd.analyse (ci, src, true);
            rd.partsOf (src, e.note, parts);
        }
        // phase of each partial: what the take gives between the frames read, corrected to the output hop and
        // the new pitch (from the measured frequency of the partial, so inharmonic piano partials stay coherent)
        std::fill (measured.begin(), measured.end(), 0.0);
        for (const auto& p : parts) measured[(size_t) p.h] = p.kp * binHz;
        if (g > e.gA)
        {
            const double f0 = hzOf (rawAt (a, nt, ci, false, {}));
            for (int h = 1; h <= maxHarmonic; ++h)
            {
                const double prev = e.lastF[(size_t) h];
                double fh = measured[(size_t) h] > 0.0 ? measured[(size_t) h] : (prev > 0.0 ? prev : h * f0);
                if (prev > 0.0) fh = 0.5 * (fh + prev);
                const double t = e.theta[(size_t) h] + 2.0 * pi / sr * fh * ((double) r * R - (ci - e.lastCi));
                e.theta[(size_t) h] = std::fmod (t, 2.0 * pi);
            }
        }
        for (int h = 1; h <= maxHarmonic; ++h)
            if (measured[(size_t) h] > 0.0) e.lastF[(size_t) h] = measured[(size_t) h];
        e.lastCi = ci;
        if (! add || e.gain <= 0.0f)
            return;
        rd.formantGains (src, parts, e.formant, fg);
        for (size_t pi_ = 0; pi_ < parts.size(); ++pi_)
        {
            const auto& p = parts[pi_];
            const cpx rot = std::polar (e.gain * fg[pi_], (float) e.theta[(size_t) p.h]);
            const int shift = (int) std::lround (p.kp * (r - 1.0));
            for (int ch = 0; ch < numCh; ++ch)
                for (int b = p.lo; b <= p.hi; ++b)
                {
                    const int d = b + shift;
                    if (d >= 1 && d < N / 2)
                        Yo[(size_t) ch][(size_t) d] += src.X[(size_t) ch][(size_t) b] * p.share * rot;
                }
        }
        if (inside && attackMask (rd, e, src, ci, alpha))
            for (int k = 1; k < N / 2; ++k)
            {
                const int d = (int) std::lround (k * (double) r);
                if (alpha[(size_t) k] <= 0.0f || d < 1 || d >= N / 2) continue;
                for (int ch = 0; ch < numCh; ++ch)
                    Yo[(size_t) ch][(size_t) d] += src.X[(size_t) ch][(size_t) k] * (alpha[(size_t) k] * e.gain);
            }
    };

    for (int f = fFirst; f <= fLast; ++f)
    {
        const int c = f * R;
        const int base = c - N / 2 - accStart;

        bool atSource = false, atTarget = false;
        for (auto& e : edits)
        {
            atSource |= f >= e.fA && f <= e.fB;
            atTarget |= e.moved && f >= e.gA && f <= e.gB;
        }

        if (! atSource && ! atTarget)
        {
            // unchanged frame: its windowed contribution is the input itself
            for (int i = 0; i < N; ++i)
            {
                const int s = c - N / 2 + i;
                const double w2 = (double) win[(size_t) i] * win[(size_t) i];
                wsum[(size_t) (base + i)] += w2;
                if (s < 0 || s >= len) continue;
                for (int ch = 0; ch < numCh; ++ch)
                    acc[(size_t) ch][(size_t) (base + i)] += w2 * inputs[(size_t) ch][s];
            }
            continue;
        }

        rd.analyse (c, cur, atSource);
        for (int ch = 0; ch < numCh; ++ch)
            Yo[(size_t) ch] = cur.X[(size_t) ch];

        // lift each edited note's share of its partials (and of its strike) out; notes edited in place go
        // straight back moved in pitch, scaled and re-shaped
        for (auto& e : edits)
        {
            if (f < e.fA || f > e.fB) continue;
            const int idx = f - e.fA;
            const float r = e.moved ? 1.0f : e.ratio[(size_t) idx];
            const float gain = e.moved ? 0.0f : e.gain;
            rd.partsOf (cur, e.note, parts);
            if (gain > 0.0f) rd.formantGains (cur, parts, e.formant, fg);
            for (size_t pi_ = 0; pi_ < parts.size(); ++pi_)
            {
                const auto& p = parts[pi_];
                const int shift = (int) std::lround (p.kp * (r - 1.0));
                const cpx rot = gain > 0.0f ? std::polar (gain * fg[pi_], (float) std::fmod (e.phase[(size_t) idx] * p.h, 2.0 * pi))
                                            : cpx();
                for (int ch = 0; ch < numCh; ++ch)
                {
                    const auto& xb = cur.X[(size_t) ch];
                    auto& yb = Yo[(size_t) ch];
                    for (int b = p.lo; b <= p.hi; ++b)
                    {
                        const cpx v = xb[(size_t) b] * p.share;
                        yb[(size_t) b] -= v;
                        const int d = b + shift;
                        if (gain > 0.0f && d >= 1 && d < N / 2)
                            yb[(size_t) d] += v * rot;
                    }
                }
            }
            if (attackMask (rd, e, cur, c, alpha))
                for (int k = 1; k < N / 2; ++k)
                {
                    if (alpha[(size_t) k] <= 0.0f) continue;
                    const int d = (int) std::lround (k * (double) r);
                    for (int ch = 0; ch < numCh; ++ch)
                    {
                        const cpx v = cur.X[(size_t) ch][(size_t) k] * alpha[(size_t) k];
                        Yo[(size_t) ch][(size_t) k] -= v;
                        if (gain > 0.0f && d >= 1 && d < N / 2)
                            Yo[(size_t) ch][(size_t) d] += v * gain;
                    }
                }
        }

        // moved notes sound again at their new place
        for (auto& e : edits)
        {
            if (! e.moved || f < e.gA || f > e.gB) continue;
            while (e.next < f) stepMoved (e, e.next++, false); // catch up from the note's own start
            stepMoved (e, e.next++, true);
        }

        // synthesis
        for (int ch = 0; ch < numCh; ++ch)
        {
            auto& yb = Yo[(size_t) ch];
            yb[0] = cpx (yb[0].real(), 0.0f);
            yb[(size_t) N / 2] = cpx (yb[(size_t) N / 2].real(), 0.0f);
            for (int k = 1; k < N / 2; ++k)
                yb[(size_t) (N - k)] = std::conj (yb[(size_t) k]);
            rd.fft.inverse (yb.data());
            for (int i = 0; i < N; ++i)
            {
                const float v = yb[(size_t) ((i + N / 2) % N)].real();
                acc[(size_t) ch][(size_t) (base + i)] += (double) v * win[(size_t) i];
            }
        }
        for (int i = 0; i < N; ++i)
            wsum[(size_t) (base + i)] += (double) win[(size_t) i] * win[(size_t) i];
    }

    for (int ch = 0; ch < numCh; ++ch)
        for (int s = begin; s < end; ++s)
        {
            const int i = s - accStart;
            const double w = wsum[(size_t) i];
            outputs[(size_t) ch][(size_t) s] = w > 1.0e-9 ? (float) (acc[(size_t) ch][(size_t) i] / w) : inputs[(size_t) ch][s];
        }
}
} // namespace nf
