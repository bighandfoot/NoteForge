// Offline verification of the NoteForge DSP: builds a synthetic sung phrase with known pitches,
// runs analysis / edits / rendering, and re-measures the result.
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include "Engine.h"
#include "dsp/Align.h"
#include "dsp/LiveTuner.h"
#include "dsp/PianoSynth.h"
#include "dsp/Poly.h"
#include "dsp/PolyAssign.h"
#include "dsp/Renderer.h"
#if NOTEFORGE_UI_SNAPSHOT
 #include "ui/NoteEditor.h"
 #include "PluginProcessor.h"
 #include "ui/FlBridge.h"
#endif
#include <cstdio>
#include <functional>
#include <random>

using namespace nf;

// ---- allocation tracking: any heap allocation made while gTrackAllocs is set on this thread is counted.
// The audio callback must never allocate (it can block and cause crackles/dropouts in the host).
static thread_local bool gTrackAllocs = false;
static std::atomic<int> gAudioThreadAllocs { 0 };
void* operator new (std::size_t n)
{
    if (gTrackAllocs) ++gAudioThreadAllocs;
    if (void* p = std::malloc (n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[] (std::size_t n)
{
    if (gTrackAllocs) ++gAudioThreadAllocs;
    if (void* p = std::malloc (n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete (void* p) noexcept { std::free (p); }
void operator delete[] (void* p) noexcept { std::free (p); }
void operator delete (void* p, std::size_t) noexcept { std::free (p); }
void operator delete[] (void* p, std::size_t) noexcept { std::free (p); }

static int failures = 0;
static void check (bool ok, const char* what, double value)
{
    std::printf ("  [%s] %-58s %.4f\n", ok ? "PASS" : "FAIL", what, value);
    if (! ok) ++failures;
}

struct SynthNote { double start, dur; float midi; float vibDepth, vibRate; bool glideFromPrev; };

// Additive glottal-like source through a vowel formant filter.
static std::vector<float> synthPhrase (double sr, const std::vector<SynthNote>& notes, double total, float formantScale = 1.0f)
{
    const int n = (int) (total * sr);
    std::vector<float> src ((size_t) n, 0.0f);
    std::vector<float> f0 ((size_t) n, 0.0f), amp ((size_t) n, 0.0f);
    for (size_t i = 0; i < notes.size(); ++i)
    {
        const auto& nt = notes[i];
        const int s = (int) (nt.start * sr), e = (int) ((nt.start + nt.dur) * sr);
        for (int k = s; k < e && k < n; ++k)
        {
            const double t = (k - s) / sr;
            double m = nt.midi + nt.vibDepth * std::sin (2.0 * juce::MathConstants<double>::pi * nt.vibRate * t);
            if (nt.glideFromPrev && i > 0 && t < 0.06)
                m = notes[i - 1].midi + (m - notes[i - 1].midi) * (t / 0.06);
            f0[(size_t) k] = (float) (440.0 * std::pow (2.0, (m - 69.0) / 12.0));
            const double att = nt.glideFromPrev ? 1.0 : juce::jmin (1.0, t / 0.02);
            const double rel = juce::jmin (1.0, (nt.dur - t) / 0.03);
            amp[(size_t) k] = (float) juce::jmax (0.0, att * rel);
        }
    }
    double phase = 0.0;
    for (int k = 0; k < n; ++k)
    {
        if (f0[(size_t) k] <= 0.0f) { phase = 0.0; continue; }
        phase += f0[(size_t) k] / sr;
        phase -= std::floor (phase);
        const int harmonics = juce::jmin (60, (int) (7000.0 / f0[(size_t) k]));
        double v = 0.0;
        for (int h = 1; h <= harmonics; ++h)
            v += std::sin (2.0 * juce::MathConstants<double>::pi * h * phase) / std::pow ((double) h, 1.1);
        src[(size_t) k] = (float) (v * amp[(size_t) k]);
    }

    // cascade of three resonators: vowel /a/
    const double formants[3] = { 700.0 * formantScale, 1220.0 * formantScale, 2600.0 * formantScale };
    const double bws[3] = { 90.0, 110.0, 160.0 };
    std::vector<float> y = src;
    for (int f = 0; f < 3; ++f)
    {
        const double r = std::exp (-juce::MathConstants<double>::pi * bws[f] / sr);
        const double c = 2.0 * r * std::cos (2.0 * juce::MathConstants<double>::pi * formants[f] / sr);
        double y1 = 0, y2 = 0;
        const double g = (1.0 - r) * std::sqrt (1.0 - c + r * r);
        for (int k = 0; k < n; ++k)
        {
            const double v = g * y[(size_t) k] + c * y1 - r * r * y2;
            y2 = y1; y1 = v;
            y[(size_t) k] = (float) v;
        }
    }
    float peak = 0.0f;
    for (float v : y) peak = juce::jmax (peak, std::abs (v));
    for (auto& v : y) v *= 0.5f / peak;
    return y;
}

// A much more realistic sung voice than synthPhrase: glottal pulses with period jitter and amplitude
// shimmer, breath noise, irregular vibrato, scoops into notes, changing vowels, consonants and a little room.
struct RealNote { double start, dur; float midi; bool legato; int vowelFrom, vowelTo; };
static std::vector<float> synthRealVoice (double sr, const std::vector<RealNote>& notes, double total, uint32_t seed)
{
    const int n = (int) (total * sr);
    std::mt19937 rng (seed);
    std::normal_distribution<float> gauss (0.0f, 1.0f);
    std::uniform_real_distribution<float> uni (-1.0f, 1.0f);
    static const double vowels[3][5] = { { 700, 1220, 2600, 3300, 3750 },   // a
                                         { 300, 2300, 3000, 3500, 4000 },   // i
                                         { 330, 870, 2240, 3200, 3700 } };  // u
    const double bw[5] = { 80, 100, 140, 180, 220 };

    std::vector<float> f0 ((size_t) n, 0.0f), amp ((size_t) n, 0.0f), vow ((size_t) n, 0.0f);
    std::vector<int> vA ((size_t) n, 0), vB ((size_t) n, 0);
    for (size_t ni = 0; ni < notes.size(); ++ni)
    {
        const auto& nt = notes[ni];
        const int s = (int) (nt.start * sr), e = (int) ((nt.start + nt.dur) * sr);
        double vibPhase = uni (rng) * 3.0, vibRate = 5.2 + uni (rng) * 0.6;
        for (int k = s; k < e && k < n; ++k)
        {
            const double t = (k - s) / sr;
            vibRate += uni (rng) * 0.0005;
            vibPhase += 2.0 * juce::MathConstants<double>::pi * vibRate / sr;
            const double vibDepth = juce::jmin (1.0, t / 0.25) * (0.35 + 0.1 * std::sin (t * 1.7));
            double m = nt.midi + vibDepth * std::sin (vibPhase);
            if (nt.legato && ni > 0 && t < 0.07) m = notes[ni - 1].midi + (m - notes[ni - 1].midi) * (t / 0.07);
            else if (! nt.legato && t < 0.09) m -= 0.8 * (1.0 - t / 0.09); // scoop up into the note
            m += 0.12 * std::sin (t * 2.1 + ni);                          // slow drift
            f0[(size_t) k] = (float) (440.0 * std::pow (2.0, (m - 69.0) / 12.0));
            const double att = nt.legato ? 1.0 : juce::jmin (1.0, t / 0.03);
            const double rel = juce::jmin (1.0, (nt.dur - t) / 0.05);
            amp[(size_t) k] = (float) (juce::jmax (0.0, att * rel) * (0.85 + 0.15 * std::sin (t * 3.0)));
            vow[(size_t) k] = (float) juce::jlimit (0.0, 1.0, t / nt.dur);
            vA[(size_t) k] = nt.vowelFrom;
            vB[(size_t) k] = nt.vowelTo;
        }
        // consonant before non-legato notes ("s"/"t")
        if (! nt.legato && s > (int) (0.06 * sr))
            for (int k = s - (int) (0.05 * sr); k < s; ++k) amp[(size_t) k] = juce::jmax (amp[(size_t) k], 0.0f);
    }

    // glottal source (Rosenberg pulse derivative) with jitter + shimmer, plus breath noise
    std::vector<float> src ((size_t) n, 0.0f);
    double phase = 0.0, periodScale = 1.0;
    float shimmer = 1.0f, prevG = 0.0f;
    for (int k = 0; k < n; ++k)
    {
        if (f0[(size_t) k] <= 0.0f) { phase = 0.0; prevG = 0.0f; continue; }
        phase += f0[(size_t) k] / sr / periodScale;
        if (phase >= 1.0)
        {
            phase -= 1.0;
            periodScale = 1.0 + 0.009 * gauss (rng); // ~0.9 % jitter
            shimmer = 1.0f + 0.06f * gauss (rng);     // ~6 % shimmer
        }
        const double t = phase;
        double g = 0.0;
        if (t < 0.40) g = 0.5 * (1.0 - std::cos (juce::MathConstants<double>::pi * t / 0.40));
        else if (t < 0.58) g = std::cos (juce::MathConstants<double>::pi * (t - 0.40) / (2.0 * 0.18));
        const float dg = (float) g - prevG;
        prevG = (float) g;
        const float breath = 0.035f * gauss (rng) * (t < 0.58 ? 1.0f : 0.4f);
        src[(size_t) k] = (dg * 12.0f * shimmer + breath) * amp[(size_t) k];
    }
    // consonant noise
    for (auto& nt : notes)
        if (! nt.legato)
            for (int k = juce::jmax (0, (int) ((nt.start - 0.06) * sr)); k < (int) ((nt.start - 0.005) * sr); ++k)
                src[(size_t) k] += 0.05f * uni (rng);

    // time-varying vowel: 5 resonators in cascade, coefficients updated every 64 samples
    std::vector<float> y = src;
    double z1[5] = {}, z2[5] = {};
    double c1[5] = {}, c2[5] = {}, gn[5] = {};
    for (int k = 0; k < n; ++k)
    {
        if ((k & 63) == 0)
        {
            const float w = vow[(size_t) k];
            for (int f = 0; f < 5; ++f)
            {
                const double fr = vowels[vA[(size_t) k]][f] * (1.0 - w) + vowels[vB[(size_t) k]][f] * w;
                const double r = std::exp (-juce::MathConstants<double>::pi * bw[f] / sr);
                c1[f] = 2.0 * r * std::cos (2.0 * juce::MathConstants<double>::pi * fr / sr);
                c2[f] = -r * r;
                gn[f] = (1.0 - r) * std::sqrt (1.0 - c1[f] + r * r);
            }
        }
        double v = y[(size_t) k];
        for (int f = 0; f < 5; ++f)
        {
            const double o = gn[f] * v + c1[f] * z1[f] + c2[f] * z2[f];
            z2[f] = z1[f]; z1[f] = o; v = o;
        }
        y[(size_t) k] = (float) v;
    }
    // small room: two early reflections
    std::vector<float> room = y;
    const int d1 = (int) (0.011 * sr), d2 = (int) (0.023 * sr);
    for (int k = 0; k < n; ++k)
        room[(size_t) k] += 0.18f * (k >= d1 ? y[(size_t) (k - d1)] : 0.0f) + 0.1f * (k >= d2 ? y[(size_t) (k - d2)] : 0.0f);
    float peak = 0.0f;
    for (float v : room) peak = juce::jmax (peak, std::abs (v));
    for (auto& v : room) v *= 0.6f / peak;
    return room;
}

// "Glitchiness" of a rendered vocal compared with its source, measured inside note interiors.
struct GlitchStats { double roughness = 0, pitchJumps = 0, levelJumps = 0, maxLevelJumpDb = 0; };
static GlitchStats glitchStats (const std::vector<float>& y, double sr, const std::vector<std::pair<double, double>>& spans)
{
    const auto a = analyzeTake (y.data(), (int) y.size(), sr).analysis;
    GlitchStats g;
    int frames = 0;
    for (auto& [t0, t1] : spans)
    {
        const int k0 = (int) (t0 * sr / a.hop), k1 = (int) (t1 * sr / a.hop);
        for (int k = k0 + 1; k < k1 && k < a.numFrames(); ++k)
        {
            ++frames;
            g.roughness += a.aperiodicity[(size_t) k];
            if (! a.voiced[(size_t) k] || ! a.voiced[(size_t) k - 1] || std::abs (a.midi[(size_t) k] - a.midi[(size_t) k - 1]) > 0.5f)
                g.pitchJumps += 1;
            const double db = 20.0 * std::log10 ((a.rms[(size_t) k] + 1e-6) / (a.rms[(size_t) k - 1] + 1e-6));
            if (std::abs (db) > 2.0) g.levelJumps += 1;
            g.maxLevelJumpDb = juce::jmax (g.maxLevelJumpDb, std::abs (db));
        }
    }
    if (frames > 0) { g.roughness /= frames; g.pitchJumps *= 100.0 / frames; g.levelJumps *= 100.0 / frames; }
    return g;
}

// Artifacts the tuner adds to breaths/noise: frames that were unpitched noise in the input but come out
// pitched/buzzy, and frames whose high-frequency energy ("static", crackle) jumps well above the input's.
struct ArtifactStats { int breathFrames = 0, buzzInBreath = 0, staticFrames = 0, frames = 0; std::vector<double> worst; };
static ArtifactStats artifactStats (const std::vector<float>& in, const std::vector<float>& out, double sr)
{
    ArtifactStats s;
    const auto ai = analyzeTake (in.data(), (int) in.size(), sr).analysis;
    const auto ao = analyzeTake (out.data(), (int) out.size(), sr).analysis;
    const int hop = ai.hop;
    auto hf = [hop] (const std::vector<float>& v, int k)
    {
        double e = 0; int c = 0;
        for (int i = k * hop - hop; i < k * hop + hop; ++i)
            if (i > 0 && i < (int) v.size()) { const double d = v[(size_t) i] - v[(size_t) i - 1]; e += d * d; ++c; }
        return c ? std::sqrt (e / c) : 0.0;
    };
    const float breathGate = std::pow (10.0f, -58.0f / 20.0f);
    for (int k = 2; k < juce::jmin (ai.numFrames(), ao.numFrames()); ++k)
    {
        ++s.frames;
        const bool breath = ! ai.voiced[(size_t) k] && ai.rms[(size_t) k] > breathGate && ai.aperiodicity[(size_t) k] > 0.3f;
        if (breath)
        {
            ++s.breathFrames;
            if (ao.aperiodicity[(size_t) k] < 0.15f && ao.rms[(size_t) k] > breathGate) ++s.buzzInBreath;
        }
        const double hi = hf (in, k), ho = hf (out, k);
        if (ho > 2.0 * hi + 2e-4)
        {
            ++s.staticFrames;
            if (s.worst.size() < 12) s.worst.push_back (k * hop / sr);
        }
    }
    return s;
}

// Clicks: samples whose second difference is far above the local (5 ms) level of second differences.
static int countClicks (const std::vector<float>& y, double sr, double t0, double t1)
{
    const int w = (int) (0.005 * sr);
    std::vector<float> d2 (y.size(), 0.0f);
    for (size_t i = 2; i < y.size(); ++i) d2[i] = std::abs (y[i] - 2.0f * y[i - 1] + y[i - 2]);
    int clicks = 0;
    for (int i = (int) (t0 * sr) + w; i < (int) (t1 * sr) - w && i < (int) y.size() - w; i += 1)
    {
        double local = 0;
        for (int j = i - w; j < i + w; j += 4) local += d2[(size_t) j];
        local /= (2 * w / 4);
        if (d2[(size_t) i] > 10.0 * local + 1e-4) { ++clicks; i += w; }
    }
    return clicks;
}

static void writeWav (const juce::File& f, const std::vector<float>& x, double sr)
{
    f.deleteFile();
    juce::WavAudioFormat fmt;
    std::unique_ptr<juce::OutputStream> os = std::make_unique<juce::FileOutputStream> (f);
    auto w = fmt.createWriterFor (os, juce::AudioFormatWriterOptions{}.withSampleRate (sr).withNumChannels (1).withBitsPerSample (24));
    if (w == nullptr) return;
    juce::AudioBuffer<float> b (1, (int) x.size());
    for (int i = 0; i < (int) x.size(); ++i) b.setSample (0, i, x[(size_t) i]);
    w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
}

// Weighted mean pitch and stddev of voiced frames whose centre lies in [t0, t1] seconds.
struct PitchStats { float mean = 0, sd = 0; int frames = 0; };
static PitchStats pitchIn (const Analysis& a, double t0, double t1)
{
    double s = 0, ss = 0; int c = 0;
    for (int k = 0; k < a.numFrames(); ++k)
    {
        const double t = (double) k * a.hop / a.sampleRate;
        if (t < t0 || t > t1 || ! a.voiced[(size_t) k]) continue;
        s += a.midi[(size_t) k]; ss += a.midi[(size_t) k] * a.midi[(size_t) k]; ++c;
    }
    PitchStats p;
    p.frames = c;
    if (c > 0) { p.mean = (float) (s / c); p.sd = (float) std::sqrt (juce::jmax (0.0, ss / c - p.mean * p.mean)); }
    return p;
}

static double rmsIn (const std::vector<float>& x, double sr, double t0, double t1)
{
    double s = 0; int c = 0;
    for (int i = (int) (t0 * sr); i < (int) (t1 * sr) && i < (int) x.size(); ++i) { s += x[(size_t) i] * x[(size_t) i]; ++c; }
    return c ? std::sqrt (s / c) : 0.0;
}

static double centroidIn (const std::vector<float>& x, double sr, double t0, double t1)
{
    FFT fft (12);
    const int N = fft.size();
    double num = 0, den = 0;
    for (int s = (int) (t0 * sr); s + N < (int) (t1 * sr); s += N / 2)
    {
        std::vector<std::complex<float>> b ((size_t) N);
        for (int i = 0; i < N; ++i)
            b[(size_t) i] = { x[(size_t) (s + i)] * (0.5f - 0.5f * std::cos (6.2831853f * i / N)), 0.0f };
        fft.forward (b.data());
        for (int k = 1; k < N / 2; ++k)
        {
            const double m = std::abs (b[(size_t) k]);
            num += m * k * sr / N; den += m;
        }
    }
    return den > 0 ? num / den : 0.0;
}

static int noteAt (const std::vector<Note>& notes, const Analysis& a, double t)
{
    for (size_t i = 0; i < notes.size(); ++i)
        if (t * a.sampleRate >= notes[i].outStart && t * a.sampleRate < notes[i].outEnd) return (int) i;
    return -1;
}

static std::vector<float> renderWith (const std::vector<float>& x, const Analysis& a, const std::vector<Note>& n)
{
    std::vector<float> out;
    renderTake (x.data(), a, n, out);
    return out;
}

static std::vector<std::vector<float>> readAudioFile (const juce::File& f, double& rate)
{
    juce::AudioFormatManager fm;
    fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (f));
    std::vector<std::vector<float>> out;
    if (r == nullptr) return out;
    rate = r->sampleRate;
    juce::AudioBuffer<float> b ((int) r->numChannels, (int) r->lengthInSamples);
    r->read (&b, 0, b.getNumSamples(), 0, true, true);
    for (int ch = 0; ch < b.getNumChannels(); ++ch)
        out.emplace_back (b.getReadPointer (ch), b.getReadPointer (ch) + b.getNumSamples());
    std::printf ("  %s: %d ch, %.0f Hz, %d bit, %.1f s\n", f.getFileName().toRawUTF8(), (int) r->numChannels, r->sampleRate,
                 (int) r->bitsPerSample, b.getNumSamples() / r->sampleRate);
    return out;
}

// ---- what a note-length edit does to the sound, measured through the real engine (partial render and all) ----
struct StretchResult
{
    double seamDb = -200, seamJump = 0, maxDev = 0, maxLevelDb = 0;
    int devFrames = 0, voicedFrames = 0, clicksOut = 0, clicksIn = 0, buzz = 0, breath = 0;
    double maxExpand = 1;
};

static bool dumpProblems = false;
static StretchResult stretchCase (Engine& eng, const std::vector<float>& x, double sr, const std::vector<Note>& base,
                                  int idx, bool leftEdge, double delta)
{
    StretchResult r;
    const auto ap = eng.getAnalysis();
    const auto& a = *ap;
    eng.setNotes (base);
    eng.renderBlocking();
    auto e = base;
    if (delta != 0.0)
        stretchNoteEdge (e, base, idx, leftEdge, delta, a);
    eng.setNotes (e);
    eng.renderBlocking();
    const auto partial = eng.getRenderedCopy()[0];
    const auto range = eng.getLastRenderedRange();

    const auto& nb = e[(size_t) idx];
    const int n = (int) x.size();
    const int c0 = juce::jmax (0, (int) (juce::jmin (base[(size_t) idx].outStart, nb.outStart) - 0.5 * sr));
    const int c1 = juce::jmin (n, (int) (juce::jmax (base[(size_t) idx].outEnd, nb.outEnd) + 0.8 * sr));

    // what a complete render of these notes would give, through the end of the region the edit could disturb
    const int fullEnd = juce::jmin (n, juce::jmax (c1, range.getEnd() + (int) (0.5 * sr)));
    const int fullStart = juce::jmin (c0, range.getStart());
    std::vector<std::vector<float>> outs;
    renderTake ({ x.data() }, a, e, outs, fullStart, fullEnd);
    const auto& full = outs[0];

    // seam: is the part kept from the previous render what a complete render would have produced?
    if (range.getEnd() < fullEnd)
    {
        double de = 0, se = 0;
        const int s = range.getEnd(), t = juce::jmin (fullEnd, s + (int) (0.1 * sr));
        for (int i = s; i < t; ++i) { se += full[(size_t) i] * full[(size_t) i]; de += std::pow (full[(size_t) i] - partial[(size_t) i], 2); }
        r.seamDb = se > 1e-9 ? 10 * std::log10 ((de + 1e-20) / se) : -200.0;
        if (s > 64 && s + 64 < n)
        {
            double typical = 0;
            for (int i = s - 64; i < s + 64; ++i) typical += std::abs (partial[(size_t) i + 1] - partial[(size_t) i]);
            typical /= 128;
            r.seamJump = std::abs (partial[(size_t) s] - partial[(size_t) s - 1]) / juce::jmax (typical, 1e-6);
        }
    }

    // pitch and level against what this edit should give, frame by frame
    TimeMap tm;
    tm.build (e, a.hop, a.numSamples);
    const auto curves = buildCurves (a, e);
    std::vector<float> crop (partial.begin() + c0, partial.begin() + c1);
    const auto oa = analyzeTake (crop.data(), (int) crop.size(), sr).analysis;
    const float gate = std::pow (10.0f, -50.0f / 20.0f);
    for (int k = 4; k < oa.numFrames() - 4; ++k)
    {
        const double t = c0 + (double) k * oa.hop;
        const int fi = (int) std::lround (tm.toInput (t) / a.hop);
        if (fi < 3 || fi >= a.numFrames() - 3) continue;
        const bool stableIn = a.voiced[(size_t) fi] && a.voiced[(size_t) fi - 3] && a.voiced[(size_t) fi + 3]
                              && std::abs (a.midi[(size_t) fi + 3] - a.midi[(size_t) fi - 3]) < 0.6f
                              && std::abs (curves.shift[(size_t) fi + 3] - curves.shift[(size_t) fi - 3]) < 0.3f;
        if (stableIn && oa.voiced[(size_t) k] && a.rms[(size_t) fi] > gate)
        {
            const float want = a.midi[(size_t) fi] + curves.shift[(size_t) fi];
            const double d = std::abs (oa.midi[(size_t) k] - want);
            ++r.voicedFrames;
            if (d > 0.4)
            {
                ++r.devFrames;
                if (dumpProblems) std::printf ("      off-pitch %.1f st at %.3fs  (note %.3f-%.3f, was %.3f-%.3f)\n", d, t / sr, nb.outStart / sr, nb.outEnd / sr,
                                               base[(size_t) idx].outStart / sr, base[(size_t) idx].outEnd / sr);
            }
            r.maxDev = juce::jmax (r.maxDev, d);
        }
        if (a.rms[(size_t) fi] > gate)
        {
            // level over the same stretch of the performance, not over the same number of samples
            const int w = (int) (0.012 * sr);
            const double i0 = tm.toInput (t - w), i1 = tm.toInput (t + w);
            const double wantRms = rmsIn (x, sr, i0 / sr, i1 / sr) * curves.gain[(size_t) fi];
            const double gotRms = rmsIn (partial, sr, (t - w) / sr, (t + w) / sr);
            const double db = 20 * std::log10 ((gotRms + 1e-6) / (wantRms + 1e-6));
            if (dumpProblems && std::abs (db) > 5.0)
                std::printf ("      level %+.1f dB at %.3fs  (note %.3f-%.3f, was %.3f-%.3f)\n", db, t / sr, nb.outStart / sr, nb.outEnd / sr,
                             base[(size_t) idx].outStart / sr, base[(size_t) idx].outEnd / sr);
            r.maxLevelDb = juce::jmax (r.maxLevelDb, db);
        }
        if (! a.voiced[(size_t) fi] && a.rms[(size_t) fi] > gate && a.aperiodicity[(size_t) fi] > 0.3f)
        {
            ++r.breath;
            if (oa.aperiodicity[(size_t) k] < 0.15f) ++r.buzz;
        }
    }
    r.clicksOut = countClicks (partial, sr, c0 / sr, c1 / sr);
    if (dumpProblems)
    {
        // where the clicks are that the input does not have
        for (double w = c0 / sr; w + 0.02 < c1 / sr; w += 0.02)
            if (const int co = countClicks (partial, sr, w, w + 0.02); co > 0 && countClicks (x, sr, tm.toInput (w * sr) / sr - 0.01, tm.toInput ((w + 0.02) * sr) / sr + 0.01) == 0)
                std::printf ("      click at %.3fs  input %.3fs (note %.3f-%.3f, was %.3f-%.3f)\n", w, tm.toInput (w * sr) / sr, nb.outStart / sr, nb.outEnd / sr,
                             base[(size_t) idx].outStart / sr, base[(size_t) idx].outEnd / sr);
    }
    r.clicksIn = countClicks (x, sr, c0 / sr, c1 / sr);
    for (double s = c0; s < c1; s += a.hop)
    {
        const double i0 = tm.toInput (s), i1 = tm.toInput (s + a.hop);
        if (i1 > i0 + 1.0) r.maxExpand = juce::jmax (r.maxExpand, a.hop / (i1 - i0));
    }
    return r;
}

// NF_STRETCH_WAV=<file>: lengthen and shorten notes of a real recording and report anything that goes wrong.
static int stretchReport (const juce::File& wav)
{
    double sr = 44100;
    auto chans = readAudioFile (wav, sr);
    if (chans.empty()) return 1;
    std::vector<float> x (chans[0].size(), 0.0f);
    for (auto& c : chans) for (size_t i = 0; i < x.size(); ++i) x[i] += c[i] / (float) chans.size();
    Engine eng;
    eng.loadTakeBlocking (x, sr, 0);
    eng.renderBlocking();
    const auto orig = eng.getNotes();
    std::vector<int> picks;
    for (int i = 1; i + 1 < (int) orig.size(); ++i)
        if ((orig[(size_t) i].outEnd - orig[(size_t) i].outStart) / sr > 0.15) picks.push_back (i);
    const int step = juce::jmax (1, (int) picks.size() / 14);
    for (bool tuned : { false, true })
    {
        auto base = orig;
        if (tuned) { for (auto& n : base) n.selected = true; correctPitch (base, 1.0f, 0.5f, nullptr); for (auto& n : base) n.selected = false; }
        std::printf ("== %s notes (%d notes, testing every %d)\n", tuned ? "pitch-corrected" : "untuned", (int) base.size(), step);
        struct C { const char* name; bool left; double frac; };
        for (const C& c : { C { "no edit", false, 0.0 }, C { "end +30%", false, 0.3 }, C { "end +100%", false, 1.0 }, C { "end -30%", false, -0.3 }, C { "end -60%", false, -0.6 },
                            C { "start +30%", true, -0.3 }, C { "start +100%", true, -1.0 }, C { "start -30%", true, 0.3 }, C { "start -60%", true, 0.6 } })
        {
            StretchResult sum; double worstSeam = -200, worstJump = 0, worstDev = 0, worstLevel = 0, worstExp = 1; int count = 0, seams = 0, wIdx = -1;
            for (size_t p = 0; p < picks.size(); p += (size_t) step)
            {
                const int i = picks[p];
                const double L = base[(size_t) i].outEnd - base[(size_t) i].outStart;
                dumpProblems = juce::SystemStats::getEnvironmentVariable ("NF_STRETCH_DUMP", {}) == juce::String (c.name) && tuned;
                const auto r = stretchCase (eng, x, sr, base, i, c.left, c.frac * L);
                ++count;
                sum.devFrames += r.devFrames; sum.voicedFrames += r.voicedFrames; sum.clicksOut += r.clicksOut; sum.clicksIn += r.clicksIn; sum.buzz += r.buzz; sum.breath += r.breath;
                if (r.seamDb > -40) ++seams;
                if (r.seamDb > worstSeam) { worstSeam = r.seamDb; wIdx = i; }
                worstJump = juce::jmax (worstJump, r.seamJump); worstDev = juce::jmax (worstDev, r.maxDev); worstLevel = juce::jmax (worstLevel, r.maxLevelDb); worstExp = juce::jmax (worstExp, r.maxExpand);
            }
            std::printf ("  %-12s bad seams %2d/%d (worst %6.1f dB note %d, jump x%4.1f)  off-pitch %4d/%d (max %4.1f st)  clicks %3d (input %3d)  buzz %3d/%d  level +%4.1f dB  expand x%.1f\n",
                         c.name, seams, count, worstSeam, wIdx, worstJump, sum.devFrames, sum.voicedFrames, worstDev, sum.clicksOut, sum.clicksIn, sum.buzz, sum.breath, worstLevel, worstExp);
            std::fflush (stdout);
        }
    }
    return 0;
}

static int realRecordingReport (const juce::File& wav, const juce::File& outDir);

int main()
{
    if (auto cmp = juce::SystemStats::getEnvironmentVariable ("NF_COMPARE", {}); cmp.isNotEmpty())
    {
        // NF_COMPARE=a.wav|b.wav : how different are two recordings (e.g. dry insert vs processed insert)?
        juce::ScopedJuceInitialiser_GUI gui;
        double ra = 0, rb = 0;
        auto a = readAudioFile (juce::File (cmp.upToFirstOccurrenceOf ("|", false, false)), ra);
        auto b = readAudioFile (juce::File (cmp.fromFirstOccurrenceOf ("|", false, false)), rb);
        if (a.empty() || b.empty()) return 1;
        double s = 0, e = 0;
        const size_t n = juce::jmin (a[0].size(), b[0].size());
        for (size_t i = 0; i < n; ++i) { s += a[0][i] * a[0][i]; e += std::pow (a[0][i] - b[0][i], 2); }
        std::printf ("  difference: %.1f dB below the signal\n", 10 * std::log10 ((s + 1e-20) / (e + 1e-20)));

        // line b up against a (b = a processed by the chain, with some latency)
        std::vector<float> ma (a[0].size()), mb (b[0].size());
        for (size_t i = 0; i < ma.size(); ++i) { ma[i] = 0; for (auto& ch : a) ma[i] += ch[i] / (float) a.size(); }
        for (size_t i = 0; i < mb.size(); ++i) { mb[i] = 0; for (auto& ch : b) mb[i] += ch[i] / (float) b.size(); }
        // pick the loudest 4 s of a as the probe
        const int win = (int) (4.0 * ra);
        int bestS = 0; double bestE = -1;
        for (int s0 = 0; s0 + win < (int) ma.size(); s0 += (int) ra / 2)
        {
            double en = 0; for (int i = s0; i < s0 + win; i += 4) en += ma[(size_t) i] * ma[(size_t) i];
            if (en > bestE) { bestE = en; bestS = s0; }
        }
        const auto al = findChunkInTake (mb.data(), (int) mb.size(), ma.data() + bestS, juce::jmin (win, (int) ma.size() - bestS));
        const long long lag = al.offset - bestS;
        std::printf ("  b is a delayed by %lld samples (%.1f ms), match %.0f%%\n", lag, 1000.0 * (double) lag / ra, al.confidence * 100.0);
        // static report on the aligned pair: a = before, b = after
        std::vector<float> bAligned (ma.size(), 0.0f);
        for (size_t i = 0; i < ma.size(); ++i) { const long long k = (long long) i + lag; if (k >= 0 && k < (long long) mb.size()) bAligned[i] = mb[(size_t) k]; }
        double xy = 0, xx = 0;
        for (size_t i = 0; i < ma.size(); ++i) { xy += ma[i] * bAligned[i]; xx += ma[i] * ma[i]; }
        std::printf ("  level of b relative to a: %.1f dB\n", 20 * std::log10 (std::abs (xy / (xx + 1e-20)) + 1e-12));
        const auto art = artifactStats (ma, bAligned, ra);
        std::printf ("  breath frames %d, breath turned buzzy %d, static/crackle frames %d of %d; clicks a %d, b %d\n", art.breathFrames,
                     art.buzzInBreath, art.staticFrames, art.frames, countClicks (ma, ra, 0.0, ma.size() / ra), countClicks (bAligned, ra, 0.0, ma.size() / ra));
        if (! art.worst.empty()) { std::printf ("  static at:"); for (double t : art.worst) std::printf (" %.2fs", t); std::printf ("\n"); }
        const auto od = juce::File::getCurrentWorkingDirectory().getChildFile ("test-out").getChildFile ("pair");
        od.createDirectory();
        writeWav (od.getChildFile ("a_before.wav"), ma, ra);
        writeWav (od.getChildFile ("b_after_aligned.wav"), bAligned, ra);
        return 0;
    }
    if (auto sw = juce::SystemStats::getEnvironmentVariable ("NF_STRETCH_WAV", {}); sw.isNotEmpty())
    {
        juce::ScopedJuceInitialiser_GUI gui;
        return stretchReport (juce::File (sw));
    }
    if (auto realPath = juce::SystemStats::getEnvironmentVariable ("NF_REAL_WAV", {}); realPath.isNotEmpty())
    {
        juce::ScopedJuceInitialiser_GUI gui;
        return realRecordingReport (juce::File (realPath), juce::File::getCurrentWorkingDirectory().getChildFile ("test-out").getChildFile ("real"));
    }

    juce::ScopedJuceInitialiser_GUI gui;
    const double sr = 44100.0;
    const auto outDir = juce::File::getCurrentWorkingDirectory().getChildFile ("test-out");
    outDir.createDirectory();

    const std::vector<SynthNote> phrase {
        { 0.10, 0.60, 57.0f, 0.45f, 5.5f, false }, // A3 with vibrato
        { 0.80, 0.50, 60.3f, 0.00f, 0.0f, false }, // C4, 30 cents sharp
        { 1.30, 0.50, 63.8f, 0.10f, 5.0f, true  }, // legato to E4, 20 cents flat
        { 1.95, 0.40, 67.0f, 0.00f, 0.0f, false }, // G4
        { 2.40, 0.35, 64.0f, 0.00f, 0.0f, false }, // E4
    };
    auto x = synthPhrase (sr, phrase, 3.0);
    // a sibilant between the first two notes
    std::mt19937 rng (7);
    std::normal_distribution<float> nd (0.0f, 0.02f);
    float hp = 0.0f, prev = 0.0f;
    for (int i = (int) (0.72 * sr); i < (int) (0.79 * sr); ++i) { const float w = nd (rng); hp = 0.9f * (hp + w - prev); prev = w; x[(size_t) i] += hp; }
    writeWav (outDir.getChildFile ("00_input.wav"), x, sr);

    std::printf ("== analysis\n");
    auto res = analyzeTake (x.data(), (int) x.size(), sr);
    const auto& a = res.analysis;
    auto notes = res.notes;
    for (auto& n : notes)
        std::printf ("  note %.3f-%.3fs centre %.2f (%s)\n", n.outStart / sr, n.outEnd / sr, n.origCenter, midiToName (n.origCenter).c_str());
    if (juce::SystemStats::getEnvironmentVariable ("NF_DUMP_FRAMES", {}).isNotEmpty())
        for (int k = 0; k < a.numFrames(); ++k)
            std::printf ("    f%4d %.4fs v%d midi %.2f rms %.4f\n", k, k * a.hop / sr, a.voiced[(size_t) k], a.midi[(size_t) k], a.rms[(size_t) k]);
    const float expected[] = { 57.0f, 60.3f, 63.8f, 67.0f, 64.0f };
    for (int i = 0; i < 5; ++i)
    {
        const double mid = phrase[(size_t) i].start + phrase[(size_t) i].dur * 0.5;
        const int idx = noteAt (notes, a, mid);
        const float c = idx >= 0 ? notes[(size_t) idx].origCenter : 0.0f;
        check (idx >= 0 && std::abs (c - expected[i]) < 0.15f, ("detected centre of synth note " + std::to_string (i)).c_str(), c);
    }
    check (notes.size() >= 5 && notes.size() <= 7, "note count within 5..7", (double) notes.size());

    std::printf ("== identity render\n");
    {
        auto y = renderWith (x, a, notes);
        double e = 0, s = 0;
        for (size_t i = 0; i < x.size(); ++i) { s += x[i] * x[i]; e += (x[i] - y[i]) * (x[i] - y[i]); }
        const double snr = 10.0 * std::log10 (s / juce::jmax (e, 1e-20));
        check (snr > 40.0, "unedited render SNR (dB) > 40", snr);
        writeWav (outDir.getChildFile ("01_identity.wav"), y, sr);
    }

    const int iA = noteAt (notes, a, 0.40), iC = noteAt (notes, a, 1.05), iE = noteAt (notes, a, 1.55), iG = noteAt (notes, a, 2.15);

    std::printf ("== pitch shift\n");
    for (float semis : { 3.0f, -5.0f, 12.0f, -12.0f })
    {
        auto e = notes;
        e[(size_t) iC].pitchOffset = semis;
        auto y = renderWith (x, a, e);
        auto ra = analyzeTake (y.data(), (int) y.size(), sr);
        const auto ps = pitchIn (ra.analysis, 0.9, 1.2);
        const double want = 60.3 + semis;
        check (std::abs (ps.mean - want) < 0.12, ("C4 note shifted by " + std::to_string ((int) semis) + " st: pitch error").c_str(), ps.mean - want);
        const double r0 = rmsIn (x, sr, 0.9, 1.2), r1 = rmsIn (y, sr, 0.9, 1.2);
        check (std::abs (20.0 * std::log10 (r1 / r0)) < 2.5, "  loudness change (dB) within 2.5", 20.0 * std::log10 (r1 / r0));
        if (semis == 3.0f) writeWav (outDir.getChildFile ("02_shift_up3.wav"), y, sr);
    }

    std::printf ("== correct pitch macro (snap centres to C major)\n");
    {
        auto e = notes;
        for (auto& n : e) n.selected = true;
        const Scale cmaj = Scale::fromPreset (0, 1);
        correctPitch (e, 1.0f, 0.0f, &cmaj);
        auto y = renderWith (x, a, e);
        auto ra = analyzeTake (y.data(), (int) y.size(), sr);
        const auto pc = pitchIn (ra.analysis, 0.9, 1.2), pe = pitchIn (ra.analysis, 1.45, 1.7);
        check (std::abs (pc.mean - 60.0f) < 0.1f, "C4 (+30c) corrected to 60.00", pc.mean);
        check (std::abs (pe.mean - 64.0f) < 0.1f, "E4 (-20c) corrected to 64.00", pe.mean);
        writeWav (outDir.getChildFile ("03_corrected.wav"), y, sr);
    }

    std::printf ("== vibrato (pitch modulation)\n");
    {
        const auto before = pitchIn (a, 0.25, 0.6);
        auto e = notes;
        e[(size_t) iA].modScale = 0.0f;
        auto y = renderWith (x, a, e);
        auto ra = analyzeTake (y.data(), (int) y.size(), sr);
        const auto after = pitchIn (ra.analysis, 0.25, 0.6);
        check (before.sd > 0.2f, "original vibrato depth (sd, st)", before.sd);
        check (after.sd < before.sd * 0.3f, "vibrato flattened (sd, st)", after.sd);
        check (std::abs (after.mean - 57.0f) < 0.1f, "  centre preserved", after.mean);
        writeWav (outDir.getChildFile ("04_no_vibrato.wav"), y, sr);

        e[(size_t) iA].modScale = 2.0f;
        auto y2 = renderWith (x, a, e);
        auto rb = analyzeTake (y2.data(), (int) y2.size(), sr);
        const auto doubled = pitchIn (rb.analysis, 0.25, 0.6);
        check (doubled.sd > before.sd * 1.6f, "vibrato doubled (sd, st)", doubled.sd);
        writeWav (outDir.getChildFile ("05_double_vibrato.wav"), y2, sr);
    }

    std::printf ("== formant\n");
    {
        auto e = notes;
        e[(size_t) iG].formant = 4.0f;
        auto y = renderWith (x, a, e);
        auto ra = analyzeTake (y.data(), (int) y.size(), sr);
        const double c0 = centroidIn (x, sr, 2.0, 2.3), c1 = centroidIn (y, sr, 2.0, 2.3);
        const auto pg = pitchIn (ra.analysis, 2.0, 2.3);
        check (c1 > c0 * 1.12, "spectral centroid raised by formant +4 (ratio)", c1 / c0);
        check (std::abs (pg.mean - 67.0f) < 0.12f, "  pitch unchanged", pg.mean);
        writeWav (outDir.getChildFile ("06_formant_up.wav"), y, sr);
    }

    std::printf ("== timing\n");
    {
        auto init = notes;
        for (auto& n : init) n.selected = false;
        auto e = init;
        stretchNoteEdge (e, init, iG, false, 0.15 * sr, a); // lengthen G4 by 150 ms (if room)
        const double gained = (e[(size_t) iG].outEnd - init[(size_t) iG].outEnd) / sr;
        auto y = renderWith (x, a, e);
        auto ra = analyzeTake (y.data(), (int) y.size(), sr);
        auto rn = ra.notes;
        const int g = noteAt (rn, ra.analysis, 2.15);
        const double len0 = (init[(size_t) iG].outEnd - init[(size_t) iG].outStart) / sr;
        const double len1 = g >= 0 ? (rn[(size_t) g].outEnd - rn[(size_t) g].outStart) / sr : 0.0;
        check (gained > 0.03, "edge moved (s)", gained);
        check (std::abs ((len1 - len0) - gained) < 0.04, "re-detected G4 lengthened by the same amount (s)", len1 - len0);
        const auto pg = pitchIn (ra.analysis, 2.0, 2.3);
        check (std::abs (pg.mean - 67.0f) < 0.12f, "  stretched note keeps its pitch", pg.mean);
        writeWav (outDir.getChildFile ("07_stretched.wav"), y, sr);

        auto m = init;
        m[(size_t) iE].selected = true;
        auto moved = m;
        moveNotesInTime (moved, m, -0.1 * sr, a);
        check (moved[(size_t) iE].outStart < m[(size_t) iE].outStart, "legato note moved earlier", (moved[(size_t) iE].outStart - m[(size_t) iE].outStart) / sr);
        check (std::abs (moved[(size_t) iE - 1].outEnd - moved[(size_t) iE].outStart) < 1.0, "touching neighbour follows", moved[(size_t) iE - 1].outEnd - moved[(size_t) iE].outStart);
    }

    std::printf ("== split / merge\n");
    {
        auto e = notes;
        const int frame = (notes[(size_t) iA].startFrame + notes[(size_t) iA].endFrame) / 2;
        check (splitNote (e, iA, frame, a), "split A3 in half", (double) e.size());
        check (mergeWithNext (e, iA, a), "merge it back", (double) e.size());
        check (e.size() == notes.size(), "  note count restored", (double) e.size());
    }

    std::printf ("== realistic voice: do edits sound glitchy?\n");
    {
        const std::vector<RealNote> song {
            { 0.10, 0.70, 57.25f, false, 0, 0 }, { 0.80, 0.45, 60.2f, true, 0, 1 }, { 1.25, 0.55, 64.3f, true, 1, 0 },
            { 1.95, 0.60, 62.1f, false, 2, 0 }, { 2.70, 0.80, 59.3f, false, 0, 2 }, { 3.50, 0.50, 52.2f, false, 0, 0 } };
        const auto rv = synthRealVoice (sr, song, 4.2, 99);
        writeWav (outDir.getChildFile ("20_real_voice_in.wav"), rv, sr);
        std::vector<std::pair<double, double>> spans;
        for (auto& s : song) spans.push_back ({ s.start + 0.12, s.start + s.dur - 0.08 });
        const auto ra = analyzeTake (rv.data(), (int) rv.size(), sr);
        std::printf ("  detected %d notes:", (int) ra.notes.size());
        for (auto& nn : ra.notes) std::printf (" %s", midiToName (nn.origCenter).c_str());
        std::printf ("\n");
        const auto base = glitchStats (rv, sr, spans);
        std::printf ("  %-28s roughness %.3f  pitch-jumps %5.1f%%  level-jumps %5.1f%%  max-step %4.1f dB\n", "original",
                     base.roughness, base.pitchJumps, base.levelJumps, base.maxLevelJumpDb);

        struct Case { const char* name; std::function<void (std::vector<Note>&)> edit; };
        const std::vector<Case> cases {
            { "no edit", [] (std::vector<Note>&) {} },
            { "all notes +2 st", [] (std::vector<Note>& v) { for (auto& n : v) n.pitchOffset += 2.0f; } },
            { "all notes -3 st", [] (std::vector<Note>& v) { for (auto& n : v) n.pitchOffset -= 3.0f; } },
            { "correct pitch 100%/50%", [] (std::vector<Note>& v) { for (auto& n : v) n.selected = true; correctPitch (v, 1.0f, 0.5f, nullptr); } },
            { "vibrato flattened", [] (std::vector<Note>& v) { for (auto& n : v) n.modScale = 0.0f; } },
            { "+1 st and formant +2", [] (std::vector<Note>& v) { for (auto& n : v) { n.pitchOffset += 1.0f; n.formant = 2.0f; } } },
        };
        int idx = 0;
        for (auto& cs : cases)
        {
            auto e = ra.notes;
            cs.edit (e);
            std::vector<float> y;
            renderTake (rv.data(), ra.analysis, e, y);
            const auto g = glitchStats (y, sr, spans);
            std::printf ("  %-28s roughness %.3f  pitch-jumps %5.1f%%  level-jumps %5.1f%%  max-step %4.1f dB\n", cs.name,
                         g.roughness, g.pitchJumps, g.levelJumps, g.maxLevelJumpDb);
            check (g.roughness < base.roughness + 0.03, ("  " + std::string (cs.name) + ": no added roughness").c_str(), g.roughness - base.roughness);
            check (g.pitchJumps < base.pitchJumps + 1.5, ("  " + std::string (cs.name) + ": no pitch glitches").c_str(), g.pitchJumps - base.pitchJumps);
            check (g.levelJumps < base.levelJumps + 1.5 && g.maxLevelJumpDb < base.maxLevelJumpDb + 2.0,
                   ("  " + std::string (cs.name) + ": no volume glitches").c_str(), g.levelJumps - base.levelJumps);
            const int clicksIn = countClicks (rv, sr, 0.0, 4.2), clicksOut = countClicks (y, sr, 0.0, 4.2);
            std::printf ("  %-28s clicks: original %d, edited %d\n", "", clicksIn, clicksOut);
            check (clicksOut <= clicksIn + 2, ("  " + std::string (cs.name) + ": no clicks").c_str(), clicksOut);
            writeWav (outDir.getChildFile ("21_real_voice_edit" + std::to_string (idx++) + ".wav"), y, sr);
        }
    }

    {
        // the click detector really does catch a click
        auto rv = synthRealVoice (sr, { { 0.10, 1.0, 57.0f, false, 0, 0 } }, 1.2, 5);
        const int before = countClicks (rv, sr, 0.0, 1.2);
        for (size_t i = (size_t) (0.5 * sr); i < (size_t) (0.5 * sr) + 64; ++i) rv[i] += 0.2f;
        check (countClicks (rv, sr, 0.0, 1.2) >= before + 1, "click detector sanity check (catches an injected click)", countClicks (rv, sr, 0.0, 1.2));
    }

    std::printf ("== realistic voice WITH REVERB before NoteForge\n");
    {
        const std::vector<RealNote> song {
            { 0.10, 0.70, 57.25f, false, 0, 0 }, { 0.80, 0.45, 60.2f, true, 0, 1 }, { 1.25, 0.55, 64.3f, true, 1, 0 },
            { 1.95, 0.60, 62.1f, false, 2, 0 }, { 2.70, 0.80, 59.3f, false, 0, 2 }, { 3.50, 0.50, 52.2f, false, 0, 0 } };
        auto rv = synthRealVoice (sr, song, 4.2, 99);
        juce::Reverb verb;
        juce::Reverb::Parameters vp;
        vp.roomSize = 0.75f; vp.damping = 0.4f; vp.wetLevel = 0.35f; vp.dryLevel = 0.8f; vp.width = 0.0f;
        verb.setParameters (vp);
        verb.setSampleRate (sr);
        verb.processMono (rv.data(), (int) rv.size());
        writeWav (outDir.getChildFile ("22_reverb_voice_in.wav"), rv, sr);
        std::vector<std::pair<double, double>> spans;
        for (auto& s : song) spans.push_back ({ s.start + 0.12, s.start + s.dur - 0.08 });
        const auto ra = analyzeTake (rv.data(), (int) rv.size(), sr);
        const auto base = glitchStats (rv, sr, spans);
        std::printf ("  %-28s roughness %.3f  pitch-jumps %5.1f%%  level-jumps %5.1f%%\n", "original (with reverb)", base.roughness, base.pitchJumps, base.levelJumps);
        auto e = ra.notes;
        for (auto& n : e) n.selected = true;
        correctPitch (e, 1.0f, 0.5f, nullptr);
        for (auto& n : e) n.pitchOffset += 2.0f;
        std::vector<float> y;
        renderTake (rv.data(), ra.analysis, e, y);
        const auto g = glitchStats (y, sr, spans);
        std::printf ("  %-28s roughness %.3f  pitch-jumps %5.1f%%  level-jumps %5.1f%%\n", "correct + 2 st", g.roughness, g.pitchJumps, g.levelJumps);
        writeWav (outDir.getChildFile ("23_reverb_voice_edited.wav"), y, sr);
    }

    std::printf ("== custom note set (note picker)\n");
    {
        Scale cTriad { 0, 0, (1u << 0) | (1u << 4) | (1u << 7) }; // only C, E, G allowed
        check (cTriad.snap (61.2f) == 60.0f && cTriad.snap (62.6f) == 64.0f && cTriad.snap (66.0f) == 67.0f,
               "snap goes only to the picked notes (C/E/G)", cTriad.snap (62.6f));
        check (Scale::fromPreset (9, 2).mask == presetMask (9, 2) && Scale::fromPreset (9, 2).contains (60)
                   && ! Scale::fromPreset (9, 2).contains (61), "A minor preset mask", (double) presetMask (9, 2));
        auto e = notes;
        for (auto& n : e) n.selected = true;
        correctPitch (e, 1.0f, 0.0f, &cTriad);
        check (std::abs (e[(size_t) iE].center() - 64.0f) < 1e-4f && std::abs (e[(size_t) iC].center() - 60.0f) < 1e-4f,
               "correct pitch uses the picked notes", e[(size_t) iE].center());
    }

    std::printf ("== polyphonic mode (chords)\n");
    {
        // chords and a melody over a held bass, played by the built-in Steinway
        struct PN { double t, d; int m; };
        const std::vector<PN> score {
            { 0.20, 1.30, 60 }, { 0.20, 1.30, 64 }, { 0.20, 1.30, 67 },                     // C major
            { 1.80, 1.40, 57 }, { 1.80, 1.40, 60 }, { 1.80, 1.40, 64 }, { 1.80, 1.40, 67 }, // A minor 7
            { 3.60, 1.80, 43 }, { 3.60, 0.55, 71 }, { 4.20, 0.55, 74 }, { 4.80, 0.55, 79 }, // melody over a low G
        };
        const double total = 5.9;
        std::vector<float> x ((size_t) (total * sr), 0.0f);
        {
            PianoSynth piano;
            piano.prepare (sr);
            const int block = 32;
            for (int i = 0; i < (int) x.size(); i += block)
            {
                const double t0 = (double) i / sr, t1 = (double) (i + block) / sr;
                for (auto& p : score)
                {
                    if (p.t >= t0 && p.t < t1) piano.noteOn (p.m, 0.8f);
                    if (p.t + p.d >= t0 && p.t + p.d < t1) piano.noteOff (p.m);
                }
                float* ch[] = { x.data() + i };
                piano.render (ch, 1, juce::jmin (block, (int) x.size() - i));
            }
        }
        const auto r = analyzePolyphonic (x.data(), (int) x.size(), sr);
        const auto& a = r.analysis;
        check (a.poly && ! r.notes.empty(), "polyphonic analysis finds notes", (double) r.notes.size());

        auto sounding = [&] (const Note& n, double t) { return t >= n.inStart (a.hop) / sr && t < n.inEnd (a.hop) / sr; };
        int found = 0;
        for (auto& p : score)
        {
            const double mid = p.t + 0.5 * p.d;
            for (auto& n : r.notes)
                if (sounding (n, mid) && std::abs (n.origCenter - (float) p.m) < 0.5f) { ++found; break; }
        }
        int real = 0;
        for (auto& n : r.notes)
        {
            const double mid = 0.5 * (n.inStart (a.hop) + n.inEnd (a.hop)) / sr;
            for (auto& p : score)
                if (mid >= p.t && mid < p.t + p.d + 0.15 && std::abs (n.origCenter - (float) p.m) < 0.5f) { ++real; break; }
        }
        check (found >= (int) score.size() - 2, "finds the notes of chords (recall)", (double) found / (double) score.size());
        check (real >= (int) (0.6 * (double) r.notes.size()), "few phantom notes (precision)", (double) real / (double) r.notes.size());

        // the model detector at the default sensitivity: every note of the score at its pitch, few others
        {
            const float shownFrom = polyConfidenceThreshold (kPolyDefaultSensitivity);
            int foundShown = 0, realShown = 0, shown = 0;
            float worstCents = 0.0f;
            for (auto& p : score)
                for (auto& n : r.notes)
                    if (n.polyConf >= shownFrom && sounding (n, p.t + 0.5 * p.d) && std::abs (n.origCenter - (float) p.m) < 0.5f)
                    {
                        ++foundShown;
                        worstCents = juce::jmax (worstCents, 100.0f * std::abs (n.origCenter - (float) p.m));
                        break;
                    }
            for (auto& n : r.notes)
            {
                if (n.polyConf < shownFrom) continue;
                ++shown;
                const double mid = 0.5 * (n.inStart (a.hop) + n.inEnd (a.hop)) / sr;
                for (auto& p : score)
                    if (mid >= p.t && mid < p.t + p.d + 0.15 && std::abs (n.origCenter - (float) p.m) < 0.5f) { ++realShown; break; }
            }
            check (foundShown == (int) score.size(), "model: every chord note shown at the default sensitivity", foundShown);
            check (realShown * 5 >= shown * 4, "model: at least 80% of the notes shown are real", (double) realShown / juce::jmax (1, shown));
            check (worstCents < 15.0f, "model: note centres within 15 cents of the keys", worstCents);
        }
        // confidence contract: polyConf in (0, 1]; the threshold falls as sensitivity rises, so each setting shows
        // a superset of the one below; the default threshold is 0.5 and 1 shows every candidate
        {
            bool inRange = true;
            float lowest = 1.0f;
            for (auto& n : r.notes)
            {
                inRange = inRange && n.polyConf > 0.0f && n.polyConf <= 1.0f;
                lowest = juce::jmin (lowest, n.polyConf);
            }
            check (inRange, "every polyphonic note has a confidence in (0, 1]", (double) r.notes.size());
            bool nested = true;
            for (int i = 1; i <= 100; ++i)
            {
                const float lo = polyConfidenceThreshold ((float) (i - 1) / 100.0f), hi = polyConfidenceThreshold ((float) i / 100.0f);
                nested = nested && hi <= lo;
                for (auto& n : r.notes)
                    nested = nested && (n.polyConf < lo || n.polyConf >= hi); // shown at the lower setting -> shown at the higher
            }
            check (nested && std::abs (polyConfidenceThreshold (kPolyDefaultSensitivity) - 0.5f) < 1.0e-6f && polyConfidenceThreshold (1.0f) <= lowest
                       && polyConfidenceThreshold (0.0f) > 0.9f,
                   "sensitivity threshold monotonic, 0.5 at the default, all candidates at 1", (double) lowest);
            // the classical fallback keeps the same contract
            PolySettings classical;
            classical.useModel = false;
            const auto rc = analyzePolyphonic (x.data(), (int) x.size(), sr, nullptr, nullptr, classical);
            int sure = 0;
            bool classicalOk = ! rc.notes.empty();
            for (auto& n : rc.notes)
            {
                classicalOk = classicalOk && n.polyConf > 0.0f && n.polyConf <= 1.0f;
                sure += n.polyConf >= 0.5f ? 1 : 0;
            }
            check (classicalOk && sure > 0, "classical detector: notes with confidences, a sure set", (double) sure);
        }

        // level of a pure frequency over a stretch of the audio, in dB
        auto levelDb = [&] (const std::vector<float>& y, double t0, double t1, double hz)
        {
            const int s0 = (int) (t0 * sr), s1 = (int) (t1 * sr);
            double re = 0.0, im = 0.0, wsum = 0.0;
            for (int i = s0; i < s1; ++i)
            {
                const double w = 0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (i - s0) / (s1 - s0));
                re += y[(size_t) i] * w * std::cos (2.0 * juce::MathConstants<double>::pi * hz * i / sr);
                im -= y[(size_t) i] * w * std::sin (2.0 * juce::MathConstants<double>::pi * hz * i / sr);
                wsum += w;
            }
            return 20.0 * std::log10 (std::sqrt (re * re + im * im) / wsum + 1.0e-12);
        };
        auto hz = [] (double m) { return 440.0 * std::pow (2.0, (m - 69.0) / 12.0); };
        auto findNote = [&] (const std::vector<Note>& ns, double t, int m)
        {
            for (size_t i = 0; i < ns.size(); ++i)
                if (sounding (ns[i], t) && std::abs (ns[i].origCenter - (float) m) < 0.5f) return (int) i;
            return -1;
        };

        std::vector<const float*> in { x.data() };
        std::vector<std::vector<float>> out;
        renderPolyphonic (in, a, r.notes, out);
        float worst = 0.0f;
        for (size_t i = 0; i < x.size(); ++i) worst = juce::jmax (worst, std::abs (out[0][i] - x[i]));
        check (worst == 0.0f, "unedited polyphonic take renders unchanged", worst);

        // move the E of the C major chord down to E flat
        auto edited = r.notes;
        const int e4 = findNote (edited, 0.8, 64);
        check (e4 >= 0, "the E of the C major chord is a note of its own", e4);
        if (e4 >= 0)
        {
            edited[(size_t) e4].pitchOffset = -1.0f;
            renderPolyphonic (in, a, edited, out);
            const double eBefore = levelDb (x, 0.45, 1.35, hz (64)), eAfter = levelDb (out[0], 0.45, 1.35, hz (64));
            const double ebBefore = levelDb (x, 0.45, 1.35, hz (63)), ebAfter = levelDb (out[0], 0.45, 1.35, hz (63));
            check (eAfter < eBefore - 20.0, "E lifted out of the chord (dB lower)", eBefore - eAfter);
            check (ebAfter > ebBefore + 20.0 && std::abs (ebAfter - eBefore) < 4.0, "E flat sounds in its place, as loud (dB)", ebAfter - eBefore);
            double otherChange = 0.0;
            for (int m : { 60, 67 })
                otherChange = juce::jmax (otherChange, std::abs (levelDb (out[0], 0.45, 1.35, hz (m)) - levelDb (x, 0.45, 1.35, hz (m))));
            check (otherChange < 1.0, "C and G of the chord untouched (dB change)", otherChange);

            // the next chord's E is a separate strike and stays where it was
            const double nextE = std::abs (levelDb (out[0], 2.3, 3.0, hz (64)) - levelDb (x, 2.3, 3.0, hz (64)));
            check (nextE < 1.0, "the next chord is not affected (dB change)", nextE);

            // rendering only part of the take gives exactly the same samples
            std::vector<std::vector<float>> part { std::vector<float> (x.size(), 0.0f) };
            const int b0 = (int) (0.6 * sr), b1 = (int) (1.1 * sr);
            renderPolyphonic (in, a, edited, part, b0, b1);
            float d = 0.0f;
            for (int i = b0; i < b1; ++i) d = juce::jmax (d, std::abs (part[0][(size_t) i] - out[0][(size_t) i]));
            check (d == 0.0f, "partial polyphonic render matches the full render", d);
        }

        // mute the G of the A minor 7 chord; change the level of its A
        auto muted = r.notes;
        const int g4 = findNote (muted, 2.5, 67), a3 = findNote (muted, 2.5, 57);
        if (g4 >= 0) muted[(size_t) g4].muted = true;
        if (a3 >= 0) muted[(size_t) a3].gainDb = -6.0f;
        check (g4 >= 0 && a3 >= 0, "the G and A of the A minor 7 chord are notes of their own", (double) (g4 >= 0) + (a3 >= 0));
        renderPolyphonic (in, a, muted, out);
        const double gDrop = levelDb (x, 2.1, 3.0, hz (67)) - levelDb (out[0], 2.1, 3.0, hz (67));
        const double aDrop = levelDb (x, 2.1, 3.0, hz (57)) - levelDb (out[0], 2.1, 3.0, hz (57));
        check (gDrop > 20.0, "muted note's fundamental gone from the chord (dB lower)", gDrop);
        check (std::abs (aDrop - 6.0) < 2.0, "note level change inside a chord (dB)", aDrop);

        // the engine: algorithm switch, edits saved with the project
        Engine eng;
        eng.setPolyphonic (true);
        eng.loadTakeBlocking (x, sr, 0);
        auto ens = eng.getNotes();
        // the engine shows the candidates that pass the default sensitivity
        const auto shown = polyVisibleNotes (r.notes, {}, {}, kPolyDefaultSensitivity, a.hop);
        check (eng.getAnalysis() != nullptr && eng.getAnalysis()->poly && ens.size() == shown.size(), "engine detects polyphonic takes", (double) ens.size());
        const int ee = findNote (ens, 0.8, 64);
        if (ee >= 0)
        {
            ens[(size_t) ee].pitchOffset = -1.0f;
            eng.pushUndo();
            eng.setNotes (ens);
            eng.renderBlocking();
            const auto rendered = eng.getRenderedCopy();
            check (levelDb (rendered[0], 0.45, 1.35, hz (63)) > levelDb (x, 0.45, 1.35, hz (63)) + 20.0, "engine renders the polyphonic edit", 1.0);
            {
                // a clone of a chord note, moved to A4, sounds there while the original stays where it is
                auto withClone = ens;
                const int ci = cloneNote (withClone, ee, *eng.getAnalysis());
                withClone[(size_t) ci].pitchOffset = 5.0f;
                eng.setNotes (withClone);
                eng.renderBlocking();
                const auto cl = eng.getRenderedCopy();
                const double gain69 = levelDb (cl[0], 0.45, 1.35, hz (69)) - levelDb (rendered[0], 0.45, 1.35, hz (69));
                const double keep63 = levelDb (cl[0], 0.45, 1.35, hz (63)) - levelDb (rendered[0], 0.45, 1.35, hz (63));
                check (gain69 > 10.0, "a cloned chord note is heard at its new pitch (dB)", gain69);
                check (std::abs (keep63) < 1.5, "the original note stays as it was (dB)", keep63);
                std::fflush (stdout);
                eng.setNotes (ens);
                eng.renderBlocking();
            }

            const auto tree = eng.saveState();
            Engine eng2;
            eng2.loadState (tree);
            eng2.renderBlocking();
            const auto again = eng2.getRenderedCopy();
            float diff = 0.0f;
            for (size_t i = 0; i < again[0].size() && i < rendered[0].size(); ++i) diff = juce::jmax (diff, std::abs (again[0][i] - rendered[0][i]));
            check (eng2.isPolyphonic() && eng2.getNotes().size() == ens.size() && diff < 1.0e-4f,
                   "polyphonic take and its edits reload from the project", diff);

            // switching back to melodic re-detects the take as one voice
            eng2.setPolyphonic (false);
            eng2.waitUntilIdle (20000);
            check (eng2.getAnalysis() != nullptr && ! eng2.getAnalysis()->poly, "switching algorithm re-detects the take", 1.0);
        }
    }

    std::printf ("== polyphonic mode: timing, stretch, attack, formant\n");
    {
        struct PN { double t, d; int m; };
        const std::vector<PN> score {
            { 0.20, 1.30, 60 }, { 0.20, 1.30, 64 }, { 0.20, 1.30, 67 }, // C major
            { 1.90, 1.10, 48 }, { 2.30, 0.50, 76 },                     // a lone E5 over a held C3
            { 3.30, 1.20, 57 }, { 3.30, 1.20, 64 },                     // A3 + E4, then room to stretch
        };
        const double total = 6.6;
        std::vector<float> x ((size_t) (total * sr), 0.0f);
        {
            PianoSynth piano;
            piano.prepare (sr);
            const int block = 32;
            for (int i = 0; i < (int) x.size(); i += block)
            {
                const double t0 = (double) i / sr, t1 = (double) (i + block) / sr;
                for (auto& p : score)
                {
                    if (p.t >= t0 && p.t < t1) piano.noteOn (p.m, 0.8f);
                    if (p.t + p.d >= t0 && p.t + p.d < t1) piano.noteOff (p.m);
                }
                float* ch[] = { x.data() + i };
                piano.render (ch, 1, juce::jmin (block, (int) x.size() - i));
            }
        }
        const auto r = analyzePolyphonic (x.data(), (int) x.size(), sr);
        const auto& a = r.analysis;
        auto levelDb = [&] (const std::vector<float>& y, double t0, double t1, double hz)
        {
            const int s0 = (int) (t0 * sr), s1 = (int) (t1 * sr);
            double re = 0.0, im = 0.0, wsum = 0.0;
            for (int i = s0; i < s1; ++i)
            {
                const double w = 0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (i - s0) / (s1 - s0));
                re += y[(size_t) i] * w * std::cos (2.0 * juce::MathConstants<double>::pi * hz * i / sr);
                im -= y[(size_t) i] * w * std::sin (2.0 * juce::MathConstants<double>::pi * hz * i / sr);
                wsum += w;
            }
            return 20.0 * std::log10 (std::sqrt (re * re + im * im) / wsum + 1.0e-12);
        };
        // energy of the first difference: weighs the bright strike above the low partials
        auto brightDb = [&] (const std::vector<float>& y, double t0, double t1)
        {
            double e = 0.0;
            for (int i = (int) (t0 * sr); i < (int) (t1 * sr); ++i)
            {
                const double d = (double) y[(size_t) i] - y[(size_t) i - 1];
                e += d * d;
            }
            return 10.0 * std::log10 (e + 1.0e-20);
        };
        auto hz = [] (double m) { return 440.0 * std::pow (2.0, (m - 69.0) / 12.0); };
        auto findNote = [&] (double t, int m)
        {
            for (size_t i = 0; i < r.notes.size(); ++i)
            {
                const auto& n = r.notes[i];
                if (t >= n.inStart (a.hop) / sr && t < n.inEnd (a.hop) / sr && std::abs (n.origCenter - (float) m) < 0.5f) return (int) i;
            }
            return -1;
        };
        std::vector<const float*> in { x.data() };
        std::vector<std::vector<float>> out;
        const int e4 = findNote (0.8, 64), e5 = findNote (2.5, 76), a3 = findNote (3.8, 57);
        check (e4 >= 0 && e5 >= 0 && a3 >= 0, "test notes found", (double) (e4 >= 0) + (e5 >= 0) + (a3 >= 0));

        if (e4 >= 0)
        {
            // move the E of the C major chord 200 ms later
            auto ns = r.notes;
            auto& n = ns[(size_t) e4];
            check (! polyNoteEdited (n, a.hop), "unmoved note is not edited", 0.0);
            n.outStart += 0.2 * sr;
            n.outEnd += 0.2 * sr;
            check (polyNoteEdited (n, a.hop) && polyNoteMoved (n, a.hop), "moved note counts as edited", 1.0);
            const auto reach = polyNoteReach (a, n);
            check (reach.first <= (int) n.inStart (a.hop) && reach.second >= (int) (n.outEnd + 0.3 * sr), "reach covers old and new place", 1.0);
            renderPolyphonic (in, a, ns, out);
            const auto moved = out[0];
            const double on = n.inStart (a.hop) / sr;
            const double early = levelDb (x, on + 0.03, on + 0.18, hz (64));
            const double left = early - levelDb (moved, on + 0.03, on + 0.18, hz (64));
            const double arrived = levelDb (moved, on + 0.23, on + 0.38, hz (64)) - early;
            check (left > 15.0, "moved note leaves its old place (dB lower)", left);
            check (std::abs (arrived) < 2.0, "moved note sounds at its new place, as loud (dB)", arrived);
            double others = 0.0;
            for (int m : { 60, 67 })
                others = juce::jmax (others, std::abs (levelDb (moved, 0.3, 1.4, hz (m)) - levelDb (x, 0.3, 1.4, hz (m))));
            check (others < 0.5, "other chord notes untouched by the move (dB)", others);

            std::vector<std::vector<float>> part { std::vector<float> (x.size(), 0.0f) };
            const int b0 = (int) (0.5 * sr), b1 = (int) (0.9 * sr);
            renderPolyphonic (in, a, ns, part, b0, b1);
            float d = 0.0f;
            for (int i = b0; i < b1; ++i) d = juce::jmax (d, std::abs (part[0][(size_t) i] - moved[(size_t) i]));
            check (d == 0.0f, "partial render of a moved note matches the full render", d);

            // move + pitch: the note arrives at the new pitch
            n.pitchOffset = 2.0f;
            renderPolyphonic (in, a, ns, out);
            const double fs = levelDb (out[0], on + 0.23, on + 0.38, hz (66)) - early;
            check (std::abs (fs) < 3.0 && levelDb (out[0], on + 0.23, on + 0.38, hz (64)) < early - 15.0, "moved and re-pitched note (dB)", fs);

            // moved off the start of the take: clamped, no garbage
            n.pitchOffset = 0.0f;
            n.outStart = n.inStart (a.hop) - 1.0 * sr;
            n.outEnd = n.inEnd (a.hop) - 1.0 * sr;
            renderPolyphonic (in, a, ns, out);
            bool finite = out[0].size() == x.size();
            for (float v : out[0]) finite = finite && std::isfinite (v) && std::abs (v) < 4.0f;
            check (finite, "note moved before the take start renders clamped", 1.0);

            // formant: the note's spectral envelope moves, its pitch does not
            ns = r.notes;
            ns[(size_t) e4].formant = 5.0f;
            check (polyNoteEdited (ns[(size_t) e4]), "formant edit counts as edited", 1.0);
            renderPolyphonic (in, a, ns, out);
            auto tilt = [&] (const std::vector<float>& y)
            {
                double s = 0.0;
                for (int h : { 3, 4, 5 }) s += levelDb (y, 0.4, 1.3, h * hz (64)) - levelDb (y, 0.4, 1.3, hz (64));
                return s / 3.0;
            };
            const double up = tilt (out[0]) - tilt (x);
            const double f0Change = std::abs (levelDb (out[0], 0.4, 1.3, hz (64)) - levelDb (x, 0.4, 1.3, hz (64)));
            check (up > 2.0 && f0Change < 1.0, "formant +5: upper partials of the note louder (dB)", up);
            ns[(size_t) e4].formant = -5.0f;
            renderPolyphonic (in, a, ns, out);
            const double down = tilt (out[0]) - tilt (x);
            check (down < -2.0, "formant -5: upper partials of the note softer (dB)", down);
        }

        if (a3 >= 0)
        {
            // stretch the A3 to 1.5 times its length
            auto ns = r.notes;
            auto& n = ns[(size_t) a3];
            const double is = n.inStart (a.hop), ie = n.inEnd (a.hop);
            n.outEnd = n.outStart + 1.5 * (ie - is);
            renderPolyphonic (in, a, ns, out);
            // the stretched note follows the original decay, read at the slower rate (no dropouts, no phasing)
            const double keep = juce::jmin (polyWindowSize (sr) / 2.0, 0.3 * (ie - is));
            double worst = 0.0;
            for (double t = is / sr + 0.15; t < n.outEnd / sr - 0.15; t += 0.05)
            {
                const double tin = (is + keep + (t * sr - is - keep) / 1.5) / sr;
                worst = juce::jmax (worst, std::abs (levelDb (out[0], t - 0.05, t + 0.05, hz (57)) - levelDb (x, tin - 0.05, tin + 0.05, hz (57))));
            }
            check (worst < 3.0, "stretched note follows its own decay at the slower rate (dB)", worst);
            const double longer = levelDb (out[0], ie / sr + 0.1, n.outEnd / sr - 0.05, hz (57)) - levelDb (x, ie / sr + 0.1, n.outEnd / sr - 0.05, hz (57));
            check (longer > 10.0, "stretched note sounds past its old end (dB)", longer);
            const double e4Change = std::abs (levelDb (out[0], 3.4, 4.4, hz (64)) - levelDb (x, 3.4, 4.4, hz (64)));
            check (e4Change < 0.5, "the other note of the dyad is untouched (dB)", e4Change);

            // phases are propagated from the note's own start, so any range renders the same samples
            std::vector<std::vector<float>> part { std::vector<float> (x.size(), 0.0f) };
            const int b0 = (int) (4.3 * sr), b1 = (int) (4.7 * sr);
            n.pitchOffset = -1.0f;
            renderPolyphonic (in, a, ns, out);
            renderPolyphonic (in, a, ns, part, b0, b1);
            float d = 0.0f;
            for (int i = b0; i < b1; ++i) d = juce::jmax (d, std::abs (part[0][(size_t) i] - out[0][(size_t) i]));
            check (d == 0.0f, "partial render of a stretched, re-pitched note matches the full render", d);
        }

        if (e5 >= 0)
        {
            // mute the lone E5: its strike goes with it, the held C3 stays. The strike is shared by the notes that
            // start with it, so first delete what note assignment would: the model also reports a C4 (the held C3's
            // octave) starting with the E5, and some weak candidates
            std::vector<Note> ns;
            int e5Kept = -1;
            for (size_t i = 0; i < r.notes.size(); ++i)
            {
                const auto& q = r.notes[i];
                bool played = false;
                for (auto& p : score)
                    played = played || (std::abs (q.inStart (a.hop) / sr - p.t) < 0.1 && std::abs (q.origCenter - (float) p.m) < 0.5f);
                if (! played) continue;
                if ((int) i == e5) e5Kept = (int) ns.size();
                ns.push_back (q);
            }
            check (e5Kept >= 0, "the E5 is among the played notes", e5Kept);
            ns[(size_t) juce::jmax (0, e5Kept)].muted = true;
            renderPolyphonic (in, a, ns, out);
            const double on = ns[(size_t) juce::jmax (0, e5Kept)].inStart (a.hop) / sr;
            // (removing only the muted note's partials leaves about +0.5 dB here, the recording has +2.3 dB)
            const double before = brightDb (x, on - 0.035, on - 0.005);
            const double strikeOut = brightDb (out[0], on, on + 0.03) - before;
            check (strikeOut < -1.0, "muted note's strike is gone (dB over the held note)", strikeOut);
            const double c3 = std::abs (levelDb (out[0], 2.4, 2.9, hz (48)) - levelDb (x, 2.4, 2.9, hz (48)));
            check (c3 < 0.5, "held note under the muted one untouched (dB)", c3);
        }

        // the engine re-renders both the old and the new place of a moved note
        if (e4 >= 0)
        {
            Engine eng;
            eng.setPolyphonic (true);
            eng.loadTakeBlocking (x, sr, 0);
            auto ens = eng.getNotes();
            // the engine shows only the candidates above the sensitivity threshold: find the E4 among them
            int s4 = -1;
            for (size_t i = 0; i < ens.size(); ++i)
                if (ens[i].startFrame == r.notes[(size_t) e4].startFrame && ens[i].origCenter == r.notes[(size_t) e4].origCenter)
                    s4 = (int) i;
            if (s4 >= 0)
            {
                const size_t e4s = (size_t) s4;
                ens[e4s].gainDb = -3.0f;
                eng.setNotes (ens);
                eng.renderBlocking();
                ens[e4s].outStart += 0.3 * sr;
                ens[e4s].outEnd += 0.3 * sr;
                eng.setNotes (ens);
                eng.renderBlocking();
                const auto rendered = eng.getRenderedCopy();
                renderPolyphonic (in, a, ens, out);
                float d = 0.0f;
                for (size_t i = 0; i < x.size() && i < rendered[0].size(); ++i) d = juce::jmax (d, std::abs (rendered[0][i] - out[0][i]));
                check (d < 1.0e-6f, "engine renders a moved poly note like a full render", d);
            }
            else
                check (false, "engine shows the E4 of the chord", (double) ens.size());
        }
    }

    std::printf ("== reference tuning (A4 other than 440 Hz)\n");
    {
        const float c432 = refHzToCents (432.0f), off = c432 * 0.01f;
        check (std::abs (c432 + 31.77f) < 0.01f && std::abs (refCentsToHz (c432) - 432.0f) < 1e-3f, "432 Hz = -31.77 cents and back", c432);
        Scale sc = Scale::fromPreset (0, 0);
        sc.refCents = c432;
        check (std::abs (sc.snap (60.1f) - (60.0f + off)) < 1e-4f && std::abs (sc.snap (59.0f) - (59.0f + off)) < 1e-4f
                   && std::abs (sc.snap (59.4f) - (60.0f + off)) < 1e-4f, // 59.4 is nearer C4 at 432 than B3 at 432
               "chromatic snap lands on the 432 Hz notes", sc.snap (60.1f));
        check (std::abs (sc.nearestNote (59.75f) - (60.0f + off)) < 1e-4f && sc.noteNumber (59.69f) == 60
                   && std::abs (sc.centsOff (60.0f + off + 0.1f) - 10.0f) < 0.01f,
               "names and cents follow the reference tuning", sc.centsOff (60.0f + off + 0.1f));
        Scale cTriad { 0, 0, (1u << 0) | (1u << 4) | (1u << 7), 50.0f }; // C/E/G, a quarter tone sharp
        check (std::abs (cTriad.snap (61.9f) - 60.5f) < 1e-4f && std::abs (cTriad.snap (64.7f) - 64.5f) < 1e-4f
                   && std::abs (cTriad.snap (66.3f) - 67.5f) < 1e-4f,
               "picked notes keep working with a shifted tuning", cTriad.snap (61.9f));
        Scale std440 = Scale::fromPreset (0, 1);
        check (std440.snap (60.8f) == 60.0f && std440.snap (61.2f) == 62.0f && std440.nearestNote (60.4f) == 60.0f && std440.centsOff (60.3f) > 29.9f,
               "440 Hz (0 cents) behaves exactly as before", std440.snap (61.2f));

        // C major at 432 Hz (the take's C is 30 c sharp of 440, i.e. 62 c sharp of 432: chromatically that is C#)
        Scale major432 = Scale::fromPreset (0, 1);
        major432.refCents = c432;
        auto e = notes;
        for (auto& n : e) n.selected = true;
        correctPitch (e, 1.0f, 0.0f, &major432);
        check (std::abs (e[(size_t) iC].center() - (60.0f + off)) < 1e-4f && std::abs (e[(size_t) iE].center() - (64.0f + off)) < 1e-4f,
               "correct pitch tunes to C major at A4 = 432 Hz", e[(size_t) iC].center());

        // live (C major): a held note 40 cents sharp of 440 lands on C4 of the reference tuning, for both engines
        std::vector<SynthNote> held { { 0.05, 1.4, 60.4f, 0.0f, 0.0f, false } };
        auto lx = synthPhrase (sr, held, 1.5);
        for (const float cents : { c432, refHzToCents (442.0f) })
            for (const bool lowLat : { false, true })
            {
                LiveTuner tuner;
                tuner.prepare (sr, 90.0f);
                LiveTuner::Params p;
                p.scale = Scale::fromPreset (0, 1);
                p.scale.refCents = cents;
                p.retuneMs = 0.0f;
                p.lowLatency = lowLat;
                std::vector<float> ly (lx.size());
                for (size_t i = 0; i < lx.size(); i += 512)
                    tuner.process (lx.data() + i, ly.data() + i, (int) juce::jmin ((size_t) 512, lx.size() - i), p);
                const int lat = tuner.latencySamples (lowLat);
                std::vector<float> aligned (ly.begin() + lat, ly.end());
                const auto pout = pitchIn (analyzeTake (aligned.data(), (int) aligned.size(), sr).analysis, 0.3, 1.2);
                const auto what = juce::String ("  live (") + (lowLat ? "low latency" : "high quality") + ") tunes to A4 = "
                                  + juce::String (refCentsToHz (cents), 0) + " Hz";
                check (std::abs (pout.mean - (60.0f + cents * 0.01f)) < 0.08f, what.toRawUTF8(), pout.mean);
            }

        PianoSynth piano;
        piano.prepare (sr);
        piano.setTuningCents (c432);
        std::vector<float> buf ((size_t) (sr * 0.7), 0.0f);
        float* ch[] = { buf.data() };
        piano.noteOn (69);
        piano.render (ch, 1, (int) buf.size());
        const auto pa = pitchIn (analyzeTake (buf.data(), (int) buf.size(), sr).analysis, 0.08, 0.6);
        check (std::abs (pa.mean - (69.0f + off)) < 0.12f, "piano A4 sounds at 432 Hz", pa.mean);
    }

    std::printf ("== live auto-tune (per voice range)\n");
    {
        std::vector<SynthNote> held { { 0.05, 1.4, 60.4f, 0.0f, 0.0f, false } }; // 40 cents sharp
        auto lx = synthPhrase (sr, held, 1.5);
        const auto pin = pitchIn (analyzeTake (lx.data(), (int) lx.size(), sr).analysis, 0.3, 1.2);
        check (std::abs (pin.mean - 60.4f) < 0.08f, "live input pitch", pin.mean);
        const float rangeHz[] = { 140.0f, 90.0f, 60.0f };
        const char* rangeName[] = { "high", "mid", "low" };
        for (int rIdx = 0; rIdx < 3; ++rIdx)
        {
            LiveTuner tuner;
            tuner.prepare (sr, rangeHz[rIdx]);
            LiveTuner::Params p;
            p.scale = Scale::fromPreset (0, 0);
            p.retuneMs = 0.0f;
            std::vector<float> ly (lx.size());
            for (size_t i = 0; i < lx.size(); i += 512)
            {
                const int len = (int) juce::jmin ((size_t) 512, lx.size() - i);
                tuner.process (lx.data() + i, ly.data() + i, len, p);
            }
            const int lat = tuner.latencySamples();
            std::vector<float> aligned (ly.begin() + lat, ly.end());
            auto ra = analyzeTake (aligned.data(), (int) aligned.size(), sr);
            const auto pout = pitchIn (ra.analysis, 0.3, 1.2);
            std::printf ("  %s range: latency %d samples (%.1f ms, was 118.9 ms)\n", rangeName[rIdx], lat, 1000.0 * lat / sr);
            check (std::abs (pout.mean - 60.0f) < 0.08f, "  live output snapped to C4", pout.mean);
            check (pout.sd < 0.08f, "  output steady (sd)", pout.sd);
            const double ldb = 20.0 * std::log10 (rmsIn (aligned, sr, 0.3, 1.2) / rmsIn (lx, sr, 0.3, 1.2));
            check (std::abs (ldb) < 2.0, "  live loudness change (dB) within 2", ldb);
            // note onsets line up once the reported latency is compensated
            auto onset = [&] (const std::vector<float>& v)
            {
                for (size_t i = 0; i < v.size(); ++i) if (std::abs (v[i]) > 0.1f) return (int) i;
                return -1;
            };
            check (std::abs (onset (aligned) - onset (lx)) < (int) (0.006 * sr), "  onset aligned after latency compensation (samples)", onset (aligned) - onset (lx));

            // with correction off, the output is the input delayed by exactly the reported latency
            LiveTuner bypass;
            bypass.prepare (sr, rangeHz[rIdx]);
            p.amount = 0.0f;
            std::vector<float> by (lx.size());
            for (size_t i = 0; i < lx.size(); i += 512)
                bypass.process (lx.data() + i, by.data() + i, (int) juce::jmin ((size_t) 512, lx.size() - i), p);
            double es = 0, ss = 0;
            for (int i = (int) (0.3 * sr); i < (int) (1.2 * sr); ++i)
            {
                const double d = by[(size_t) (i + lat)] - lx[(size_t) i];
                es += d * d; ss += (double) lx[(size_t) i] * lx[(size_t) i];
            }
            check (10 * std::log10 (ss / juce::jmax (es, 1e-20)) > 30.0, "  0% correction = input delayed by latency (SNR dB)", 10 * std::log10 (ss / juce::jmax (es, 1e-20)));
            if (rIdx == 1)
            {
                writeWav (outDir.getChildFile ("08_live_in.wav"), lx, sr);
                writeWav (outDir.getChildFile ("09_live_out.wav"), aligned, sr);
            }
        }
    }

    std::printf ("== live: low-latency engine (for recording)\n");
    {
        std::vector<SynthNote> held { { 0.05, 1.4, 60.4f, 0.0f, 0.0f, false } }; // 40 cents sharp
        const auto lx = synthPhrase (sr, held, 1.5);
        auto maxStep = [] (const std::vector<float>& v, size_t a, size_t b)
        {
            float m = 0.0f;
            for (size_t i = a + 1; i < b; ++i) m = juce::jmax (m, std::abs (v[i] - v[i - 1]));
            return m;
        };
        const float rangeHz[] = { 140.0f, 90.0f, 60.0f };
        const char* rangeName[] = { "high", "mid", "low/auto" };
        for (int rIdx = 0; rIdx < 3; ++rIdx)
        {
            LiveTuner tuner;
            tuner.prepare (sr, rangeHz[rIdx]);
            LiveTuner::Params p;
            p.scale = Scale::fromPreset (0, 0);
            p.retuneMs = 0.0f;
            p.lowLatency = true;
            std::vector<float> ly (lx.size());
            for (size_t i = 0; i < lx.size(); i += 256)
                tuner.process (lx.data() + i, ly.data() + i, (int) juce::jmin ((size_t) 256, lx.size() - i), p);
            const int lat = tuner.latencySamples (true);
            std::vector<float> aligned (ly.begin() + lat, ly.end());
            const auto pout = pitchIn (analyzeTake (aligned.data(), (int) aligned.size(), sr).analysis, 0.3, 1.2);
            std::printf ("  %s range: delay %.1f ms (high-quality engine: %.1f ms)\n", rangeName[rIdx], 1000.0 * lat / sr,
                         1000.0 * tuner.latencySamples (false) / sr);
            check (1000.0 * lat / sr < 10.0, "  delay under 10 ms", 1000.0 * lat / sr);
            check (std::abs (pout.mean - 60.0f) < 0.08f, "  output snapped to C4", pout.mean);
            check (pout.sd < 0.08f, "  output steady (sd)", pout.sd);
            const double ldb = 20.0 * std::log10 (rmsIn (aligned, sr, 0.3, 1.2) / rmsIn (lx, sr, 0.3, 1.2));
            check (std::abs (ldb) < 1.0, "  loudness unchanged (dB)", ldb);
            const float jIn = maxStep (lx, (size_t) (0.3 * sr), (size_t) (1.2 * sr));
            const float jOut = maxStep (aligned, (size_t) (0.3 * sr), (size_t) (1.2 * sr));
            check (jOut < jIn * 1.5f, "  no clicks at the period jumps (max step ratio)", jOut / jIn);

            LiveTuner bypass;
            bypass.prepare (sr, rangeHz[rIdx]);
            p.amount = 0.0f;
            std::vector<float> by (lx.size());
            for (size_t i = 0; i < lx.size(); i += 256)
                bypass.process (lx.data() + i, by.data() + i, (int) juce::jmin ((size_t) 256, lx.size() - i), p);
            double es = 0, ss = 0;
            for (int i = (int) (0.3 * sr); i < (int) (1.2 * sr); ++i)
            {
                const double d = by[(size_t) (i + lat)] - lx[(size_t) i];
                es += d * d; ss += (double) lx[(size_t) i] * lx[(size_t) i];
            }
            check (10 * std::log10 (ss / juce::jmax (es, 1e-20)) > 60.0, "  0% correction = input delayed by the reported delay (SNR dB)", 10 * std::log10 (ss / juce::jmax (es, 1e-20)));
            if (rIdx == 2)
                writeWav (outDir.getChildFile ("12_live_lowlatency_out.wav"), aligned, sr);
        }

        // stereo: both sides tuned, the stereo picture kept (no collapse to mono)
        std::vector<float> L = lx, R (lx.size());
        for (size_t i = 0; i < lx.size(); ++i) R[i] = 0.4f * lx[i] + 0.3f * lx[(i + 3000) % lx.size()];
        for (bool lowLat : { true, false })
        {
            LiveTuner tuner;
            tuner.prepare (sr, LiveTuner::autoRangeHz);
            LiveTuner::Params p;
            p.scale = Scale::fromPreset (0, 0);
            p.retuneMs = 0.0f;
            p.lowLatency = lowLat;
            std::vector<float> oL (lx.size()), oR (lx.size());
            for (size_t i = 0; i < lx.size(); i += 512)
            {
                const int len = (int) juce::jmin ((size_t) 512, lx.size() - i);
                const float* ins[] = { L.data() + i, R.data() + i };
                float* outs[] = { oL.data() + i, oR.data() + i };
                tuner.process (ins, outs, 2, len, p);
            }
            const int lat = tuner.latencySamples (lowLat);
            std::vector<float> aL (oL.begin() + lat, oL.end()), aR (oR.begin() + lat, oR.end());
            const auto pl = pitchIn (analyzeTake (aL.data(), (int) aL.size(), sr).analysis, 0.3, 1.2);
            double corr = 0, eL = 0, eR = 0;
            for (int i = (int) (0.3 * sr); i < (int) (1.2 * sr); ++i) { corr += aL[(size_t) i] * aR[(size_t) i]; eL += aL[(size_t) i] * aL[(size_t) i]; eR += aR[(size_t) i] * aR[(size_t) i]; }
            const double inCorr = [&] { double c = 0, a = 0, b = 0; for (int i = (int) (0.3 * sr); i < (int) (1.2 * sr); ++i) { c += L[(size_t) i] * R[(size_t) i]; a += L[(size_t) i] * L[(size_t) i]; b += R[(size_t) i] * R[(size_t) i]; } return c / std::sqrt (a * b); }();
            const char* label = lowLat ? "low latency" : "high quality";
            check (std::abs (pl.mean - 60.0f) < 0.08f, (std::string ("  stereo (") + label + "): left channel tuned").c_str(), pl.mean);
            check (std::abs (corr / std::sqrt (eL * eR) - inCorr) < 0.1, (std::string ("  stereo (") + label + "): L/R difference kept (correlation)").c_str(), corr / std::sqrt (eL * eR));
        }
    }

    std::printf ("== live: breath noise must not be mistaken for notes\n");
    {
        std::mt19937 rng (21);
        std::normal_distribution<float> gn (0.0f, 1.0f);
        auto resonate = [&] (std::vector<float> v, std::vector<std::pair<double, double>> fb)
        {
            for (auto [f, bw] : fb)
            {
                const double r = std::exp (-juce::MathConstants<double>::pi * bw / sr);
                const double c1 = 2.0 * r * std::cos (2.0 * juce::MathConstants<double>::pi * f / sr), c2 = -r * r;
                double z1 = 0, z2 = 0;
                for (auto& s : v) { const double o = (1.0 - r) * s + c1 * z1 + c2 * z2; z2 = z1; z1 = o; s = (float) o; }
            }
            float pk = 0; for (float s : v) pk = juce::jmax (pk, std::abs (s));
            for (auto& s : v) s *= 0.1f / pk;
            return v;
        };
        const int len = (int) (3.0 * sr);
        std::vector<float> white ((size_t) len);
        for (auto& s : white) s = gn (rng);
        const struct { const char* name; std::vector<float> sig; } breaths[] = {
            { "breath (soft noise)", resonate (white, { { 1500.0, 2500.0 } }) },
            { "breath through 'ah' mouth shape", resonate (white, { { 700.0, 130.0 }, { 1220.0, 150.0 }, { 2600.0, 200.0 } }) },
            { "breath with a whistle resonance", resonate (white, { { 900.0, 40.0 }, { 2400.0, 300.0 } }) },
        };
        for (auto& b : breaths)
            for (bool lowLat : { false, true })
            {
                LiveTuner tuner;
                tuner.prepare (sr, LiveTuner::autoRangeHz);
                LiveTuner::Params p;
                p.scale = Scale::fromPreset (0, 0);
                p.retuneMs = 140.0f;
                p.lowLatency = lowLat;
                std::vector<float> y (b.sig.size());
                for (size_t i = 0; i < b.sig.size(); i += 256)
                    tuner.process (b.sig.data() + i, y.data() + i, (int) juce::jmin ((size_t) 256, b.sig.size() - i), p);
                if (! lowLat)
                {
                    // distribution of one- vs two-period periodicity on this breath
                    PitchDetector det;
                    det.prepare (sr, LiveTuner::autoRangeHz);
                    double a1 = 0, a2 = 0; int c = 0, a2High = 0;
                    for (int s0 = 0; s0 + det.samplesNeeded() < (int) b.sig.size(); s0 += 256)
                    {
                        const auto r = det.analyze (b.sig.data() + s0);
                        if (r.aperiodicity < 0.2f && r.aperiodicity2 >= 0.0f) { a1 += r.aperiodicity; a2 += r.aperiodicity2; ++c; if (r.aperiodicity2 > 0.25f) ++a2High; }
                    }
                    if (c) std::printf ("    %s: 'pitched-looking' frames %d, mean 1-period %.3f, 2-period %.3f, 2-period > 0.25 in %.0f%%\n",
                                        b.name, c, a1 / c, a2 / c, 100.0 * a2High / c);
                    // frame-to-frame pitch wander of consecutive pitched-looking frames
                    float prevM = 0; int jc = 0; int jb[4] = {};
                    for (int s0 = 0; s0 + det.samplesNeeded() < (int) b.sig.size(); s0 += 256)
                    {
                        const auto r = det.analyze (b.sig.data() + s0);
                        const float mm = (r.aperiodicity < 0.3f && r.freqHz > 0) ? hzToMidi (r.freqHz) : 0.0f;
                        if (mm > 0 && prevM > 0) { const float d = std::abs (mm - prevM); ++jc; ++jb[d < 0.1f ? 0 : d < 0.2f ? 1 : d < 0.4f ? 2 : 3]; }
                        prevM = mm;
                    }
                    if (jc) std::printf ("      pitch wander per frame: <0.1st %.0f%%  <0.2 %.0f%%  <0.4 %.0f%%  >=0.4 %.0f%%\n",
                                         100.0 * jb[0] / jc, 100.0 * jb[1] / jc, 100.0 * jb[2] / jc, 100.0 * jb[3] / jc);
                }
                const double pct = 100.0 * tuner.voicedFrameCount.load() / juce::jmax (1, tuner.framesAnalysed.load());
                std::printf ("    %s%s: frames taken as a note %.1f%%, late grains %d\n", b.name, lowLat ? " [low latency]" : " [high quality]", pct, tuner.lateGrains.load());

                // what actually matters: sung note (needing a strong correction) -> this breath -> sung note.
                // The breath must come out the way it went in: no static, no buzz.
                auto song = synthRealVoice (sr, { { 0.05, 0.9, 60.45f, false, 0, 0 }, { 2.05, 0.9, 64.45f, false, 0, 0 } }, 3.0, 17);
                for (int i = 0; i < (int) (1.0 * sr); ++i)
                {
                    const float env = (float) std::sin (juce::MathConstants<double>::pi * i / sr);
                    song[(size_t) (0.97 * sr) + (size_t) i] += b.sig[(size_t) i] * 1.5f * env;
                }
                LiveTuner t2;
                t2.prepare (sr, LiveTuner::autoRangeHz);
                std::vector<float> o2 (song.size());
                for (size_t i = 0; i < song.size(); i += 256)
                    t2.process (song.data() + i, o2.data() + i, (int) juce::jmin ((size_t) 256, song.size() - i), p);
                const int lat = t2.latencySamples (lowLat);
                std::vector<float> al (o2.begin() + lat, o2.end());
                al.resize (song.size(), 0.0f);
                // high-frequency energy (first difference) inside the breath, out vs in
                double hi = 0, ho = 0;
                for (int i = (int) (1.1 * sr); i < (int) (1.85 * sr); ++i)
                {
                    hi += std::pow (song[(size_t) i] - song[(size_t) i - 1], 2);
                    ho += std::pow (al[(size_t) i] - al[(size_t) i - 1], 2);
                }
                const double staticDb = 10.0 * std::log10 ((ho + 1e-12) / (hi + 1e-12));
                check (std::abs (staticDb) < 1.5, (std::string ("    ") + b.name + (lowLat ? " [low latency]" : " [high quality]")
                                                   + ": breath after a corrected note unchanged (HF dB)").c_str(), staticDb);
                if (! lowLat && std::string (b.name).find ("whistle") != std::string::npos)
                {
                    writeWav (outDir.getChildFile ("32_note_breath_note_in.wav"), song, sr);
                    writeWav (outDir.getChildFile ("33_note_breath_note_hq_140ms.wav"), al, sr);
                }
            }
    }

    {
        // the same statistic on sung voices (should stay low, so the check never rejects real singing)
        for (float note : { 45.0f, 57.0f, 64.0f, 69.0f, 76.0f, 81.0f })
        {
            const auto voice = synthRealVoice (sr, { { 0.05, 1.2, note, false, 0, 2 } }, 1.3, 31);
            PitchDetector det;
            det.prepare (sr, LiveTuner::autoRangeHz);
            int c = 0, a2High = 0, noCheck = 0;
            double a2 = 0;
            for (int s0 = (int) (0.2 * sr); s0 + det.samplesNeeded() < (int) (1.1 * sr); s0 += 256)
            {
                const auto r = det.analyze (voice.data() + s0);
                if (r.aperiodicity >= 0.2f) continue;
                if (r.aperiodicity2 < 0.0f) { ++noCheck; continue; }
                a2 += r.aperiodicity2; ++c; if (r.aperiodicity2 > 0.25f) ++a2High;
            }
            std::printf ("    sung %s: frames %d, mean 2-period %.3f, 2-period > 0.25 in %.0f%%, too low to check %d\n",
                         midiToName (note).c_str(), c, c ? a2 / c : 0.0, c ? 100.0 * a2High / c : 0.0, noCheck);
        }
    }

    {
        // cost of one pitch-analysis frame (the expensive step that lands in a single callback)
        PitchDetector det;
        det.prepare (sr, LiveTuner::autoRangeHz);
        std::vector<float> buf ((size_t) det.samplesNeeded() + 1024);
        for (size_t i = 0; i < buf.size(); ++i) buf[i] = std::sin ((float) i * 0.03f) + 0.3f * std::sin ((float) i * 0.11f);
        double best = 1e9, total = 0;
        for (int r = 0; r < 400; ++r)
        {
            const auto t0 = juce::Time::getHighResolutionTicks();
            det.analyze (buf.data() + (r % 512));
            const double ms = juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - t0) * 1000.0;
            best = juce::jmin (best, ms); total += ms;
        }
        std::printf ("== pitch analysis frame: typical %.3f ms, best %.3f ms\n", total / 400.0, best);
    }
    std::printf ("== live: CPU per audio callback (worst case must fit the buffer)\n");
    {
        std::vector<RealNote> phrase { { 0.1, 1.5, 57.3f, false, 0, 1 }, { 1.8, 1.5, 64.2f, false, 2, 0 }, { 3.5, 1.4, 52.4f, false, 0, 0 } };
        auto v = synthRealVoice (sr, phrase, 5.0, 23);
        for (bool lowLat : { false, true })
            for (int bs : { 32, 64, 128, 256, 512 })
            {
                LiveTuner tuner;
                tuner.prepare (sr, LiveTuner::autoRangeHz);
                LiveTuner::Params p;
                p.scale = Scale::fromPreset (0, 0);
                p.retuneMs = 140.0f;
                p.lowLatency = lowLat;
                std::vector<float> L (v), R (v), oL (v.size()), oR (v.size());
                double worst = 0, total = 0; int calls = 0;
                for (size_t i = 0; i + (size_t) bs <= v.size(); i += (size_t) bs)
                {
                    const float* ins[] = { L.data() + i, R.data() + i };
                    float* outs[] = { oL.data() + i, oR.data() + i };
                    const auto t0 = juce::Time::getHighResolutionTicks();
                    tuner.process (ins, outs, 2, bs, p);
                    const double ms = juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - t0) * 1000.0;
                    if (i > 0) { worst = juce::jmax (worst, ms); total += ms; ++calls; }
                }
                const double budget = 1000.0 * bs / sr;
                std::printf ("  %-12s buffer %3d (%.2f ms): average %.3f ms, worst %.3f ms = %.0f%% of the buffer\n",
                             lowLat ? "low latency" : "high quality", bs, budget, total / calls, worst, 100.0 * worst / budget);
                if (bs >= 64)
                    check (worst < 0.5 * budget, "    worst callback under 50% of the buffer time", 100.0 * worst / budget);
            }
    }

    std::printf ("== live: bypass\n");
    {
        const auto v = synthRealVoice (sr, { { 0.05, 2.4, 60.4f, false, 0, 1 } }, 2.6, 13); // 40 cents sharp
        for (bool lowLat : { false, true })
        {
            const char* eng = lowLat ? "low latency" : "high quality";
            // 1) fully bypassed: you hear exactly your voice, at the same delay
            LiveTuner tuner;
            tuner.prepare (sr, LiveTuner::autoRangeHz);
            LiveTuner::Params p;
            p.scale = Scale::fromPreset (0, 0);
            p.retuneMs = 0.0f;
            p.lowLatency = lowLat;
            p.bypass = true;
            std::vector<float> y (v.size());
            for (size_t i = 0; i < v.size(); i += 256)
                tuner.process (v.data() + i, y.data() + i, (int) juce::jmin ((size_t) 256, v.size() - i), p);
            const int lat = tuner.latencySamples (lowLat);
            double e = 0, s = 0;
            for (size_t i = (size_t) (0.2 * sr); i + (size_t) lat < v.size(); ++i) { s += v[i] * v[i]; e += std::pow (y[i + (size_t) lat] - v[i], 2); }
            check (10 * std::log10 (s / juce::jmax (e, 1e-20)) > 60.0, (std::string ("  ") + eng + ": bypassed output = your voice at the same delay (SNR dB)").c_str(), 10 * std::log10 (s / juce::jmax (e, 1e-20)));
            int inPts = 0, outPts = 0;
            for (int k = 0; k < LiveTuner::historySize; ++k)
            {
                if (tuner.historyIn[(size_t) k].load() > 0.0f) ++inPts;
                if (tuner.historyOut[(size_t) k].load() > 0.0f) ++outPts;
            }
            check (inPts > 50 && outPts == 0, (std::string ("  ") + eng + ": graph gets grey (sung) points but no orange ones").c_str(), outPts);

            // 2) toggled in the middle of a held note: tuned -> bypass -> tuned, no clicks
            LiveTuner t2;
            t2.prepare (sr, LiveTuner::autoRangeHz);
            p.bypass = false;
            std::vector<float> z (v.size());
            for (size_t i = 0; i < v.size(); i += 256)
            {
                p.bypass = (i > (size_t) (0.9 * sr) && i < (size_t) (1.6 * sr));
                t2.process (v.data() + i, z.data() + i, (int) juce::jmin ((size_t) 256, v.size() - i), p);
            }
            float maxJump = 0, ref = 0;
            for (size_t i = (size_t) (0.5 * sr); i < (size_t) (2.2 * sr); ++i)
            {
                maxJump = juce::jmax (maxJump, std::abs (z[i] - z[i - 1]));
                ref = juce::jmax (ref, std::abs (v[i] - v[i - 1]));
            }
            check (maxJump < ref * 1.3f, (std::string ("  ") + eng + ": switching bypass on and off mid-note doesn't click (jump ratio)").c_str(), maxJump / ref);
            if (! lowLat) writeWav (outDir.getChildFile ("36_bypass_toggle_hq.wav"), z, sr);
        }
    }

    std::printf ("== live: host pauses processing during a breath (FL smart disable)\n");
    {
        const std::vector<RealNote> lines { { 0.1, 1.2, 57.3f, false, 0, 1 }, { 1.9, 1.3, 60.4f, false, 2, 0 } };
        const auto v = synthRealVoice (sr, lines, 3.5, 41);
        for (bool lowLat : { false, true })
            for (bool resetOnGap : { false, true })
            {
                LiveTuner tuner;
                tuner.prepare (sr, LiveTuner::autoRangeHz);
                LiveTuner::Params p;
                p.scale = Scale::fromPreset (0, 0);
                p.retuneMs = 46.0f;
                p.lowLatency = lowLat;
                std::vector<float> out;
                const size_t gapStart = (size_t) (1.45 * sr), gapEnd = (size_t) (1.75 * sr); // host stops calling us in the breath
                std::vector<float> blk (256);
                for (size_t i = 0; i + 256 <= v.size(); i += 256)
                {
                    if (i >= gapStart && i < gapEnd) continue; // no callbacks at all during the gap
                    if (i >= gapEnd && i < gapEnd + 256 && resetOnGap) tuner.resetAfterGap();
                    tuner.process (v.data() + i, blk.data(), 256, p);
                    out.insert (out.end(), blk.begin(), blk.end());
                }
                // the first sung line after the gap must not start with clicks/static
                const int lat = tuner.latencySamples (lowLat);
                const size_t resume = gapStart; // where post-gap audio starts in `out`
                double maxJump = 0, ref = 0;
                for (size_t i = resume + 1; i < juce::jmin (out.size(), resume + (size_t) lat + (size_t) (0.25 * sr)); ++i)
                    maxJump = juce::jmax (maxJump, (double) std::abs (out[i] - out[i - 1]));
                for (size_t i = (size_t) (2.2 * sr) + 1; i < (size_t) (2.6 * sr); ++i)
                    ref = juce::jmax (ref, (double) std::abs (v[i] - v[i - 1]));
                const std::string name = std::string (lowLat ? "low latency" : "high quality") + (resetOnGap ? ", with gap reset" : ", no gap handling");
                std::printf ("  %s: biggest sample jump after resuming %.4f (normal singing: %.4f)\n", name.c_str(), maxJump, ref);
                if (resetOnGap)
                    check (maxJump < ref * 1.5, ("  " + name + ": clean restart after the gap").c_str(), maxJump / ref);
                if (! lowLat)
                    writeWav (outDir.getChildFile (resetOnGap ? "35_gap_reset_hq.wav" : "34_gap_no_reset_hq.wav"), out, sr);
            }
    }

    std::printf ("== live: a song with low AND high notes\n");
    {
        // E2 and A2 (low male voice) then E4 and A4, all sung 30 cents sharp
        const std::vector<SynthNote> wide { { 0.05, 0.55, 40.3f, 0.0f, 0.0f, false }, { 0.70, 0.55, 45.3f, 0.0f, 0.0f, false },
                                            { 1.35, 0.55, 64.3f, 0.0f, 0.0f, false }, { 2.00, 0.55, 69.3f, 0.0f, 0.0f, false } };
        const auto wx = synthPhrase (sr, wide, 2.7);
        auto runLive = [&] (float lowestHz, LiveTuner& tuner, bool lowLat)
        {
            tuner.prepare (sr, lowestHz);
            LiveTuner::Params p;
            p.scale = Scale::fromPreset (0, 0);
            p.retuneMs = 0.0f;
            p.lowLatency = lowLat;
            std::vector<float> y (wx.size());
            for (size_t i = 0; i < wx.size(); i += 512)
                tuner.process (wx.data() + i, y.data() + i, (int) juce::jmin ((size_t) 512, wx.size() - i), p);
            return std::vector<float> (y.begin() + tuner.latencySamples (lowLat), y.end());
        };
        const float targets[] = { 40.0f, 45.0f, 64.0f, 69.0f };
        const struct { const char* name; float hz; bool expectAllTuned; bool lowLat; } cases[] = {
            { "Mid", 90.0f, false, false }, { "Auto", LiveTuner::autoRangeHz, true, false },
            { "Auto + recording engine", LiveTuner::autoRangeHz, true, true } };
        for (auto& cs : cases)
        {
            LiveTuner tuner;
            const auto out = runLive (cs.hz, tuner, cs.lowLat);
            const auto ra = analyzeTake (out.data(), (int) out.size(), sr);
            int tuned = 0;
            std::printf ("  %s (%.0f ms):", cs.name, 1000.0 * tuner.latencySamples (cs.lowLat) / sr);
            for (int k = 0; k < 4; ++k)
            {
                const auto ps = pitchIn (ra.analysis, wide[(size_t) k].start + 0.15, wide[(size_t) k].start + 0.45);
                std::printf ("  %s %+.0fc", midiToName (targets[k]).c_str(), (ps.mean - targets[k]) * 100.0f);
                if (std::abs (ps.mean - targets[k]) < 0.08f) ++tuned;
            }
            std::printf ("\n");
            if (cs.expectAllTuned)
                check (tuned == 4, "  Auto range tunes the low and the high notes (count)", tuned);
            else
                check (tuner.notesBelowRange.load() > 0, "  Mid range reports notes below its range", tuner.notesBelowRange.load());
        }
    }

    std::printf ("== partial re-render matches a full render\n");
    {
        Engine eng;
        eng.loadTakeBlocking (x, sr, 0);
        eng.renderBlocking();
        auto en = eng.getNotes();
        en[(size_t) iC].pitchOffset = 3.0f;
        en[(size_t) iC].modScale = 0.0f;
        eng.setNotes (en);
        eng.renderBlocking();
        const auto renderedRange = eng.getLastRenderedRange();
        check (renderedRange.getLength() < (int) x.size(), "edit re-rendered only part of the take (s)", renderedRange.getLength() / sr);
        const auto partial = eng.getRenderedCopy()[0];
        std::vector<float> full;
        renderTake (x.data(), *eng.getAnalysis(), en, full);
        auto snr = [] (const std::vector<float>& ref, const std::vector<float>& got, size_t from, size_t to)
        {
            double e = 0, s = 0;
            for (size_t i = from; i < to; ++i) { s += ref[i] * ref[i]; e += (ref[i] - got[i]) * (ref[i] - got[i]); }
            return 10 * std::log10 (s / juce::jmax (e, 1e-20));
        };
        check (snr (full, partial, 0, full.size()) > 90.0, "partial result identical to full render (SNR dB)", snr (full, partial, 0, full.size()));

        // a second edit elsewhere, then revert the first: still identical
        en[(size_t) iG].pitchOffset = -2.0f;
        eng.setNotes (en);
        eng.renderBlocking();
        en[(size_t) iC].pitchOffset = 0.0f;
        en[(size_t) iC].modScale = 1.0f;
        eng.setNotes (en);
        eng.renderBlocking();
        renderTake (x.data(), *eng.getAnalysis(), en, full);
        const auto p2 = eng.getRenderedCopy()[0];
        check (snr (full, p2, 0, full.size()) > 90.0, "after several partial edits (SNR dB)", snr (full, p2, 0, full.size()));
        const size_t a0 = (size_t) (0.12 * sr), a1 = (size_t) (0.65 * sr);
        check (snr (x, p2, a0, a1) > 60.0, "untouched A3 unchanged (SNR dB)", snr (x, p2, a0, a1));
        const size_t c0s = (size_t) (0.85 * sr), c1s = (size_t) (1.25 * sr);
        check (snr (x, p2, c0s, c1s) > 40.0, "reverted C4 back to original (SNR dB)", snr (x, p2, c0s, c1s));
    }

    std::printf ("== note length edits stay clean\n");
    {
        // sung legato on one breath: with no pause after an edit, the new grains stay out of step with the old ones
        const std::vector<RealNote> rn { { 0.15, 0.8, 57.0f, false, 0, 1 }, { 0.95, 0.7, 60.0f, true, 1, 1 }, { 1.65, 0.8, 62.0f, true, 1, 1 },
                                         { 2.45, 0.8, 59.0f, true, 1, 1 }, { 3.25, 0.7, 57.0f, true, 1, 1 } };
        const auto rv = synthRealVoice (sr, rn, 4.2, 77);
        Engine eng;
        eng.loadTakeBlocking (rv, sr, 0);
        eng.renderBlocking();
        auto base = eng.getNotes();
        for (auto& n : base) { n.selected = false; n.pitchOffset += 0.37f; } // every later note is pitch-shifted, as after Correct Pitch
        eng.setNotes (base);
        eng.renderBlocking();
        check (base.size() >= 4, "test voice has several notes", (double) base.size());
        struct C { const char* name; bool left; double frac; };
        for (const C& c : { C { "end +50%", false, 0.5 }, C { "end -40%", false, -0.4 }, C { "start +50%", true, -0.5 }, C { "start -40%", true, 0.4 } })
            for (int i = 1; i < 3 && i < (int) base.size(); ++i)
            {
                const double L = base[(size_t) i].outEnd - base[(size_t) i].outStart;
                const auto r = stretchCase (eng, rv, sr, base, i, c.left, c.frac * L);
                const juce::String name = juce::String (c.name) + " note " + juce::String (i) + ": ";
                check (r.seamDb < -60.0, (name + "audio after the re-rendered part matches a full render (dB)").toRawUTF8(), r.seamDb);
                check (r.seamJump < 6.0, (name + "no jump where the render joins (x typical step)").toRawUTF8(), r.seamJump);
                check (r.clicksOut <= r.clicksIn + 1, (name + "no new clicks").toRawUTF8(), (double) r.clicksOut);
            }

        // pulling the pitch line changes the sound there, and only there
        {
            auto e = base;
            auto& n = e[1];
            const int mid = (n.startFrame + n.endFrame) / 2;
            const auto& ra = *eng.getAnalysis();
            pullPitchLine (n, base[1], (double) mid, 15.0, -3.0f);
            eng.setNotes (e);
            eng.renderBlocking();
            const auto partial = eng.getRenderedCopy()[0];
            std::vector<float> full;
            renderTake (rv.data(), ra, e, full);
            double de = 0, se = 0;
            for (size_t i = 0; i < full.size(); ++i) { se += full[i] * full[i]; de += std::pow (full[i] - partial[i], 2); }
            check (10 * std::log10 (se / juce::jmax (de, 1e-20)) > 90.0, "pulled line: partial render matches a full render (SNR dB)", 10 * std::log10 (se / juce::jmax (de, 1e-20)));
            const auto oa = analyzeTake (partial.data(), (int) partial.size(), sr).analysis;
            const float gotMid = oa.midi[(size_t) mid] - ra.midi[(size_t) mid];
            check (std::abs (gotMid - (base[1].pitchOffset - 3.0f)) < 0.3f, "pulled line: the output pitch moved there (semitones)", gotMid);
            const int away = mid + 30; // about 170 ms later, outside the pulled area
            const float gotAway = oa.midi[(size_t) away] - ra.midi[(size_t) away];
            check (std::abs (gotAway - base[1].pitchOffset) < 0.2f, "pulled line: the rest of the note did not (semitones)", gotAway);
            check (countClicks (partial, sr, 0.0, partial.size() / sr) <= countClicks (rv, sr, 0.0, rv.size() / sr) + 1, "pulled line: no new clicks", (double) countClicks (partial, sr, 0.0, partial.size() / sr));

            auto s = e;
            splitNote (s, 1, mid, ra);
            check (s[1].bend.size() + s[2].bend.size() == n.bend.size() && s[2].bend.front() == n.bend[(size_t) (mid - n.startFrame)], "pulled line survives a split", (double) s[2].bend.size());
            auto merged = s;
            mergeWithNext (merged, 1, ra);
            check (merged[1].bend == n.bend, "  and a merge", (double) merged[1].bend.size());

            Engine eng2;
            juce::MemoryOutputStream mos;
            eng.saveState().writeToStream (mos);
            eng2.loadState (juce::ValueTree::readFromData (mos.getData(), mos.getDataSize()));
            check (eng2.getNotes()[1].bend == n.bend, "pulled line is saved with the project", (double) eng2.getNotes()[1].bend.size());
            eng.setNotes (base);
            eng.renderBlocking();
        }

        // cutting two joined notes apart: real silence between them, and they stop following each other
        {
            const auto& ra = *eng.getAnalysis();
            int left = -1;
            for (int i = 0; i + 1 < (int) base.size(); ++i)
                if (canCutBetween (base[(size_t) i], base[(size_t) i + 1], ra.hop)) { left = i; break; }
            check (left >= 0, "test voice has joined notes", (double) left);
            if (left >= 0)
            {
                auto e = base;
                check (cutBetweenNotes (e, left, ra), "two joined notes can be cut apart", (double) left);
                const double gapS = e[(size_t) left].outEnd, gapE = e[(size_t) left + 1].outStart;
                check (e[(size_t) left + 1].outStart == base[(size_t) left + 1].outStart && gapE - gapS > 0.04 * sr, "the cut opens a gap without moving the next note (ms)", (gapE - gapS) / sr * 1000.0);
                check (isCutApart (e[(size_t) left], e[(size_t) left + 1], ra.hop), "the gap counts as a cut", 1.0);

                eng.setNotes (e);
                eng.renderBlocking();
                const auto cut = eng.getRenderedCopy()[0];
                const double loud = rmsIn (rv, sr, gapS / sr - 0.25, gapS / sr - 0.03);
                const double inGap = rmsIn (cut, sr, (gapS + 0.012 * sr) / sr, (gapE - 0.012 * sr) / sr);
                check (inGap < loud * 0.003, "the gap is silent (dB below the voice)", 20 * std::log10 (inGap / loud + 1e-9));
                // the sound next to the cut, against the same moment of the original
                const double srcEnd = e[(size_t) left].inEnd (ra.hop) / sr, srcStart = e[(size_t) left + 1].inStart (ra.hop) / sr;
                const double before = rmsIn (cut, sr, gapS / sr - 0.025, gapS / sr - 0.005), beforeSrc = rmsIn (rv, sr, srcEnd - 0.025, srcEnd - 0.005);
                const double afterGap = rmsIn (cut, sr, gapE / sr + 0.008, gapE / sr + 0.03), afterSrc = rmsIn (rv, sr, srcStart + 0.008, srcStart + 0.03);
                std::printf ("    next to the cut: before %.1f dB (original %.1f), after %.1f dB (original %.1f), voice %.1f dB\n", 20 * std::log10 (before), 20 * std::log10 (beforeSrc), 20 * std::log10 (afterGap), 20 * std::log10 (afterSrc), 20 * std::log10 (loud));
                check (std::abs (20 * std::log10 (before / beforeSrc)) < 2.5, "the note before the cut keeps its level up to the cut (dB)", 20 * std::log10 (before / beforeSrc));
                check (std::abs (20 * std::log10 (afterGap / afterSrc)) < 2.5, "the note after the cut comes in at its own level (dB)", 20 * std::log10 (afterGap / afterSrc));
                check (countClicks (cut, sr, gapS / sr - 0.05, gapE / sr + 0.05) == 0, "no clicks at the cut", (double) countClicks (cut, sr, gapS / sr - 0.05, gapE / sr + 0.05));
                std::vector<float> full;
                renderTake (rv.data(), ra, e, full);
                double de = 0, se = 0;
                for (size_t i = 0; i < full.size(); ++i) { se += full[i] * full[i]; de += std::pow (full[i] - cut[i], 2); }
                check (10 * std::log10 (se / juce::jmax (de, 1e-20)) > 90.0, "cut: partial render matches a full render (SNR dB)", 10 * std::log10 (se / juce::jmax (de, 1e-20)));

                // once apart, moving one leaves the other alone
                auto moved = e;
                for (auto& n : moved) n.selected = false;
                moved[(size_t) left + 1].selected = true;
                const auto init = moved;
                moveNotesInTime (moved, init, 0.05 * sr, ra);
                check (moved[(size_t) left].outEnd == e[(size_t) left].outEnd, "after a cut, moving the next note does not drag this one", moved[(size_t) left].outEnd - e[(size_t) left].outEnd);
                auto stretched = e;
                stretchNoteEdge (stretched, e, left, false, -0.03 * sr, ra);
                check (stretched[(size_t) left + 1].outStart == e[(size_t) left + 1].outStart, "  and dragging this note's end does not drag the next", stretched[(size_t) left + 1].outStart - e[(size_t) left + 1].outStart);

                // from the editor: right-click menu, and a Split-tool click right on the join
                eng.setNotes (base);
                eng.renderBlocking();
                EditorState es2;
                NoteEditor ed2 (eng, es2);
                ed2.setSize (1200, 560);
                ed2.zoomToFit();
                ed2.runEditMenuChoice (10, left, 0.0);
                check (isCutApart (ed2.getNotes()[(size_t) left], ed2.getNotes()[(size_t) left + 1], ra.hop), "right-click: cut from next note", 1.0);
                ed2.undo();
                ed2.refreshFromEngine();
                check (canCutBetween (ed2.getNotes()[(size_t) left], ed2.getNotes()[(size_t) left + 1], ra.hop), "  and it undoes", 1.0);

                es2.tool = Tool::split;
                auto src2 = juce::Desktop::getInstance().getMainMouseSource();
                auto m2 = [&] (juce::Point<float> p)
                { return juce::MouseEvent (src2, p, juce::ModifierKeys (juce::ModifierKeys::leftButtonModifier), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, &ed2, &ed2, juce::Time::getCurrentTime(), p, juce::Time::getCurrentTime(), 1, false); };
                const float joinX = 56.0f + (float) ((base[(size_t) left].outEnd - ed2.getViewStart()) / ed2.getSamplesPerPixel());
                float joinY = -1.0f;
                for (float y = 30.0f; y < 530.0f && joinY < 0.0f; y += 1.0f)
                {
                    ed2.mouseMove (m2 ({ joinX - 3.0f, y }));
                    if (ed2.getMouseCursor() == juce::MouseCursor (juce::MouseCursor::IBeamCursor)) joinY = y + 3.0f;
                }
                check (joinY > 0.0f, "Split tool finds the join between the notes", joinY);
                ed2.mouseDown (m2 ({ joinX - 2.0f, joinY }));
                ed2.mouseUp (m2 ({ joinX - 2.0f, joinY }));
                check (ed2.getNotes().size() == base.size() && isCutApart (ed2.getNotes()[(size_t) left], ed2.getNotes()[(size_t) left + 1], ra.hop), "Split tool: clicking the join cuts instead of splitting", (double) ed2.getNotes().size());
                eng.setNotes (base);
                eng.renderBlocking();
            }
        }

        // a stretched breath must stay noise: no pattern from re-using the same scrap of noise
        auto noisy = synthRealVoice (sr, { { 0.15, 0.7, 57.0f, false, 0, 1 }, { 1.5, 0.7, 60.0f, false, 1, 2 } }, 2.6, 5);
        juce::Random rng (99);
        const int ns0 = (int) (0.92 * sr), ns1 = (int) (1.42 * sr);
        for (int i = ns0; i < ns1; ++i) noisy[(size_t) i] += 0.08f * (rng.nextFloat() * 2.0f - 1.0f);
        const auto nr = analyzeTake (noisy.data(), (int) noisy.size(), sr);
        auto ne = nr.notes;
        check (ne.size() == 2, "breath test: two notes around the noise", (double) ne.size());
        if (ne.size() == 2)
        {
            const auto init = ne;
            stretchNoteEdge (ne, init, 0, false, -0.5 * (init[0].outEnd - init[0].outStart), nr.analysis);
            std::vector<float> y;
            renderTake (noisy.data(), nr.analysis, ne, y);
            TimeMap tm;
            tm.build (ne, nr.analysis.hop, nr.analysis.numSamples);
            const int o0 = (int) tm.toOutput (ns0 + 2000.0), o1 = (int) tm.toOutput (ns1 - 2000.0);
            double zero = 0, peak = 0;
            for (int i = o0; i < o1; ++i) zero += y[(size_t) i] * y[(size_t) i];
            for (int lag = 90; lag < 1200; ++lag)
            {
                double c = 0;
                for (int i = o0; i + lag < o1; ++i) c += y[(size_t) i] * y[(size_t) (i + lag)];
                peak = juce::jmax (peak, std::abs (c));
            }
            check (o1 - o0 > 8000 && peak / zero < 0.12, "stretched breath has no repeating pattern (autocorrelation peak)", peak / zero);
        }
    }

    std::printf ("== stereo take\n");
    {
        std::vector<std::vector<float>> st (2, x);
        for (size_t i = 0; i < x.size(); ++i) st[1][i] = 0.5f * x[i] + 0.02f * x[(i + 37) % x.size()];
        Engine eng;
        eng.loadTakeBlocking (st, sr, 0);
        auto en = eng.getNotes();
        en[(size_t) iC].pitchOffset = 4.0f;
        eng.setNotes (en);
        eng.renderBlocking();
        const auto out = eng.getRenderedCopy();
        check (out.size() == 2 && eng.getTakeChannels() == 2, "take and render are stereo", (double) out.size());
        const auto pl = pitchIn (analyzeTake (out[0].data(), (int) out[0].size(), sr).analysis, 0.9, 1.2);
        const auto pr = pitchIn (analyzeTake (out[1].data(), (int) out[1].size(), sr).analysis, 0.9, 1.2);
        check (std::abs (pl.mean - 64.3f) < 0.12f && std::abs (pr.mean - 64.3f) < 0.12f, "both channels shifted +4", pr.mean);
        const double bal = rmsIn (out[1], sr, 0.9, 1.2) / rmsIn (out[0], sr, 0.9, 1.2);
        check (std::abs (bal - rmsIn (st[1], sr, 0.9, 1.2) / rmsIn (st[0], sr, 0.9, 1.2)) < 0.03, "stereo balance preserved (R/L)", bal);
        std::vector<float> L (1024, 0.0f), R (1024, 0.0f);
        float* outs[] = { L.data(), R.data() };
        eng.readPlayback ((juce::int64) sr, sr, outs, 2, 1024);
        check (L[10] == out[0][(size_t) sr + 10] && R[10] == out[1][(size_t) sr + 10], "playback is stereo", R[10]);
    }

    std::printf ("== transfer more parts later (merge keeps edits)\n");
    {
        Engine eng;
        const juce::int64 t0 = (juce::int64) (2.0 * sr);
        eng.loadTakeBlocking (x, sr, t0);
        auto en = eng.getNotes();
        en[(size_t) iC].pitchOffset = 2.0f;
        en[(size_t) iA].modScale = 0.0f;
        eng.setNotes (en);
        eng.renderBlocking();

        auto transfer = [&] (const std::vector<float>& audio, juce::int64 at)
        {
            eng.armTransfer (sr, 1);
            for (size_t i = 0; i < audio.size(); i += 512)
            {
                const float* chans[] = { audio.data() + i };
                eng.captureBlock (at + (juce::int64) i, chans, 1, (int) juce::jmin ((size_t) 512, audio.size() - i));
            }
            eng.transportStopped();
            return eng.waitUntilIdle (30000);
        };
        // a new phrase after the existing take (with a gap): G3 then B3
        const std::vector<SynthNote> later { { 0.05, 0.6, 55.0f, 0.0f, 0.0f, false }, { 0.70, 0.5, 59.0f, 0.0f, 0.0f, false } };
        const auto y = synthPhrase (sr, later, 1.3);
        const juce::int64 c0 = t0 + (juce::int64) (3.6 * sr);
        check (transfer (y, c0), "second transfer analysed", 1.0);
        auto merged = eng.getNotes();
        auto ma = eng.getAnalysis();
        check (eng.getTakeStart() == t0, "take start unchanged", (double) eng.getTakeStart());
        check (eng.getTakeLength() >= (int) (c0 - t0) + (int) y.size() - 1, "take extended to cover the new part (s)", eng.getTakeLength() / sr);
        int keptC = -1, keptA = -1, newG = -1, newB = -1;
        for (int i = 0; i < (int) merged.size(); ++i)
        {
            const double mid = 0.5 * (merged[(size_t) i].outStart + merged[(size_t) i].outEnd) / sr;
            if (std::abs (mid - 1.05) < 0.2) keptC = i;
            if (std::abs (mid - 0.40) < 0.2) keptA = i;
            if (std::abs (mid - 3.95) < 0.2) newG = i;
            if (std::abs (mid - 4.55) < 0.2) newB = i;
        }
        check (keptC >= 0 && std::abs (merged[(size_t) keptC].pitchOffset - 2.0f) < 1e-4f, "edit on old C4 kept", keptC >= 0 ? merged[(size_t) keptC].pitchOffset : -99);
        check (keptA >= 0 && merged[(size_t) keptA].modScale == 0.0f, "flattened vibrato on old A3 kept", keptA);
        check (newG >= 0 && std::abs (merged[(size_t) newG].origCenter - 55.0f) < 0.15f, "new G3 detected", newG >= 0 ? merged[(size_t) newG].origCenter : 0);
        check (newB >= 0 && std::abs (merged[(size_t) newB].origCenter - 59.0f) < 0.15f, "new B3 detected", newB >= 0 ? merged[(size_t) newB].origCenter : 0);

        // and a part BEFORE the take: the take grows backwards, frames stay aligned
        const juce::int64 c1 = t0 - (juce::int64) (1.5 * sr) + 77;
        check (transfer (y, c1), "third transfer (before the take) analysed", 1.0);
        const auto t2 = eng.getTakeStart();
        check (t2 <= c1 && (t0 - t2) % ma->hop == 0, "take start moved earlier, hop aligned", (double) (t0 - t2));
        merged = eng.getNotes();
        keptC = -1;
        for (int i = 0; i < (int) merged.size(); ++i)
        {
            const double mid = (0.5 * (merged[(size_t) i].outStart + merged[(size_t) i].outEnd) + (double) (t2 - t0)) / sr;
            if (std::abs (mid - 1.05) < 0.2) keptC = i;
        }
        check (keptC >= 0 && std::abs (merged[(size_t) keptC].pitchOffset - 2.0f) < 1e-4f, "edit still kept after growing backwards", keptC);
        eng.renderBlocking();
        const auto rendered = eng.getRenderedCopy()[0];
        const auto pc = pitchIn (analyzeTake (rendered.data(), (int) rendered.size(), sr).analysis,
                                 0.9 + (double) (t0 - t2) / sr, 1.2 + (double) (t0 - t2) / sr);
        check (std::abs (pc.mean - 62.3f) < 0.12f, "edited C4 still sounds +2 after merges", pc.mean);
    }

    std::printf ("== long transfer (no 10-minute cap: chunked capture)\n");
    {
        Engine eng;
        eng.armTransfer (sr, 2);
        std::vector<float> blockL (512), blockR (512);
        const int seconds = 40; // more than one 23.8 s capture chunk
        juce::int64 written = 0;
        for (int b = 0; b < (int) (seconds * sr / 512); ++b)
        {
            for (int i = 0; i < 512; ++i)
            {
                blockL[(size_t) i] = 0.1f * std::sin ((float) (written + i) * 0.05f);
                blockR[(size_t) i] = -blockL[(size_t) i];
            }
            const float* ch[] = { blockL.data(), blockR.data() };
            eng.captureBlock (1000 + written, ch, 2, 512);
            written += 512;
            if (b % 86 == 0) juce::Thread::sleep (35); // roughly real-time pacing for the chunk allocator
        }
        check (std::abs (eng.getCapturedSeconds() - seconds) < 0.05, "captured length (s)", eng.getCapturedSeconds());
        eng.disarmTransfer();
        check (eng.waitUntilIdle (60000), "long take analysed", 1.0);
        check (eng.getTakeChannels() == 2 && std::abs (eng.getTakeLength() / sr - seconds) < 0.05, "40 s stereo take installed (s)", eng.getTakeLength() / sr);
    }

    std::printf ("== drag & drop import + automatic line-up with the song\n");
    {
        std::vector<RealNote> phrase;
        for (int i = 0; i < 10; ++i)
            phrase.push_back ({ 0.3 + i * 1.6, 1.2, (float) (52 + (i * 5) % 12) + 0.2f, false, i % 3, (i + 1) % 3 });
        const auto vocal = synthRealVoice (sr, phrase, 16.5, 77);

        // the aligner on its own
        {
            const int s0 = (int) (7.3 * sr), m = (int) (4.0 * sr);
            const auto r = findChunkInTake (vocal.data(), (int) vocal.size(), vocal.data() + s0, m);
            check (r.offset == s0 && r.confidence > 0.99f, "finds a 4 s excerpt at the exact sample", (double) (r.offset - s0));
            std::vector<float> early ((size_t) m, 0.0f);
            std::copy (vocal.begin(), vocal.begin() + (m - (int) sr), early.begin() + (int) sr); // listening began 1 s before the clip
            const auto r2 = findChunkInTake (vocal.data(), (int) vocal.size(), early.data(), m);
            check (r2.offset == -(long long) sr && r2.confidence > 0.7f, "finds a clip that starts after listening began", (double) (r2.offset + (long long) sr));
            const auto other = synthRealVoice (sr, { { 0.2, 3.5, 47.0f, false, 2, 1 } }, 4.0, 5);
            const auto r3 = findChunkInTake (vocal.data(), (int) vocal.size(), other.data(), m);
            check (r3.confidence < 0.6f, "rejects audio that is not in the file (confidence)", r3.confidence);
        }

        // end to end through the engine, for a 44.1 kHz and a 48 kHz project
        const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("noteforge_import_test.wav");
        writeWav (tmp, vocal, sr);
        for (double hostRate : { 44100.0, 48000.0 })
        {
            Engine eng;
            eng.importAudioFile (tmp);
            juce::Thread::sleep (50);
            check (eng.waitUntilIdle (60000) && eng.hasTake(), "  dropped file analysed", eng.hasTake());
            check (! eng.isSynced(), "  not lined up before the song has played", eng.isSynced());

            // the host plays the song; the clip sits at 12.5 s on the timeline. Playback starts at 11.0 s.
            const double clipAt = 12.5;
            std::vector<float> songAudio = vocal;
            if (hostRate != sr)
            {
                juce::LagrangeInterpolator li;
                std::vector<float> src = vocal; src.resize (vocal.size() + 64, 0.0f);
                const int skip = (int) std::lround (juce::LagrangeInterpolator::getBaseLatency() * hostRate / sr);
                songAudio.assign ((size_t) (vocal.size() * hostRate / sr) - 8 + (size_t) skip, 0.0f);
                li.process (sr / hostRate, src.data(), songAudio.data(), (int) songAudio.size());
                songAudio.erase (songAudio.begin(), songAudio.begin() + skip);
            }
            const auto clipHost = (juce::int64) std::llround (clipAt * hostRate);
            juce::int64 pos = (juce::int64) (11.0 * hostRate);
            std::vector<float> block (256);
            for (int b = 0; b < 4000 && ! eng.isSynced(); ++b)
            {
                for (int i = 0; i < 256; ++i)
                {
                    const auto k = pos + i - clipHost;
                    block[(size_t) i] = (k >= 0 && k < (juce::int64) songAudio.size()) ? songAudio[(size_t) k] : 0.0f;
                }
                const float* ch[] = { block.data() };
                eng.feedSync (pos, hostRate, ch, 1, 256);
                pos += 256;
                if (b % 64 == 0) juce::Thread::sleep (5);
            }
            for (int w = 0; w < 300 && ! eng.isSynced(); ++w) juce::Thread::sleep (20);
            const double expectStart = clipAt * sr;
            check (eng.isSynced() && std::abs ((double) eng.getTakeStart() - expectStart) <= 1.0,
                   ("  lined up automatically at 12.5 s (" + juce::String (hostRate / 1000.0, 1) + " kHz project), error in samples").toRawUTF8(),
                   (double) eng.getTakeStart() - expectStart);
            std::printf ("    status: %s\n", eng.getStatusText().toRawUTF8());

            // edited playback now lands exactly on the clip
            auto en = eng.getNotes();
            for (auto& n : en) n.pitchOffset = 2.0f;
            eng.setNotes (en);
            eng.renderBlocking();
            const auto rendered = eng.getRenderedCopy()[0];
            std::vector<float> out (1024, 0.123f);
            float* outs[] = { out.data() };
            const auto at = clipHost + (juce::int64) std::llround (5.0 * hostRate);
            eng.readPlayback (at, hostRate, outs, 1, 1024);
            const double p = (double) at * sr / hostRate - (double) eng.getTakeStart();
            const int k = (int) p;
            const double ref = rendered[(size_t) k] + (rendered[(size_t) k + 1] - rendered[(size_t) k]) * (p - k);
            check (std::abs (out[0] - ref) < 0.01, "  edited audio replaces the clip at the right spot", out[0] - ref);
        }
        tmp.deleteFile();

        // a short, quiet clip followed by silence (the 4 s listen window is mostly silence)
        {
            const int len = (int) (1.6 * sr), s0 = (int) (7.3 * sr);
            std::vector<float> clip (vocal.begin() + s0, vocal.begin() + s0 + len);
            const int win = (int) (0.05 * sr);
            double loud = 0, all = 0;
            for (int s = 0; s + win <= len; s += win)
            {
                double e = 0;
                for (int i = s; i < s + win; ++i) e += (double) clip[(size_t) i] * clip[(size_t) i];
                loud = std::max (loud, e / win);
                all += e;
            }
            const float g = (float) (0.004 / std::sqrt (loud)); // loudest 50 ms at RMS 0.004: quiet, but clearly there
            for (auto& v : clip) v *= g;
            const double avg4 = std::sqrt (all * g * g / (4.0 * sr));
            check (avg4 < 0.0015, "  short clip averages below the old 'nothing playing' level", avg4);

            const auto shortFile = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("noteforge_short_test.wav");
            writeWav (shortFile, clip, sr);
            Engine eng;
            eng.importAudioFile (shortFile);
            juce::Thread::sleep (50);
            check (eng.waitUntilIdle (60000) && eng.hasTake(), "  short clip analysed", eng.hasTake());
            const auto clipHost = (juce::int64) (2.0 * sr);
            juce::int64 pos = clipHost; // playback starts right where the clip starts
            std::vector<float> block (256);
            for (int b = 0; b < 2000 && ! eng.isSynced(); ++b)
            {
                for (int i = 0; i < 256; ++i)
                {
                    const auto k = pos + i - clipHost;
                    block[(size_t) i] = (k >= 0 && k < len) ? clip[(size_t) k] : 0.0f;
                }
                const float* ch[] = { block.data() };
                eng.feedSync (pos, sr, ch, 1, 256);
                pos += 256;
                if (b % 64 == 0) juce::Thread::sleep (5);
            }
            for (int w = 0; w < 300 && ! eng.isSynced(); ++w) juce::Thread::sleep (20);
            check (eng.isSynced() && std::abs ((double) (eng.getTakeStart() - clipHost)) <= 1.0,
                   "  short quiet clip lines up on its own, error in samples", (double) (eng.getTakeStart() - clipHost));

            // FL loops a song that is only this clip: playback jumps back every 1.85 s, before 4 s are heard
            for (auto& v : clip) v *= 50.0f; // normal level
            writeWav (shortFile, clip, sr);
            Engine looped;
            looped.importAudioFile (shortFile);
            juce::Thread::sleep (50);
            looped.waitUntilIdle (60000);
            const auto loopLen = (juce::int64) (1.85 * sr);
            juce::int64 t = 0;
            for (int b = 0; b < 2000 && ! looped.isSynced(); ++b)
            {
                if (t + 256 > loopLen) t = 0; // the song loops back to its start
                for (int i = 0; i < 256; ++i)
                    block[(size_t) i] = (t + i < len) ? clip[(size_t) (t + i)] : 0.0f;
                const float* ch[] = { block.data() };
                looped.feedSync (t, sr, ch, 1, 256);
                t += 256;
                if (b % 64 == 0) juce::Thread::sleep (5);
            }
            for (int w = 0; w < 300 && ! looped.isSynced(); ++w) juce::Thread::sleep (20);
            check (looped.isSynced() && std::abs ((double) looped.getTakeStart()) <= 1.0,
                   "  clip in a song FL keeps looping lines up, error in samples", (double) looped.getTakeStart());
            std::fflush (stdout);
            shortFile.deleteFile();
        }
    }

    std::printf ("== engine state round-trip\n");
    {
        Engine eng;
        eng.loadTakeBlocking (x, sr, 44100 * 4);
        auto en = eng.getNotes();
        en[(size_t) iC].pitchOffset = 2.0f;
        en[(size_t) iA].modScale = 0.3f;
        eng.setNotes (en);
        eng.renderBlocking();
        const auto r1 = eng.getRenderedCopy()[0];
        const auto state = eng.saveState();
        juce::MemoryOutputStream mos;
        state.writeToStream (mos);
        std::printf ("  saved state: %d KB\n", (int) (mos.getDataSize() / 1024));

        Engine eng2;
        eng2.loadState (juce::ValueTree::readFromData (mos.getData(), mos.getDataSize()));
        eng2.renderBlocking();
        const auto r2 = eng2.getRenderedCopy()[0];
        const auto n2 = eng2.getNotes();
        check (n2.size() == en.size(), "notes restored", (double) n2.size());
        check (std::abs (n2[(size_t) iC].pitchOffset - 2.0f) < 1e-5f && std::abs (n2[(size_t) iA].modScale - 0.3f) < 1e-5f, "edits restored", n2[(size_t) iC].pitchOffset);
        check (eng2.getTakeStart() == 44100 * 4, "timeline position restored", (double) eng2.getTakeStart());
        double e = 0, s = 0;
        for (size_t i = 0; i < juce::jmin (r1.size(), r2.size()); ++i) { s += r1[i] * r1[i]; e += (r1[i] - r2[i]) * (r1[i] - r2[i]); }
        check (r1.size() == r2.size() && 10 * std::log10 (s / juce::jmax (e, 1e-20)) > 40.0, "re-render after reload matches (SNR dB)", 10 * std::log10 (s / juce::jmax (e, 1e-20)));

        std::vector<float> play (1024, 0.123f);
        float* outs[] = { play.data() };
        eng2.readPlayback (44100 * 4 + (juce::int64) (1.0 * sr), sr, outs, 1, 1024);
        check (std::abs (play[0] - r2[(size_t) sr]) < 1e-6f, "playback reads rendered take at timeline position", play[0]);
        std::fill (play.begin(), play.end(), 0.123f);
        eng2.readPlayback (0, sr, outs, 1, 1024);
        check (play[0] == 0.123f, "playback outside take leaves input untouched", play[0]);

        // project at 48 kHz playing a 44.1 kHz take: same timeline second, resampled
        std::fill (play.begin(), play.end(), 0.0f);
        const double hostRate = 48000.0;
        const auto hostPos = (juce::int64) std::llround ((4.0 + 1.0) * hostRate);
        eng2.readPlayback (hostPos, hostRate, outs, 1, 1024);
        double err = 0;
        for (int i = 0; i < 1024; ++i)
        {
            const double p = (double) (hostPos + i) * sr / hostRate - 44100.0 * 4;
            const int k = (int) p;
            const double ref = r2[(size_t) k] + (r2[(size_t) k + 1] - r2[(size_t) k]) * (p - k);
            err = juce::jmax (err, std::abs (play[(size_t) i] - ref));
        }
        check (err < 0.01, "plays correctly at a different project sample rate (max err)", err);
    }

    std::printf ("== piano key sound (sampled Steinway)\n");
    {
        PianoSynth piano;
        piano.prepare (sr);
        check (piano.hasSamples() && PianoSynth::bank().size() >= 29, "Steinway samples embedded (count)", (double) PianoSynth::bank().size());
        for (int key : { 40, 57, 61, 70, 76, 86 }) // includes keys between recorded notes
        {
            std::vector<float> buf ((size_t) (sr * 0.7), 0.0f);
            float* ch[] = { buf.data() };
            piano.noteOn (key);
            piano.render (ch, 1, (int) buf.size());
            piano.noteOff (key);
            piano.prepare (sr); // silence everything between keys
            const auto pa = pitchIn (analyzeTake (buf.data(), (int) buf.size(), sr).analysis, 0.08, 0.6);
            check (std::abs (pa.mean - (float) key) < 0.12f, ("key " + midiToName ((float) key) + " sounds at the right pitch").c_str(), pa.mean);
        }
        std::vector<float> buf ((size_t) (sr * 2.0), 0.0f);
        float* ch[] = { buf.data() };
        piano.noteOn (57); // A3
        piano.render (ch, 1, (int) (sr * 0.6));
        piano.noteOff (57);
        float* tail[] = { buf.data() + (size_t) (sr * 0.6) };
        piano.render (tail, 1, (int) (sr * 1.4));
        const double r0 = rmsIn (buf, sr, 0.05, 0.25), rEnd = rmsIn (buf, sr, 1.4, 1.6);
        check (r0 > 0.02 && r0 < 0.5, "piano level sensible (rms)", r0);
        check (rEnd < r0 * 0.01 && ! piano.isActive(), "damper stops the note after key release", rEnd);
        writeWav (outDir.getChildFile ("10_piano_A3.wav"), buf, sr);
        std::vector<float> scale ((size_t) (sr * 4.0), 0.0f);
        int t = 0;
        for (int key : { 60, 62, 64, 65, 67, 69, 71, 72 })
        {
            float* p[] = { scale.data() + (size_t) t };
            piano.noteOn (key);
            piano.render (p, 1, (int) (sr * 0.45));
            piano.noteOff (key);
            t += (int) (sr * 0.45);
        }
        float* rest[] = { scale.data() + (size_t) t };
        piano.render (rest, 1, (int) scale.size() - t);
        writeWav (outDir.getChildFile ("11_piano_scale.wav"), scale, sr);
    }
    std::printf ("== go back with the marker: preview from any point\n");
    {
        Engine eng;
        eng.loadTakeBlocking (x, sr, 0);
        eng.renderBlocking();
        const auto r = eng.getRenderedCopy()[0];
        eng.startPreview (1.5 * sr, (double) r.size());
        std::vector<float> pv (512, 0.0f);
        float* outs[] = { pv.data() };
        check (eng.readPreview (sr, outs, 1, 512), "preview playing", 1.0);
        check (std::abs (pv[100] - r[(size_t) (1.5 * sr) + 100]) < 1e-5f, "preview starts exactly at the marker", pv[100]);
        eng.startPreview (0.5 * sr, (double) r.size()); // drag the marker back while playing
        eng.readPreview (sr, outs, 1, 512);
        check (std::abs (pv[7] - r[(size_t) (0.5 * sr) + 7]) < 1e-5f, "moving the marker back jumps the preview back", pv[7]);
    }

    std::printf ("== polyphonic: note assignment, split / merge, timing\n");
    {
        // a C major chord, then a G3 struck twice; silence at the end
        struct PN { double t, d; int m; };
        const std::vector<PN> score { { 0.2, 1.2, 60 }, { 0.2, 1.2, 64 }, { 0.2, 1.2, 67 }, { 2.0, 0.6, 55 }, { 2.6, 0.8, 55 } };
        std::vector<float> px ((size_t) (5.0 * sr), 0.0f);
        {
            PianoSynth piano;
            piano.prepare (sr);
            for (int i = 0; i < (int) px.size(); i += 32)
            {
                const double t0 = (double) i / sr, t1 = (double) (i + 32) / sr;
                for (auto& p : score)
                {
                    if (p.t >= t0 && p.t < t1) piano.noteOn (p.m, 0.8f);
                    if (p.t + p.d >= t0 && p.t + p.d < t1) piano.noteOff (p.m);
                }
                float* ch[] = { px.data() + i };
                piano.render (ch, 1, juce::jmin (32, (int) px.size() - i));
            }
        }
        Engine eng;
        eng.setPolyphonic (true);
        eng.loadTakeBlocking (px, sr, 0);
        const auto pa = eng.getAnalysis();
        const auto orig = eng.getNotes();
        const int hop = pa != nullptr ? pa->hop : 256;
        auto findAt = [&] (const std::vector<Note>& ns, double t, float m)
        {
            for (size_t i = 0; i < ns.size(); ++i)
                if (t * sr >= ns[i].inStart (hop) && t * sr < ns[i].inEnd (hop) && std::abs (ns[i].origCenter - m) < 0.5f) return (int) i;
            return -1;
        };
        const int iE = findAt (orig, 0.8, 64.0f);
        check (pa != nullptr && pa->poly && iE >= 0, "chord take detected with its E", iE);
        if (pa != nullptr && iE >= 0)
        {
            const auto& a = *pa;
            auto sorted = [] (const std::vector<Note>& ns)
            {
                for (size_t i = 1; i < ns.size(); ++i) if (ns[i].startFrame < ns[i - 1].startFrame) return false;
                return true;
            };
            auto curvesOk = [] (const Note& n)
            {
                return (int) n.polyMidi.size() == n.endFrame - n.startFrame && n.polyAmp.size() == n.polyMidi.size();
            };

            // split: the curves are sliced at the frame; merge joins the halves back, exactly
            const Note& e = orig[(size_t) iE];
            auto sp = orig;
            for (auto& n : sp) n.selected = false;
            const int mid = (e.startFrame + e.endFrame) / 2;
            const bool didSplit = splitNote (sp, iE, mid, a);
            const int iL = findAt (sp, (e.startFrame + 1) * (double) hop / sr, 64.0f), iR = findAt (sp, (mid + 1) * (double) hop / sr, 64.0f);
            bool sliced = didSplit && sp.size() == orig.size() + 1 && iL >= 0 && iR >= 0 && iL != iR && sorted (sp);
            if (sliced)
            {
                const auto& L = sp[(size_t) iL];
                const auto& R = sp[(size_t) iR];
                sliced = curvesOk (L) && curvesOk (R) && L.endFrame == mid && R.startFrame == mid && L.outEnd == R.outStart;
                for (int k = e.startFrame; sliced && k < e.endFrame; ++k)
                {
                    const auto& h = k < mid ? L : R;
                    sliced = h.polyMidi[(size_t) (k - h.startFrame)] == e.polyMidi[(size_t) (k - e.startFrame)]
                             && h.polyAmp[(size_t) (k - h.startFrame)] == e.polyAmp[(size_t) (k - e.startFrame)];
                }
            }
            check (sliced, "poly split slices the note's own pitch and level curves", (double) sp.size() - (double) orig.size());
            if (sliced)
            {
                check (polyMergePartner (sp, iL, a) == iR, "merge finds the other half (same pitch, touching)", polyMergePartner (sp, iL, a));
                auto mg = sp;
                mergeWithNext (mg, iL, a);
                const int iM = findAt (mg, 0.8, 64.0f);
                check (mg.size() == orig.size() && iM >= 0 && mg[(size_t) iM].polyMidi == e.polyMidi && mg[(size_t) iM].polyAmp == e.polyAmp
                           && mg[(size_t) iM].endFrame == e.endFrame && std::abs (mg[(size_t) iM].center() - polyCenter (e)) < 1.0e-4f
                           && mg[(size_t) iM].pitchOffset == 0.0f,
                       "poly merge restores the note and its curves", (double) mg.size());
            }

            // merge skips the next note in the list when it is another chord note
            {
                Analysis fa;
                fa.poly = true;
                fa.hop = hop;
                fa.sampleRate = sr;
                fa.numSamples = 200 * hop;
                auto mk = [&] (int s, int en, float m)
                {
                    Note n;
                    n.startFrame = s; n.endFrame = en; n.origCenter = m;
                    n.polyMidi.assign ((size_t) (en - s), m);
                    n.polyAmp.assign ((size_t) (en - s), 0.5f);
                    n.outStart = n.inStart (hop); n.outEnd = n.inEnd (hop);
                    return n;
                };
                std::vector<Note> fn { mk (0, 50, 60.0f), mk (10, 100, 67.0f), mk (52, 90, 60.1f), mk (60, 120, 60.0f) };
                check (polyMergePartner (fn, 0, fa) == 2 && ! canMergeWithNext (fn, 1, fa), "merge picks the touching note of the same pitch", polyMergePartner (fn, 0, fa));
                mergeWithNext (fn, 0, fa);
                check (fn.size() == 3 && fn[0].endFrame == 90 && curvesOk (fn[0]) && fn[1].origCenter == 67.0f && fn[1].endFrame == 100
                           && std::abs (fn[0].polyMidi[51] - 60.05f) < 0.06f && fn[0].outEnd == 90.0 * hop,
                       "merged note spans both, gap bridged, the chord note untouched", (double) fn.size());
            }

            // time: a poly note moves and stretches on its own, the rest of the chord stays put
            {
                auto init = orig;
                for (auto& n : init) n.selected = false;
                init[(size_t) iE].selected = true;
                auto mv = init;
                movePolyNotesInTime (mv, init, 0.3 * sr, a);
                bool others = true;
                for (size_t i = 0; i < mv.size(); ++i)
                    if ((int) i != iE) others = others && mv[i].outStart == init[i].outStart && mv[i].outEnd == init[i].outEnd;
                check (others && std::abs (mv[(size_t) iE].outStart - (e.outStart + 0.3 * sr)) < 1.0e-6
                           && std::abs (mv[(size_t) iE].outEnd - (e.outEnd + 0.3 * sr)) < 1.0e-6,
                       "poly move sets outStart/outEnd of that note only", (mv[(size_t) iE].outStart - e.outStart) / sr);
                moveNotesInTime (mv, init, -10.0 * sr, a); // the generic entry point dispatches to the poly version
                check (mv[(size_t) iE].outStart == 0.0 && std::abs ((mv[(size_t) iE].outEnd - mv[(size_t) iE].outStart) - (e.outEnd - e.outStart)) < 1.0e-6,
                       "poly move stops at the start of the take, length kept", mv[(size_t) iE].outStart);
                auto st = init;
                stretchNoteEdge (st, init, iE, false, 0.25 * sr, a);
                others = true;
                for (size_t i = 0; i < st.size(); ++i)
                    if ((int) i != iE) others = others && st[i].outStart == init[i].outStart && st[i].outEnd == init[i].outEnd;
                check (others && st[(size_t) iE].outStart == e.outStart && std::abs (st[(size_t) iE].outEnd - (e.outEnd + 0.25 * sr)) < 1.0e-6,
                       "poly stretch moves only that note's end", (st[(size_t) iE].outEnd - e.outEnd) / sr);
                stretchNoteEdge (st, init, iE, true, 5.0 * sr, a);
                check (std::abs ((st[(size_t) iE].outEnd - st[(size_t) iE].outStart) - minNoteSamples (a)) < 1.0e-6, "poly stretch keeps the minimum length",
                       (st[(size_t) iE].outEnd - st[(size_t) iE].outStart) / sr);
                auto q = init;
                const double grid = 0.5 * sr;
                quantizeTime (q, grid, 0.0, 1.0f, a);
                others = true;
                for (size_t i = 0; i < q.size(); ++i)
                    if ((int) i != iE) others = others && q[i].outStart == init[i].outStart;
                check (others && std::abs (q[(size_t) iE].outStart - std::round (q[(size_t) iE].outStart / grid) * grid) < 1.0e-6
                           && std::abs ((q[(size_t) iE].outEnd - q[(size_t) iE].outStart) - (e.outEnd - e.outStart)) < 1.0e-6,
                       "quantize time moves a poly note onto the grid, keeping its length", q[(size_t) iE].outStart / sr);
            }

            // assignment: the level of an added note is measured from the audio
            const AudioSpan whole { px.data(), 0, (int) px.size() };
            const auto there = makePolyNote (whole, a, orig, e.inStart (hop), e.inEnd (hop), 64.0f);
            const auto absent = makePolyNote (whole, a, orig, e.inStart (hop), e.inEnd (hop), 66.0f); // F#4 is not in the chord
            const auto silent = makePolyNote (whole, a, orig, 4.3 * sr, -1.0, 64.0f);
            auto meanAmp = [] (const Note& n) { double s = 0.0; for (float v : n.polyAmp) s += v; return n.polyAmp.empty() ? 0.0 : s / (double) n.polyAmp.size(); };
            const double eMean = meanAmp (e), tMean = meanAmp (there);
            check (tMean > 0.5 * eMean && tMean < 2.0 * eMean, "added note's level matches the detected note's scale (ratio)", tMean / juce::jmax (1.0e-9, eMean));
            // polyAmp is a square-root (loudness-like) scale: 0.45 is about 14 dB down in amplitude
            check (meanAmp (absent) < 0.45 * tMean, "little level for a pitch that isn't playing (ratio)", meanAmp (absent) / juce::jmax (1.0e-9, tMean));
            float silentPeak = 0.0f;
            for (float v : silent.polyAmp) silentPeak = juce::jmax (silentPeak, v);
            check (silentPeak < 0.06f && std::abs ((silent.endFrame - silent.startFrame) * (double) hop / sr - 0.5) < 0.02,
                   "a note added in silence gets ~0 level and the default length", silentPeak);

            // assignment through the engine: delete the E, add it back by hand, undo / redo, save and reload
            auto del = orig;
            del.erase (del.begin() + iE);
            eng.pushUndo();
            eng.setNotes (del);
            check (eng.getNotes().size() == orig.size() - 1 && findAt (eng.getNotes(), 0.8, 64.0f) < 0 && eng.hasNoteEdits(),
                   "a detected note can be removed", (double) eng.getNotes().size());
            const int added = eng.addPolyNote (e.inStart (hop) + 10.0, -1.0, 64.0f);
            const auto withAdded = eng.getNotes();
            const bool addOk = added >= 0 && withAdded.size() == orig.size() && withAdded[(size_t) added].selected
                               && withAdded[(size_t) added].isPoly() && curvesOk (withAdded[(size_t) added]) && sorted (withAdded);
            const double addedLen = addOk ? (withAdded[(size_t) added].endFrame - withAdded[(size_t) added].startFrame) * (double) hop / sr : 0.0;
            check (addOk && addedLen > 0.8 && addedLen < 2.5, "a missed note can be added: it lasts while its pitch rings (s)", addedLen);
            eng.undo();
            check (eng.getNotes().size() == orig.size() - 1, "adding a note is undoable", (double) eng.getNotes().size());
            eng.undo();
            check (eng.getNotes().size() == orig.size() && eng.getNotes()[(size_t) iE].polyMidi == e.polyMidi, "removing a note is undoable", (double) eng.getNotes().size());
            eng.redo();
            eng.redo();

            // fix the detected pitch of the G (pretend it was an octave off): its curve moves, its edits are reset
            auto ra = eng.getNotes();
            const int iG = findAt (ra, 0.8, 67.0f);
            if (iG >= 0)
            {
                ra[(size_t) iG].pitchOffset = 1.0f;
                eng.setNotes (ra);
                const Note before = ra[(size_t) iG];
                eng.pushUndo();
                reassignPolyPitch (ra[(size_t) iG], -12);
                eng.setNotes (ra);
                const Note g = eng.getNotes()[(size_t) iG];
                bool shifted = g.polyMidi.size() == before.polyMidi.size();
                for (size_t k = 0; shifted && k < g.polyMidi.size(); ++k)
                    shifted = before.polyMidi[k] <= 0.0f ? g.polyMidi[k] == before.polyMidi[k] : std::abs (g.polyMidi[k] - (before.polyMidi[k] - 12.0f)) < 1.0e-4f;
                check (shifted && std::abs (g.origCenter - (before.origCenter - 12.0f)) < 1.0e-4f && g.pitchOffset == 0.0f,
                       "assignment moves the detected pitch, not the edit", g.origCenter);
                eng.undo();
                check (std::abs (eng.getNotes()[(size_t) iG].origCenter - before.origCenter) < 1.0e-4f && eng.getNotes()[(size_t) iG].pitchOffset == 1.0f,
                       "pitch assignment is undoable", eng.getNotes()[(size_t) iG].origCenter);
                eng.redo();
            }
            check (iG >= 0, "the G of the chord is found", iG);

            // everything assigned is saved with the project
            const auto saved = eng.getNotes();
            Engine eng2;
            eng2.loadState (eng.saveState());
            const auto back = eng2.getNotes();
            bool same = back.size() == saved.size();
            for (size_t i = 0; same && i < back.size(); ++i)
                same = back[i].startFrame == saved[i].startFrame && back[i].endFrame == saved[i].endFrame && back[i].polyMidi == saved[i].polyMidi
                       && back[i].polyAmp == saved[i].polyAmp && std::abs (back[i].origCenter - saved[i].origCenter) < 1.0e-5f;
            check (same && eng2.getAnalysis() != nullptr && eng2.getAnalysis()->poly, "added and re-assigned notes reload from the project", (double) back.size());
            eng2.pushUndo();
            eng2.setNotes ({});
            Engine eng3;
            eng3.loadState (eng2.saveState());
            check (eng3.getNotes().empty() && eng3.getAnalysis() != nullptr && eng3.getAnalysis()->poly, "removing every note survives a reload (not re-detected)",
                   (double) eng3.getNotes().size());
        }
    }

    std::printf ("== polyphonic: detection sensitivity slider\n");
    {
        // A hand-made candidate list (confidences set here, not by the detector) on a real polyphonic analysis.
        // Candidate i becomes visible once the sensitivity reaches about at[i].
        std::vector<float> sx ((size_t) (3.0 * sr), 0.0f);
        for (size_t i = 0; i < sx.size(); ++i)
            for (double f : { 261.63, 329.63, 392.0 })
                sx[i] += 0.2f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * f * (double) i / sr);
        auto base = analyzePolyphonic (sx.data(), (int) sx.size(), sr);
        const int hop = base.analysis.hop;
        struct C { float m; int s, e; float at; };
        const std::vector<C> spec { { 60, 10, 60, 0.0f }, { 64, 10, 60, 0.3f }, { 67, 10, 60, 0.6f }, { 72, 10, 60, 0.9f },
                                    { 55, 80, 130, 0.45f }, { 55, 140, 190, 0.8f }, { 48, 80, 190, 0.7f } };
        base.notes.clear();
        for (auto& c : spec)
        {
            Note n;
            n.startFrame = c.s;
            n.endFrame = c.e;
            n.origCenter = c.m;
            n.polyMidi.assign ((size_t) (c.e - c.s), c.m);
            n.polyAmp.assign ((size_t) (c.e - c.s), 0.3f);
            n.polyConf = polyConfidenceThreshold (c.at);
            n.outStart = n.inStart (hop);
            n.outEnd = n.inEnd (hop);
            base.notes.push_back (n);
        }
        std::sort (base.notes.begin(), base.notes.end(), [] (const Note& p, const Note& q)
                   { return p.startFrame != q.startFrame ? p.startFrame < q.startFrame : p.origCenter < q.origCenter; });

        Engine eng;
        eng.setPolyphonic (true);
        eng.loadTakeBlocking (std::vector<std::vector<float>> { sx }, sr, 0, base);
        const auto cands = eng.getPolyCandidates();
        bool idsOk = cands.size() == spec.size();
        for (size_t i = 0; idsOk && i < cands.size(); ++i) idsOk = cands[i].polyId == (int) i;
        check (idsOk && eng.getPolySensitivity() == kPolyDefaultSensitivity, "every candidate kept, numbered, default sensitivity", (double) cands.size());

        auto idsShown = [&] (const std::vector<Note>& ns)
        {
            std::set<int> ids;
            for (auto& n : ns) ids.insert (n.polyId);
            return ids;
        };
        auto countAt = [&] (const std::vector<Note>& ns, float m, int s, int e)
        {
            int k = 0;
            for (auto& n : ns) k += std::abs (n.origCenter - m) < 0.5f && n.startFrame < e && s < n.endFrame;
            return k;
        };

        // shown iff confident enough, and every step up shows a superset
        bool matches = true, monotonic = true;
        std::set<int> shownBefore;
        for (int k = 0; k <= 20; ++k)
        {
            const float sens = (float) k / 20.0f;
            eng.setPolySensitivity (sens);
            const auto ns = eng.getNotes();
            const auto ids = idsShown (ns);
            for (size_t i = 0; i < cands.size(); ++i)
                matches = matches && (ids.count ((int) i) != 0) == (cands[i].polyConf >= polyConfidenceThreshold (sens));
            matches = matches && ids.size() == ns.size();
            monotonic = monotonic && std::includes (ids.begin(), ids.end(), shownBefore.begin(), shownBefore.end());
            shownBefore = ids;
        }
        check (matches, "a candidate is shown exactly when its confidence reaches the threshold", 1.0);
        check (monotonic, "higher sensitivity always shows a superset", 1.0);

        // work on the notes at full sensitivity: edit, split, re-assign onto the octave ghost, add, delete
        eng.setPolySensitivity (1.0f);
        auto ns = eng.getNotes();
        auto idx = [&] (const std::vector<Note>& v, int id)
        {
            for (size_t i = 0; i < v.size(); ++i) if (v[i].polyId == id) return (int) i;
            return -1;
        };
        auto idOf = [&] (float m, int s)
        {
            for (auto& c : cands) if (c.origCenter == m && c.startFrame == s) return c.polyId;
            return -1;
        };
        const int c60 = idOf (60, 10), c64 = idOf (64, 10), c67 = idOf (67, 10), c72 = idOf (72, 10), c55a = idOf (55, 80);
        const bool allShown = ns.size() == cands.size();
        check (allShown && c60 >= 0 && c64 >= 0 && c67 >= 0 && c72 >= 0 && c55a >= 0, "full sensitivity shows every candidate", (double) ns.size());
        if (allShown)
        {
            eng.pushUndo();
            ns[(size_t) idx (ns, c64)].gainDb = -3.0f;
            reassignPolyPitch (ns[(size_t) idx (ns, c60)], 12); // a detected C4 that is really C5: now on the octave ghost
            splitNote (ns, idx (ns, c67), 35, base.analysis);
            ns.erase (ns.begin() + idx (ns, c55a));
            Note add;
            add.startFrame = 20;
            add.endFrame = 50;
            add.origCenter = 50.0f;
            add.polyMidi.assign (30, 50.0f);
            add.polyAmp.assign (30, 0.3f);
            add.outStart = add.inStart (hop);
            add.outEnd = add.inEnd (hop);
            insertSorted (ns, add);
            eng.setNotes (ns);
            const auto worked = eng.getNotes();
            check (eng.getDeletedCandidates() == std::set<int> { c55a }, "a deleted candidate is remembered", (double) eng.getDeletedCandidates().size());

            bool keptAll = true, deletedGone = true, noDouble = true;
            for (float sens : { 0.0f, 0.35f, 1.0f, 0.0f, 0.7f })
            {
                eng.setPolySensitivity (sens);
                const auto v = eng.getNotes();
                const int i64 = idx (v, c64);
                keptAll = keptAll && countAt (v, 64, 10, 60) == 1 && i64 >= 0 && v[(size_t) i64].gainDb == -3.0f // edited
                          && countAt (v, 67, 10, 60) == 2                                                    // split halves
                          && countAt (v, 50, 20, 50) == 1;                                                   // added
                deletedGone = deletedGone && idx (v, c55a) < 0;
                noDouble = noDouble && countAt (v, 72, 10, 60) == 1 && idx (v, c72) < 0; // the re-assigned note, not the ghost
            }
            check (keptAll, "edited, split, re-assigned and added notes survive any sensitivity", 1.0);
            check (deletedGone, "a deleted note stays deleted at every sensitivity", 1.0);
            check (noDouble, "a candidate doubling a re-assigned note does not come back", 1.0);

            // the project keeps the sensitivity, the candidates and what was deleted
            eng.setPolySensitivity (0.35f);
            const auto shown = eng.getNotes();
            Engine eng2;
            eng2.loadState (eng.saveState());
            const auto back = eng2.getNotes(), backCands = eng2.getPolyCandidates();
            bool same = back.size() == shown.size() && backCands.size() == cands.size();
            for (size_t i = 0; same && i < back.size(); ++i)
                same = back[i].polyId == shown[i].polyId && back[i].startFrame == shown[i].startFrame && back[i].origCenter == shown[i].origCenter
                       && back[i].gainDb == shown[i].gainDb;
            for (size_t i = 0; same && i < backCands.size(); ++i)
                same = backCands[i].polyConf == cands[i].polyConf && backCands[i].polyMidi == cands[i].polyMidi && backCands[i].endFrame == cands[i].endFrame;
            check (same && eng2.getPolySensitivity() == 0.35f && eng2.getDeletedCandidates() == eng.getDeletedCandidates(),
                   "sensitivity, candidates and deleted notes reload from the project", (double) back.size());
            eng.setPolySensitivity (1.0f);
            eng2.setPolySensitivity (1.0f);
            check (idsShown (eng2.getNotes()) == idsShown (eng.getNotes()) && eng2.getNotes().size() == eng.getNotes().size(),
                   "a reloaded project shows the same notes at another sensitivity", (double) eng2.getNotes().size());

            // a slider gesture is one undo step: undo brings back the sensitivity and the notes from before it
            const auto beforeGesture = eng.getNotes();
            eng.pushUndo();
            for (float sens : { 0.8f, 0.5f, 0.2f, 0.1f })
                eng.setPolySensitivity (sens);
            const auto afterGesture = eng.getNotes();
            eng.undo();
            auto sameNotes = [] (const std::vector<Note>& p, const std::vector<Note>& q)
            {
                bool ok = p.size() == q.size();
                for (size_t i = 0; ok && i < p.size(); ++i) ok = p[i].polyId == q[i].polyId && p[i].startFrame == q[i].startFrame && p[i].origCenter == q[i].origCenter;
                return ok;
            };
            check (eng.getPolySensitivity() == 1.0f && sameNotes (eng.getNotes(), beforeGesture), "undo after a slider gesture restores sensitivity and notes", eng.getPolySensitivity());
            eng.redo();
            check (eng.getPolySensitivity() == 0.1f && sameNotes (eng.getNotes(), afterGesture), "redo brings the gesture back", eng.getPolySensitivity());
            // undo of the edits themselves: the deleted note may come back again
            eng.undo();
            eng.undo();
            eng.setPolySensitivity (1.0f);
            check (eng.getDeletedCandidates().empty() && idx (eng.getNotes(), c55a) >= 0 && eng.getNotes().size() == cands.size(),
                   "undoing a delete lets the note be shown again", (double) eng.getNotes().size());
        }

        // unedited: whatever the sensitivity, the take renders bit-identical
        {
            Engine e3;
            e3.setPolyphonic (true);
            e3.loadTakeBlocking (std::vector<std::vector<float>> { sx }, sr, 0, base);
            e3.setPolySensitivity (1.0f);
            e3.setPolySensitivity (0.2f);
            e3.renderBlocking();
            const auto out = e3.getRenderedCopy();
            float worst = out.empty() || out[0].size() != sx.size() ? 1.0f : 0.0f;
            for (size_t i = 0; worst == 0.0f && i < sx.size(); ++i) worst = juce::jmax (worst, std::abs (out[0][i] - sx[i]));
            check (worst == 0.0f, "unedited take renders bit-identical after sensitivity changes", worst);
        }

        // older projects: no candidates saved (their notes become the candidates), "Dense chords" -> higher sensitivity
        {
            Engine e4;
            e4.setPolyphonic (true);
            e4.loadTakeBlocking (std::vector<std::vector<float>> { sx }, sr, 0, base);
            e4.setPolySensitivity (1.0f);
            auto old = e4.saveState();
            old.removeChild (old.getChildWithName ("Candidates"), nullptr);
            old.removeProperty ("sens", nullptr);
            auto oldNotes = old.getChildWithName ("Notes");
            for (auto c : oldNotes) { c.removeProperty ("id", nullptr); c.removeProperty ("pc", nullptr); }
            old.setProperty ("algo", "polyDense", nullptr);
            Engine e5;
            e5.loadState (old);
            const auto c5 = e5.getPolyCandidates();
            bool asCandidates = c5.size() == (size_t) oldNotes.getNumChildren() && e5.getNotes().size() == c5.size();
            for (size_t i = 0; asCandidates && i < c5.size(); ++i)
                asCandidates = c5[i].polyConf == 1.0f && c5[i].polyId == (int) i && e5.getNotes()[i].polyId == (int) i;
            check (e5.isPolyphonic() && e5.getPolySensitivity() == 0.75f, "an old Dense chords project loads as polyphonic, higher sensitivity", e5.getPolySensitivity());
            check (asCandidates && e5.getDeletedCandidates().empty(), "an old project's notes become its candidates", (double) c5.size());
            old.setProperty ("algo", "poly", nullptr);
            Engine e6;
            e6.loadState (old);
            check (e6.getPolySensitivity() == kPolyDefaultSensitivity && e6.getNotes().size() == c5.size(), "an old polyphonic project keeps all its notes",
                   (double) e6.getNotes().size());
        }
    }

    std::printf ("== clone note\n");
    {
        Engine eng;
        eng.loadTakeBlocking (x, sr, 0);
        eng.renderBlocking();
        const auto plain = eng.getRenderedCopy();
        auto en = eng.getNotes();
        const int ci = cloneNote (en, (int) iC, *eng.getAnalysis());
        eng.setNotes (en);           // like the menu: the clone first, at the same pitch
        eng.renderBlocking();
        en[(size_t) ci].pitchOffset = 4.0f;
        eng.setNotes (en);           // then dragged up: a partial re-render
        eng.renderBlocking();
        const auto cloned = eng.getRenderedCopy();
        const auto& c = en[(size_t) ci];
        double added = 0.0, ref = 0.0, outside = 0.0;
        for (size_t i = 0; i < plain[0].size(); ++i)
        {
            const double d = (double) cloned[0][i] - plain[0][i];
            if ((double) i >= c.outStart && (double) i < c.outEnd) { added += d * d; ref += (double) plain[0][i] * plain[0][i]; }
            else if ((double) i < c.outStart - 0.15 * sr || (double) i > c.outEnd + 0.15 * sr) outside += d * d;
        }
        check (added > 0.2 * ref, "a cloned note is heard where it sits (added energy ratio)", added / juce::jmax (1.0e-12, ref));
        check (outside < 1.0e-6 * juce::jmax (1.0e-12, ref), "a clone changes nothing away from it", outside);

        // deleting the original (right-click > Delete note) silences it; its clone still sounds
        auto del = en;
        del[(size_t) iC].deleted = del[(size_t) iC].muted = true;
        eng.setNotes (del);
        eng.renderBlocking();
        const auto afterDel = eng.getRenderedCopy();
        const auto& o = del[(size_t) iC];
        double origLeft = 0.0, cloneLeft = 0.0;
        for (size_t i = 0; i < afterDel[0].size(); ++i)
            if ((double) i >= o.outStart + 0.03 * sr && (double) i < o.outEnd - 0.03 * sr)
            {
                origLeft += (double) afterDel[0][i] * afterDel[0][i];
                cloneLeft += (double) cloned[0][i] * cloned[0][i];
            }
        Engine reloaded;
        reloaded.loadState (eng.saveState());
        const auto rn = reloaded.getNotes();
        const bool keptFlags = rn.size() == del.size() && rn[(size_t) iC].deleted && rn.back().clone;
        check (keptFlags, "clones and deleted notes are saved with the project", (double) rn.size());
        check (origLeft > 0.1 * cloneLeft && origLeft < 0.9 * cloneLeft, "a deleted note is silent, its clone still sounds (energy ratio)", origLeft / juce::jmax (1.0e-12, cloneLeft));
        std::fflush (stdout);
    }

#if NOTEFORGE_UI_SNAPSHOT
    std::printf ("== UI snapshot\n");
    {
        Engine eng;
        eng.loadTakeBlocking (x, sr, 0);
        auto en = eng.getNotes();
        en[(size_t) iC].pitchOffset = 2.0f;
        en[(size_t) iC].selected = true;
        eng.setNotes (en);
        eng.renderBlocking();
        EditorState es;
        NoteEditor ed (eng, es);
        ed.setSize (1200, 560);
        ed.setSpectrumVisible (true);
        ed.zoomToFit();
        auto img = ed.createComponentSnapshot (ed.getLocalBounds());
        juce::PNGImageFormat png;
        juce::FileOutputStream fos (outDir.getChildFile ("ui_snapshot.png"));
        fos.setPosition (0); fos.truncate();
        png.writeImageToStream (img, fos);
        std::printf ("  wrote ui_snapshot.png\n");
    }
    {
        // the whole plugin window, edit page then live page
        auto proc = std::make_unique<NoteForgeProcessor>();
        proc->setPlayConfigDetails (2, 2, sr, 512);
        proc->prepareToPlay (sr, 512);
        proc->engine.loadTakeBlocking (x, sr, 0);
        auto en = proc->engine.getNotes();
        en[(size_t) iE].selected = true;
        en[(size_t) iE].modScale = 0.0f;
        proc->engine.setNotes (en);
        proc->engine.renderBlocking();

        // run audio through the processor: edit mode replaces the take region with the render
        juce::AudioBuffer<float> buf (2, 512);
        juce::MidiBuffer midi;
        for (int ch = 0; ch < 2; ++ch) buf.clear (ch, 0, 512);
        proc->processBlock (buf, midi);
        check (proc->getLatencySamples() == 0, "edit mode reports zero latency", proc->getLatencySamples());
        proc->setNoteMask (0x091u);
        check (proc->getNoteMask() == 0x091u, "note picker mask stored in parameters", (double) proc->getNoteMask());
        proc->setPreset (9, 2);
        check (proc->getNoteMask() == presetMask (9, 2), "scale preset lights the right notes", (double) proc->getNoteMask());
        {
            // clicking a piano key in the UI queues a note that the audio thread plays
            proc->playNote (64, true);
            juce::AudioBuffer<float> silent (2, 512);
            juce::MidiBuffer m;
            double pianoEnergy = 0;
            for (int b = 0; b < 20; ++b)
            {
                silent.clear();
                proc->processBlock (silent, m);
                pianoEnergy += silent.getRMSLevel (0, 0, 512) + silent.getRMSLevel (1, 0, 512);
            }
            proc->playNote (64, false);
            check (pianoEnergy > 0.1, "clicked piano key is audible from the plugin output", pianoEnergy);
        }
    std::printf ("== ruler: wheel zoom and marker drag past the edge\n");
    {
        Engine eng;
        std::vector<RealNote> longer;
        for (int i = 0; i < 12; ++i) longer.push_back ({ 0.2 + i * 1.5, 1.2, 55.0f + (float) (i % 5), false, 0, 1 });
        eng.loadTakeBlocking (synthRealVoice (sr, longer, 18.5, 3), sr, 0);
        EditorState es;
        NoteEditor ed (eng, es);
        ed.setSize (1200, 560);
        ed.zoomToFit();
        auto src = juce::Desktop::getInstance().getMainMouseSource();
        auto mouse = [&] (juce::Point<float> p, juce::Point<float> downAt, bool dragged)
        {
            return juce::MouseEvent (src, p, juce::ModifierKeys (juce::ModifierKeys::leftButtonModifier), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                     &ed, &ed, juce::Time::getCurrentTime(), downAt, juce::Time::getCurrentTime(), 1, dragged);
        };
        // wheel over the ruler (top 24 px) zooms around the mouse, without Ctrl
        const double spp0 = ed.getSamplesPerPixel();
        const juce::Point<float> rulerPt (700.0f, 10.0f);
        juce::MouseWheelDetails wd { 0.0f, 0.3f, false, false, false };
        juce::MouseEvent we (src, rulerPt, juce::ModifierKeys(), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &ed, &ed, juce::Time::getCurrentTime(), rulerPt,
                             juce::Time::getCurrentTime(), 0, false);
        const double anchorBefore = ed.getViewStart() + (700.0 - 56.0) * spp0;
        ed.mouseWheelMove (we, wd);
        const double spp1 = ed.getSamplesPerPixel();
        const double anchorAfter = ed.getViewStart() + (700.0 - 56.0) * spp1;
        check (spp1 < spp0 * 0.7, "wheel over the ruler zooms in (samples per pixel ratio)", spp1 / spp0);
        check (std::abs (anchorAfter - anchorBefore) < 2.0 * spp1, "  zoom keeps the point under the mouse in place (samples)", anchorAfter - anchorBefore);
        // scroll a bit right so there is room to go back, then drag the marker off the left edge
        juce::MouseWheelDetails right { 0.0f, -0.4f, false, false, false };
        juce::MouseEvent sh (src, { 600.0f, 300.0f }, juce::ModifierKeys (juce::ModifierKeys::shiftModifier), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &ed, &ed,
                             juce::Time::getCurrentTime(), { 600.0f, 300.0f }, juce::Time::getCurrentTime(), 0, false);
        for (int i = 0; i < 4; ++i) ed.mouseWheelMove (sh, right);
        const double startBefore = ed.getViewStart();
        const juce::Point<float> down (400.0f, 10.0f);
        ed.mouseDown (mouse (down, down, false));
        for (int i = 0; i < 30; ++i)
            ed.mouseDrag (mouse ({ 10.0f, 10.0f }, down, true)); // held past the left edge
        check (ed.getViewStart() < startBefore - 30 * 20 * spp1, "dragging the marker past the left edge scrolls the view left", (startBefore - ed.getViewStart()) / sr);
        check (ed.getMarker() >= ed.getViewStart() - 1.0 && ed.getMarker() <= ed.getViewStart() + 1200 * spp1, "  marker stays visible", (ed.getMarker() - ed.getViewStart()) / spp1);
        ed.mouseUp (mouse ({ 10.0f, 10.0f }, down, true));

        // ---- the view stops at the start of the audio ----
        {
            juce::MouseWheelDetails left;
            left.deltaX = 1.0f; left.deltaY = 0.0f; left.isReversed = false; left.isSmooth = false; left.isInertial = false;
            for (int i = 0; i < 40; ++i)
                ed.mouseWheelMove (mouse ({ 600.0f, 300.0f }, { 600.0f, 300.0f }, false), left);
            check (ed.getViewStart() >= -8.5 * ed.getSamplesPerPixel(), "scrolling left stops at the start of the audio (px before it)", -ed.getViewStart() / ed.getSamplesPerPixel());
            juce::MouseWheelDetails out;
            out.deltaX = 0.0f; out.deltaY = -1.0f; out.isReversed = false; out.isSmooth = false; out.isInertial = false;
            // zooming out fits the height to the notes on screen
            {
                juce::MouseWheelDetails down;
                down.deltaX = 0.0f; down.deltaY = -1.0f; down.isReversed = false; down.isSmooth = false; down.isInertial = false;
                const juce::ModifierKeys ctrlShift (juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier);
                const juce::Point<float> at (600.0f, 300.0f);
                for (int i = 0; i < 12 && ed.getPixelsPerSemitone() > 14.0f; ++i)
                    ed.mouseWheelMove (juce::MouseEvent (src, at, ctrlShift, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &ed, &ed, juce::Time::getCurrentTime(), at, juce::Time::getCurrentTime(), 0, false), down);
                check (ed.getPixelsPerSemitone() <= 14.0f, "test setup: pitch view zoomed far out", ed.getPixelsPerSemitone());
            }
            for (int i = 0; i < 6; ++i)
            {
                const juce::Point<float> ruler (900.0f, 10.0f);
                ed.mouseWheelMove (mouse (ruler, ruler, false), out);
            }
            check (ed.getViewStart() >= -8.5 * ed.getSamplesPerPixel(), "zooming out stops there too (px before it)", -ed.getViewStart() / ed.getSamplesPerPixel());
            check (ed.getPixelsPerSemitone() > 30.0f, "zooming out to see more notes fits the height to them (px per semitone)", ed.getPixelsPerSemitone());

            // ---- Space ----
            eng.startPreview (0.0, 200000.0);
            check (ed.spaceBar() && ! eng.isPreviewing(), "Space stops a note or preview that is playing", (double) eng.isPreviewing());
            check (ed.spaceBar() && eng.isPreviewing(), "Space starts playing from the marker when nothing is", (double) eng.isPreviewing());
            ed.spaceBar();
            es.isPlaying = [] { return true; };
            check (! ed.spaceBar() && ! eng.isPreviewing(), "with FL playing and no link, Space is left to FL", (double) eng.isPreviewing());
            bool hostStarted = false;
            es.hostLinked = [] { return true; };
            es.stopHost = [&] { hostStarted = true; };
            check (ed.spaceBar() && hostStarted, "with the FL link, Space stops FL", (double) hostStarted);
            es.hostLinked = [] { return false; };
            es.isPlaying = [] { return false; };
            es.stopHost = nullptr;
            ed.setMarker (0.0, false);

            // ---- the view stays where you put it while the sound plays ----
            {
                const juce::Point<float> atStart (57.0f, 10.0f); // zoom in around the start of the audio
                for (int i = 0; i < 60 && 1200.0 * ed.getSamplesPerPixel() > 5.0 * sr; ++i) ed.mouseWheelMove (mouse (atStart, atStart, false), wd);
                auto tick = [&] { ((juce::Timer&) ed).timerCallback(); };
                const double viewBefore = ed.getViewStart();
                const double farAhead = viewBefore + 1200.0 * ed.getSamplesPerPixel() + sr; // past the right edge
                check (farAhead < 18.0 * sr, "test setup: the playhead is inside the take but off screen (s)", farAhead / sr);
                eng.startPreview (farAhead, farAhead + sr);
                tick();
                check (ed.getViewStart() == viewBefore, "previewing past the edge of the screen does not move the view (samples)", ed.getViewStart() - viewBefore);
                eng.stopPreview();
                const juce::int64 hostPos = (juce::int64) farAhead + eng.getTakeStart();
                es.isPlaying = [] { return true; };
                es.playheadSample = [hostPos] { return hostPos; };
                tick();
                check (ed.getViewStart() == viewBefore, "FL playing past the edge of the screen does not move the view (samples)", ed.getViewStart() - viewBefore);
                es.isPlaying = [] { return false; };
                es.playheadSample = [] { return (juce::int64) -1; };

                // ---- a tool's key turns it on, and the same key again goes back to the main tool ----
                auto tool = [&] { return (double) (int) es.tool; };
                auto press = [&] (int key) { tick(); ed.keyPressed (juce::KeyPress (key)); }; // tick: the key was let go
                es.tool = Tool::main;
                press ('9');
                check (es.tool == Tool::slide, "pressing 9 picks the Slide tool", tool());
                ed.keyPressed (juce::KeyPress ('9')); // what Windows sends while the key is held
                check (es.tool == Tool::slide, "  holding the key down does not flip it back", tool());
                press ('9');
                check (es.tool == Tool::main, "  pressing 9 again goes back to Main", tool());
                press ('8');
                press ('9');
                check (es.tool == Tool::slide, "going from one tool straight to another still works", tool());
                press ('1');
                press ('1');
                check (es.tool == Tool::main, "pressing 1 on Main stays on Main", tool());
                tick();
            }
        }

        // ---- comfortable note handling with the main tool ----
        ed.zoomToFit();
        ed.selectAll (false);
        auto reference = eng.getNotes();
        int widest = 0;
        for (int i = 0; i < (int) reference.size(); ++i)
            if (reference[(size_t) i].outEnd - reference[(size_t) i].outStart > reference[(size_t) widest].outEnd - reference[(size_t) widest].outStart) widest = i;
        ed.refreshFromEngine();
        // find the note on screen by asking for its position through the editor's own geometry
        const auto spp = ed.getSamplesPerPixel();
        const auto& wn = reference[(size_t) widest];
        const float midX = 56.0f + (float) (((wn.outStart + wn.outEnd) * 0.5 - ed.getViewStart()) / spp);
        float noteY = -1.0f;
        for (float y = 30.0f; y < (float) ed.getHeight() - 20.0f; y += 1.0f)
        {
            // the first spot whose hover tooltip describes the body of this note
            const juce::Point<float> p (midX, y);
            auto ev = mouse (p, p, false);
            ed.mouseMove (ev);
            if (ed.getMouseCursor() == juce::MouseCursor (juce::MouseCursor::DraggingHandCursor)) { noteY = y + 3.0f; break; }
        }
        check (noteY > 0.0f, "hovering finds the middle of a note", noteY);
        if (noteY > 0.0f)
        {
            auto dragTo = [&] (juce::Point<float> from, std::initializer_list<juce::Point<float>> path)
            {
                ed.mouseDown (mouse (from, from, false));
                for (auto q : path) ed.mouseDrag (mouse (q, from, true));
            };
            // sideways wobble while changing pitch must not move the note in time
            const juce::Point<float> body (midX, noteY);
            auto shot = [&] (const char* name)
            {
                auto img = ed.createComponentSnapshot (ed.getLocalBounds());
                juce::PNGImageFormat png;
                auto f = outDir.getChildFile (name);
                f.deleteFile();
                juce::FileOutputStream fos (f);
                png.writeImageToStream (img, fos);
            };
            ed.mouseMove (mouse (body, body, false));
            shot ("ui_note_hover.png");
            dragTo (body, { body.translated (2.0f, -10.0f), body.translated (9.0f, -30.0f), body.translated (20.0f, -44.0f) });
            shot ("ui_note_dragging.png");
            auto afterPitch = ed.getNotes();
            check (std::abs (afterPitch[(size_t) widest].outStart - reference[(size_t) widest].outStart) < 1.0, "dragging pitch with a shaky hand does not move the note in time (samples)",
                   std::abs (afterPitch[(size_t) widest].outStart - reference[(size_t) widest].outStart));
            check (afterPitch[(size_t) widest].pitchOffset != reference[(size_t) widest].pitchOffset, "the pitch changed", afterPitch[(size_t) widest].pitchOffset);
            check (ed.getDragReadout().isNotEmpty(), "the new note name shows next to the mouse while dragging", (double) ed.getDragReadout().length());
            ed.mouseUp (mouse (body.translated (20.0f, -44.0f), body, true));
            check (ed.getDragReadout().isEmpty(), "  and goes away afterwards", (double) ed.getDragReadout().length());
            ed.undo();
            ed.refreshFromEngine();

            // a deliberate sideways move still works
            dragTo (body, { body.translated (30.0f, 0.0f), body.translated (60.0f, 2.0f) });
            ed.mouseUp (mouse (body.translated (60.0f, 2.0f), body, true));
            check (ed.getNotes()[(size_t) widest].outStart > reference[(size_t) widest].outStart + 1000.0, "a deliberate sideways drag still moves the note in time", ed.getNotes()[(size_t) widest].outStart - reference[(size_t) widest].outStart);
            ed.undo();
            ed.refreshFromEngine();

            // Shift: drag the pitch by cents
            {
                auto withShift = [&] (juce::Point<float> p, juce::Point<float> downAt, bool dragged)
                {
                    return juce::MouseEvent (src, p, juce::ModifierKeys (juce::ModifierKeys::leftButtonModifier | juce::ModifierKeys::shiftModifier), 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                             &ed, &ed, juce::Time::getCurrentTime(), downAt, juce::Time::getCurrentTime(), 1, dragged);
                };
                const float startOffset = ed.getNotes()[(size_t) widest].pitchOffset;
                auto change = [&] { return (double) (ed.getNotes()[(size_t) widest].pitchOffset - startOffset); };
                ed.mouseDown (withShift (body, body, false));
                ed.mouseDrag (withShift (body.translated (0.0f, 12.0f), body, true));
                check (std::abs (change() + 0.12) < 0.001, "Shift-dragging 12 pixels down lowers the note 12 cents (semitones)", change());
                check (ed.getDragReadout().contains ("cents"), "  and the readout shows cents", (double) ed.getDragReadout().length());
                ed.mouseDrag (withShift (body.translated (80.0f, 12.0f), body, true));
                check (std::abs (ed.getNotes()[(size_t) widest].outStart - reference[(size_t) widest].outStart) < 1.0, "  a shaky hand does not move it in time (samples)",
                       std::abs (ed.getNotes()[(size_t) widest].outStart - reference[(size_t) widest].outStart));
                ed.mouseUp (withShift (body.translated (80.0f, 12.0f), body, true));
                ed.undo();
                ed.refreshFromEngine();

                const float semi = ed.getPixelsPerSemitone();
                const auto twoDown = body.translated (0.0f, semi * 2.0f);
                ed.mouseDown (mouse (body, body, false));
                ed.mouseDrag (mouse (twoDown, body, true));
                const double coarse = change();
                check (coarse < -1.0, "test setup: a normal drag moved the note by whole notes", coarse);
                ed.mouseDrag (withShift (twoDown, body, true));
                check (std::abs (change() - coarse) < 0.001, "pressing Shift partway through does not make the note jump (semitones)", change() - coarse);
                ed.mouseDrag (withShift (twoDown.translated (0.0f, 5.0f), body, true));
                check (std::abs (change() - coarse + 0.05) < 0.001, "  and from there each pixel is a cent (semitones)", change() - coarse);
                ed.mouseDrag (mouse (twoDown.translated (0.0f, 5.0f), body, true));
                check (std::abs (change() - coarse + 0.05) < 0.001, "  lifting Shift before the mouse keeps the fine adjustment (semitones)", change() - coarse);
                ed.mouseUp (mouse (twoDown.translated (0.0f, 5.0f), body, true));
                ed.undo();
                ed.refreshFromEngine();
                check (std::abs (change()) < 1e-6, "  undo puts it back", change());
            }

            // the strip above a note grabs its vibrato, the strip below its drift
            float top = noteY;
            while (top > 25.0f && ed.getNotes().size() > 0)
            {
                ed.mouseMove (mouse ({ midX, top }, { midX, top }, false));
                if (ed.getMouseCursor() != juce::MouseCursor (juce::MouseCursor::DraggingHandCursor)) break;
                top -= 1.0f;
            }
            const juce::Point<float> vib (midX, top - 5.0f);
            dragTo (vib, { vib.translated (0.0f, 40.0f) });
            auto afterVib = ed.getNotes()[(size_t) widest];
            check (afterVib.modScale < 0.7f, "dragging the strip above a note lowers its vibrato", afterVib.modScale);
            check (afterVib.driftScale == 1.0f && afterVib.pitchOffset == reference[(size_t) widest].pitchOffset, "  and nothing else", afterVib.driftScale);
            check (ed.getDragReadout().startsWith ("Vibrato"), "  with the value shown next to the mouse", (double) ed.getDragReadout().length());
            ed.mouseUp (mouse (vib.translated (0.0f, 40.0f), vib, true));
            ed.undo();
            ed.refreshFromEngine();

            // right-click menu actions
            ed.selectAll (false);
            ed.mouseDown (mouse (body, body, false));
            ed.mouseUp (mouse (body, body, false));
            ed.runEditMenuChoice (2, widest, wn.outStart);
            check (ed.getNotes()[(size_t) widest].modScale == 0.0f, "right-click: flatten vibrato", ed.getNotes()[(size_t) widest].modScale);
            const size_t countBefore = ed.getNotes().size();
            ed.runEditMenuChoice (4, widest, (wn.outStart + wn.outEnd) * 0.5);
            check (ed.getNotes().size() == countBefore + 1, "right-click: split here", (double) ed.getNotes().size());
            ed.undo();
            ed.undo();
            ed.refreshFromEngine();
            check (ed.getNotes().size() == countBefore && ed.getNotes()[(size_t) widest].modScale == 1.0f, "  and both undo", (double) ed.getNotes().size());

            // ---- the magnet ----
            const double beat = 60.0 / es.bpm() * sr;
            auto offGrid = [&] (double s, double grid) { const double r = std::fmod (s, grid); return juce::jmin (r, grid - r); };
            es.magnet = 6; // 16ths
            check (juce::String (magnetOptions[6].shortName) == "16ths", "menu entry 6 is 16ths", magnetOptions[6].beats);
            shot ("ui_magnet_16ths.png");
            const juce::Point<float> body2 (midX, noteY);
            dragTo (body2, { body2.translated (20.0f, 0.0f), body2.translated (47.0f, 1.0f) });
            ed.mouseUp (mouse (body2.translated (47.0f, 1.0f), body2, true));
            const auto snapped = ed.getNotes()[(size_t) widest];
            check (offGrid (snapped.outStart, beat / 4.0) < 1.0, "with the 16ths magnet a moved note lands on a 16th (samples off)", offGrid (snapped.outStart, beat / 4.0));
            ed.undo();
            ed.refreshFromEngine();

            // the right edge: just inside the note's end
            const float edgeX = 56.0f + (float) ((wn.outEnd - ed.getViewStart()) / spp) - 2.0f;
            const juce::Point<float> edge (edgeX, noteY);
            dragTo (edge, { edge.translated (15.0f, 0.0f), edge.translated (33.0f, 0.0f) });
            ed.mouseUp (mouse (edge.translated (33.0f, 0.0f), edge, true));
            check (offGrid (ed.getNotes()[(size_t) widest].outEnd, beat / 4.0) < 1.0, "a stretched edge lands on a 16th too (samples off)", offGrid (ed.getNotes()[(size_t) widest].outEnd, beat / 4.0));
            ed.undo();
            ed.refreshFromEngine();

            // Quantize on the magnet's grid
            ed.selectAll (false);
            ed.mouseDown (mouse (body2, body2, false));
            ed.mouseUp (mouse (body2, body2, false));
            ed.quantizeTimeMacro (ed.currentMagnetBeats(), 1.0f);
            check (ed.currentMagnetBeats() == 0.25 && offGrid (ed.getNotes()[(size_t) widest].outStart, beat / 4.0) < 1.0, "Quantize with the magnet's grid lands on a 16th (samples off)", offGrid (ed.getNotes()[(size_t) widest].outStart, beat / 4.0));
            ed.undo();
            ed.refreshFromEngine();

            // Alt turns it off for one move
            const juce::Point<float> from3 (midX, noteY);
            const juce::ModifierKeys altLeft (juce::ModifierKeys::leftButtonModifier | juce::ModifierKeys::altModifier);
            auto altMouse = [&] (juce::Point<float> p, juce::Point<float> at, bool dragged)
            { return juce::MouseEvent (src, p, altLeft, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, &ed, &ed, juce::Time::getCurrentTime(), at, juce::Time::getCurrentTime(), 1, dragged); };
            ed.mouseDown (altMouse (from3, from3, false));
            ed.mouseDrag (altMouse (from3.translated (47.0f, 0.0f), from3, true));
            ed.mouseUp (altMouse (from3.translated (47.0f, 0.0f), from3, true));
            check (offGrid (ed.getNotes()[(size_t) widest].outStart, beat / 4.0) > 5.0 || std::abs (ed.getNotes()[(size_t) widest].outStart - (wn.outStart + 47.0 * spp)) < 2.0,
                   "holding Alt ignores the magnet (samples moved)", ed.getNotes()[(size_t) widest].outStart - wn.outStart);
            ed.undo();
            ed.refreshFromEngine();
            es.magnet = 0;

            // ---- pulling the pitch line: only this part of the note moves ----
            es.tool = Tool::slide;
            const float px = ed.getPixelsPerSemitone();
            const juce::Point<float> grab (midX, noteY);
            ed.mouseMove (mouse (grab, grab, false));
            dragTo (grab, { grab.translated (1.0f, px), grab.translated (0.0f, px * 3.0f) });
            shot ("ui_slide_pull.png");
            ed.mouseUp (mouse (grab.translated (0.0f, px * 3.0f), grab, true));
            auto pulled = ed.getNotes()[(size_t) widest];
            const auto peak = std::min_element (pulled.bend.begin(), pulled.bend.end());
            check (! pulled.bend.empty() && std::abs (*peak + 3.0f) < 0.05f, "Slide tool pulls the line by the distance dragged (semitones)", pulled.bend.empty() ? 0.0 : *peak);
            check (pulled.bend.front() == 0.0f && pulled.bend.back() == 0.0f, "  and leaves the rest of the note alone", pulled.bend.empty() ? 1.0 : pulled.bend.back());
            check (pulled.pitchOffset == wn.pitchOffset, "  without moving the note", pulled.pitchOffset);
            ed.mouseDoubleClick (mouse (grab, grab, false));
            check (ed.getNotes()[(size_t) widest].bend.empty(), "double-click clears the slide shape", (double) ed.getNotes()[(size_t) widest].bend.size());
            ed.undo();
            ed.undo();
            ed.refreshFromEngine();
            check (ed.getNotes()[(size_t) widest].bend.empty(), "undo restores the note", (double) ed.getNotes()[(size_t) widest].bend.size());

            // main tool: a slide sticking out of its note can be grabbed directly
            es.tool = Tool::main;
            ed.selectAll (false);
            ed.mouseDown (mouse (grab, grab, false));
            ed.mouseUp (mouse (grab, grab, false));
            check (ed.selectedIndices().size() == 1 && ed.selectedIndices()[0] == widest, "clicking selects just that note", (double) ed.selectedIndices().size());
            ed.applyToSelection ([&] (Note& n) { n.bend.assign ((size_t) (n.endFrame - n.startFrame), 3.0f); });
            ed.refreshFromEngine();
            float lineY = -1.0f;
            for (float y = noteY - px * 4.5f; y < noteY - px * 1.5f; y += 1.0f)
            {
                ed.mouseMove (mouse ({ midX, y }, { midX, y }, false));
                if (ed.getMouseCursor() == juce::MouseCursor (juce::MouseCursor::UpDownResizeCursor)) { lineY = y + 3.0f; break; }
            }
            check (lineY > 0.0f, "with the Main tool, hovering a line outside its note finds it", lineY);
            if (lineY > 0.0f)
            {
                const juce::Point<float> ln (midX, lineY);
                dragTo (ln, { ln.translated (0.0f, px * 2.0f) });
                ed.mouseUp (mouse (ln.translated (0.0f, px * 2.0f), ln, true));
                const auto n2 = ed.getNotes()[(size_t) widest];
                check (*std::min_element (n2.bend.begin(), n2.bend.end()) < 1.1f && n2.bend.front() == 3.0f, "  and dragging it reshapes just that part", *std::min_element (n2.bend.begin(), n2.bend.end()));
            }
        }
    }

    std::printf ("== CPU meter with FL-style tiny slices, in real time\n");
    {
        auto proc3 = std::make_unique<NoteForgeProcessor>();
        proc3->setPlayConfigDetails (2, 2, sr, 256);
        proc3->prepareToPlay (sr, 256);
        if (auto* p = proc3->params.getParameter ("mode")) p->setValueNotifyingHost (1.0f);
        if (auto* p = proc3->params.getParameter ("liveEngine")) p->setValueNotifyingHost (1.0f); // high quality
        proc3->updateLatency();
        const auto v = synthRealVoice (sr, { { 0.05, 1.4, 57.3f, false, 0, 1 } }, 1.6, 9);
        const int slices[] = { 3, 13, 64, 7, 169 }; // sums to 256 = one device buffer
        juce::MidiBuffer m;
        double worstOldStyle = 0;
        double next = juce::Time::getMillisecondCounterHiRes();
        const double periodMs = 1000.0 * 256 / sr;
        for (size_t base = 0; base + 256 <= v.size(); base += 256)
        {
            size_t off = 0;
            for (int s : slices)
            {
                juce::AudioBuffer<float> b (2, s);
                for (int ch = 0; ch < 2; ++ch) b.copyFrom (ch, 0, v.data() + base + off, s);
                const auto t0 = juce::Time::getHighResolutionTicks();
                proc3->processBlock (b, m);
                const double ms = juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - t0) * 1000.0;
                worstOldStyle = juce::jmax (worstOldStyle, ms / (1000.0 * s / sr)); // the old per-call "load"
                off += (size_t) s;
            }
            next += periodMs;
            while (juce::Time::getMillisecondCounterHiRes() < next) {} // wait for the next device buffer
        }
        std::printf ("  old per-call measure would show %.0f%% peak load; real-time measure: now %.1f%%, peak %.1f%%, overloads %d\n",
                     worstOldStyle * 100.0, proc3->cpuLoad.load() * 100.0, proc3->peakLoad.load() * 100.0, proc3->overBudgetCallbacks.load());
        check (proc3->overBudgetCallbacks.load() == 0, "no false overloads with sliced buffers", proc3->overBudgetCallbacks.load());
        check (proc3->peakLoad.load() < 0.3f && proc3->peakLoad.load() > 0.0f, "peak CPU reads a realistic value (fraction of real time)", proc3->peakLoad.load());
    }

    std::printf ("== FL link messages\n");
    {
        juce::MemoryOutputStream bin;
        for (auto [cmd, secs] : { std::pair<int, double> { 1, 83.4567 }, { 2, 3600.25 }, { 3, 0.0 }, { 1, 0.0 } })
        {
            const auto msg = FlBridge::makeMessage (cmd, secs);
            int c2 = 0; double s2 = 0;
            check (FlBridge::decodeMessage (msg, c2, s2) && c2 == cmd && std::abs (s2 - std::round (secs * 1000.0) / 1000.0) < 1e-9,
                   ("  round trip cmd " + std::to_string (cmd) + " at " + std::to_string (secs) + " s").c_str(), s2);
            bin.writeByte ((char) msg.getRawDataSize());
            bin.write (msg.getRawData(), (size_t) msg.getRawDataSize()); // exactly the bytes FL receives (F0 ... F7)
        }
        outDir.getChildFile ("fl_bridge_messages.bin").replaceWithData (bin.getData(), bin.getDataSize());
    }
    std::printf ("== host splits buffers but repeats the position (FL-style sub-blocks)\n");
    {
        struct FakePlayHead : juce::AudioPlayHead
        {
            juce::int64 pos = 0;
            bool playing = false;
            juce::Optional<PositionInfo> getPosition() const override
            {
                PositionInfo info;
                info.setIsPlaying (playing);
                info.setTimeInSamples (pos);
                info.setBpm (120.0);
                return info;
            }
        };
        const std::vector<RealNote> song { { 0.10, 0.9, 57.2f, false, 0, 1 }, { 1.05, 0.8, 60.3f, false, 2, 0 }, { 1.95, 0.9, 64.1f, false, 0, 0 } };
        const auto voice = synthRealVoice (sr, song, 3.0, 7);
        auto host = std::make_unique<NoteForgeProcessor>();
        host->setPlayConfigDetails (2, 2, sr, 512);
        host->prepareToPlay (sr, 512);
        FakePlayHead ph;
        host->setPlayHead (&ph);
        const juce::int64 songPos = (juce::int64) (10 * sr);
        juce::MidiBuffer m;
        auto runHost = [&] (std::vector<float>* collect)
        {
            for (size_t i = 0; i + 512 <= voice.size(); i += 512)
            {
                ph.playing = true;
                for (int part = 0; part < 2; ++part)
                {
                    ph.pos = songPos + (juce::int64) i; // both halves report the buffer start
                    juce::AudioBuffer<float> b (2, 256);
                    for (int ch = 0; ch < 2; ++ch) b.copyFrom (ch, 0, voice.data() + i + (size_t) part * 256, 256);
                    host->processBlock (b, m);
                    if (collect) collect->insert (collect->end(), b.getReadPointer (0), b.getReadPointer (0) + 256);
                }
            }
            ph.playing = false;
            juce::AudioBuffer<float> b (2, 256);
            b.clear();
            host->processBlock (b, m);
        };
        host->engine.armTransfer (sr, 2);
        runHost (nullptr);
        check (host->engine.waitUntilIdle (30000) && host->engine.hasTake(), "transfer finished", 1.0);
        const auto take = host->engine.getRenderedCopy();
        double e = 0, s = 0;
        const size_t n = juce::jmin (take.empty() ? 0 : take[0].size(), voice.size() - 1024);
        for (size_t i = 0; i < n; ++i) { s += voice[i] * voice[i]; e += (voice[i] - take[0][i]) * (voice[i] - take[0][i]); }
        check (host->engine.getTakeStart() == songPos && n > voice.size() - 2048, "take placed at the right song position", (double) host->engine.getTakeStart());
        check (10 * std::log10 (s / juce::jmax (e, 1e-20)) > 60.0, "transferred take is not chopped by sub-blocks (SNR dB)", 10 * std::log10 (s / juce::jmax (e, 1e-20)));

        std::vector<float> played;
        runHost (&played);
        e = 0; s = 0;
        for (size_t i = 0; i < juce::jmin (played.size(), voice.size()); ++i) { s += voice[i] * voice[i]; e += (voice[i] - played[i]) * (voice[i] - played[i]); }
        check (10 * std::log10 (s / juce::jmax (e, 1e-20)) > 60.0, "edit-mode playback does not stutter on sub-blocks (SNR dB)", 10 * std::log10 (s / juce::jmax (e, 1e-20)));
        // jump the playhead back to 1.0 s into the take while playing: NoteForge must follow the host
        {
            std::vector<float> jumped;
            const size_t from = (size_t) sr; // 1.0 s
            ph.playing = true;
            for (size_t i = 0; i < 40 * 512; i += 512)
            {
                ph.pos = songPos + (juce::int64) ((i < 20 * 512) ? 2 * sr + i : from + (i - 20 * 512));
                juce::AudioBuffer<float> b (2, 512);
                const size_t src = (size_t) (ph.pos - songPos);
                for (int ch = 0; ch < 2; ++ch) b.copyFrom (ch, 0, voice.data() + src, 512);
                host->processBlock (b, m);
                if (i >= 20 * 512) jumped.insert (jumped.end(), b.getReadPointer (0), b.getReadPointer (0) + 512);
            }
            e = 0; s = 0;
            for (size_t i = 0; i < jumped.size(); ++i) { const float v = voice[from + i]; s += v * v; e += (v - jumped[i]) * (v - jumped[i]); }
            check (10 * std::log10 (s / juce::jmax (e, 1e-20)) > 60.0, "moving the playhead back while playing is followed (SNR dB)", 10 * std::log10 (s / juce::jmax (e, 1e-20)));
        }
        host->setPlayHead (nullptr);

        // ---- NoteForge only takes over where FL really plays this recording ----
        {
            std::vector<RealNote> longSong;
            for (int i = 0; i < 8; ++i) longSong.push_back ({ 0.15 + i * 1.1, 0.9, 57.0f + (float) (i * 3 % 7), false, 0, 1 });
            const auto clip = synthRealVoice (sr, longSong, 9.2, 11);
            auto fl = std::make_unique<NoteForgeProcessor>();
            fl->setPlayConfigDetails (2, 2, sr, 512);
            fl->prepareToPlay (sr, 512);
            FakePlayHead head;
            fl->setPlayHead (&head);
            const juce::int64 at = (juce::int64) (5 * sr), end = at + (juce::int64) clip.size();
            juce::MidiBuffer mm;
            // FL plays song positions [from, to), with the clip's first sample at song position clipAt (-1 = muted)
            auto play = [&] (juce::int64 from, juce::int64 to, juce::int64 clipAt, std::vector<float>* out, std::function<void (juce::int64)> each = nullptr)
            {
                head.playing = true;
                for (juce::int64 p = from; p + 512 <= to; p += 512)
                {
                    head.pos = p;
                    juce::AudioBuffer<float> b (2, 512);
                    b.clear();
                    if (clipAt >= 0)
                        for (int i = 0; i < 512; ++i)
                        {
                            const auto k = p + i - clipAt;
                            if (k >= 0 && k < (juce::int64) clip.size())
                                for (int ch = 0; ch < 2; ++ch) b.setSample (ch, i, clip[(size_t) k]);
                        }
                    fl->processBlock (b, mm);
                    if (out) out->insert (out->end(), b.getReadPointer (0), b.getReadPointer (0) + 512);
                    if (each) each (p);
                }
            };
            auto stop = [&]
            {
                head.playing = false;
                juce::AudioBuffer<float> b (2, 512);
                b.clear();
                fl->processBlock (b, mm);
            };
            auto snr = [] (const std::vector<float>& got, const std::vector<float>& want, size_t from, size_t to)
            {
                double sig = 0, err = 0;
                for (size_t i = from; i < juce::jmin (to, got.size(), want.size()); ++i) { sig += want[i] * want[i]; err += (want[i] - got[i]) * (want[i] - got[i]); }
                return 10 * std::log10 (sig / juce::jmax (err, 1e-20));
            };

            fl->engine.armTransfer (sr, 2);
            play (at, end, at, nullptr);
            stop();
            check (fl->engine.waitUntilIdle (30000) && fl->engine.hasTake() && fl->engine.getTakeStart() == at, "the recording is placed where it played (samples)", (double) fl->engine.getTakeStart());
            auto edited = fl->engine.getNotes();
            for (auto& n : edited) n.pitchOffset += 2.0f;
            fl->engine.setNotes (edited);
            check (fl->engine.waitUntilIdle (30000), "the pitch edit is rendered", 1.0);
            const auto rendered = fl->engine.getRenderedCopy()[0];

            std::vector<float> out;
            play (at, end, at, &out);
            stop();
            check (snr (out, rendered, 0, rendered.size()) > 60.0 && fl->engine.isReplacingInput(), "with the clip in place you hear the edited vocal (SNR dB)", snr (out, rendered, 0, rendered.size()));

            out.clear();
            play (at, end, -1, &out);
            stop();
            double leftover = 0;
            for (size_t i = (size_t) (0.5 * sr); i < out.size(); ++i) leftover = juce::jmax (leftover, (double) std::abs (out[i]));
            check (leftover == 0.0 && ! fl->engine.isReplacingInput(), "with the clip muted NoteForge makes no sound of its own (peak)", leftover);

            out.clear();
            play (at, end, at, &out);
            stop();
            check (fl->engine.isReplacingInput() && snr (out, rendered, (size_t) (1.0 * sr), rendered.size()) > 60.0, "unmuting brings the edited vocal back (SNR dB)", snr (out, rendered, (size_t) (1.0 * sr), rendered.size()));

            const juce::int64 moved = at + (juce::int64) (0.75 * sr);
            out.clear();
            play (at, end, moved, &out, [&] (juce::int64 p)
            {
                if (p > at + (juce::int64) sr && ! fl->engine.wantsSync() && fl->engine.getTakeStart() == at)
                    for (int w = 0; w < 200 && ! fl->engine.wantsSync(); ++w) juce::Thread::sleep (10);
            });
            double early = 0;
            for (size_t i = (size_t) (0.25 * sr); i < (size_t) (0.7 * sr); ++i) early = juce::jmax (early, (double) std::abs (out[i]));
            check (early == 0.0, "after moving the clip later, nothing plays at the old spot (peak)", early);
            for (int w = 0; w < 1000 && fl->engine.getTakeStart() == at; ++w) juce::Thread::sleep (10);
            stop();
            check (std::abs (fl->engine.getTakeStart() - moved) < 64, "NoteForge finds the moved clip by itself (samples off)", (double) (fl->engine.getTakeStart() - moved));
            out.clear();
            play (moved, moved + (juce::int64) clip.size(), moved, &out);
            stop();
            check (fl->engine.isReplacingInput() && snr (out, rendered, (size_t) (1.0 * sr), rendered.size()) > 30.0, "  and the edited vocal plays at the new spot (SNR dB)", snr (out, rendered, (size_t) (1.0 * sr), rendered.size()));
            fl->setPlayHead (nullptr);
        }
    }
    std::printf ("== the audio callback never allocates memory (crackle guard)\n");
    {
        struct PH : juce::AudioPlayHead
        {
            juce::int64 pos = 0; bool playing = false;
            juce::Optional<PositionInfo> getPosition() const override
            {
                PositionInfo i; i.setIsPlaying (playing); i.setTimeInSamples (pos); i.setBpm (120.0); return i;
            }
        };
        // breathy input: sung notes with loud breaths in between
        std::vector<RealNote> breathy { { 0.2, 0.8, 57.4f, false, 0, 1 }, { 1.6, 0.8, 61.3f, false, 2, 0 }, { 3.0, 0.8, 64.2f, false, 0, 0 } };
        auto v = synthRealVoice (sr, breathy, 4.0, 3);
        std::mt19937 rng (11);
        std::normal_distribution<float> g (0.0f, 1.0f);
        float lpf = 0.0f;
        for (double b0 : { 1.05, 2.45 })
            for (int i = (int) (b0 * sr); i < (int) ((b0 + 0.45) * sr); ++i)
            {
                lpf = 0.7f * lpf + 0.3f * g (rng);
                const float env = (float) std::sin (juce::MathConstants<double>::pi * (i - b0 * sr) / (0.45 * sr));
                v[(size_t) i] += 0.08f * lpf * env;
            }
        writeWav (outDir.getChildFile ("30_breathy_in.wav"), v, sr);

        auto proc2 = std::make_unique<NoteForgeProcessor>();
        proc2->setPlayConfigDetails (2, 2, sr, 256);
        proc2->prepareToPlay (sr, 256);
        PH ph;
        proc2->setPlayHead (&ph);
        juce::MidiBuffer m;
        auto run = [&] (const char* label, bool playing, std::vector<float>* collect)
        {
            int allocs = 0;
            for (size_t i = 0; i + 256 <= v.size(); i += 256)
            {
                ph.playing = playing;
                ph.pos = (juce::int64) i;
                juce::AudioBuffer<float> b (2, 256);
                for (int ch = 0; ch < 2; ++ch) b.copyFrom (ch, 0, v.data() + i, 256);
                const bool track = i > 20 * 256; // skip warm-up
                gAudioThreadAllocs = 0;
                gTrackAllocs = track;
                proc2->processBlock (b, m);
                gTrackAllocs = false;
                allocs += gAudioThreadAllocs.load();
                if (collect) collect->insert (collect->end(), b.getReadPointer (0), b.getReadPointer (0) + 256);
            }
            check (allocs == 0, (std::string ("  ") + label + ": allocations in the audio callback").c_str(), allocs);
        };
        auto setParam = [&] (const char* id, float v01) { if (auto* p = proc2->params.getParameter (id)) p->setValueNotifyingHost (v01); };
        setParam ("mode", 1.0f);
        if (auto* p = proc2->params.getParameter ("retune")) p->setValueNotifyingHost (p->convertTo0to1 (140.0f));
        setParam ("liveEngine", 1.0f); // high quality, as in the user's recording
        proc2->updateLatency();
        std::vector<float> hq;
        run ("live high quality, 140 ms", false, &hq);
        setParam ("liveEngine", 0.0f);
        proc2->updateLatency();
        run ("live low latency", false, nullptr);
        setParam ("mode", 0.0f);
        proc2->updateLatency();
        proc2->engine.loadTakeBlocking (v, sr, 0);
        auto en = proc2->engine.getNotes();
        for (auto& n : en) n.pitchOffset = 1.0f;
        proc2->engine.setNotes (en);
        proc2->engine.renderBlocking();
        run ("edit-mode playback", true, nullptr);
        proc2->setPlayHead (nullptr);

        // breaths through the high-quality engine at 140 ms / 100 %: no buzz, no crackle
        const int lat = proc2->liveTuner.latencySamples (false);
        std::vector<float> al (hq.begin() + juce::jmin ((size_t) lat, hq.size()), hq.end());
        al.resize (v.size(), 0.0f);
        writeWav (outDir.getChildFile ("31_breathy_live_hq_140ms.wav"), al, sr);
        const auto art = artifactStats (v, al, sr);
        std::printf ("  breath frames %d, turned buzzy %d, crackle frames %d, clicks in %d out %d\n", art.breathFrames, art.buzzInBreath,
                     art.staticFrames, countClicks (v, sr, 0.0, 4.0), countClicks (al, sr, 0.0, 4.0));
        check (art.buzzInBreath == 0, "  breaths stay breaths (no buzz)", art.buzzInBreath);
        check (countClicks (al, sr, 0.0, 4.0) <= countClicks (v, sr, 0.0, 4.0) + 1, "  no added clicks", countClicks (al, sr, 0.0, 4.0));
    }

        std::unique_ptr<juce::AudioProcessorEditor> ed (proc->createEditor());
        ed->setSize (1320, 800);
        auto write = [&] (const char* name)
        {
            auto img = ed->createComponentSnapshot (ed->getLocalBounds());
            juce::PNGImageFormat png;
            juce::FileOutputStream fos (outDir.getChildFile (name));
            fos.setPosition (0); fos.truncate();
            png.writeImageToStream (img, fos);
            std::printf ("  wrote %s\n", name);
        };
        write ("ui_full_edit.png");
        if (auto* prm = proc->params.getParameter ("mode")) prm->setValueNotifyingHost (1.0f);
        proc->updateLatency();
        check (proc->getLatencySamples() == proc->liveTuner.latencySamples (true) && proc->getLatencySamples() < 0.01 * sr, "live mode (recording engine) reports a small latency (samples)", proc->getLatencySamples());
        if (auto* eng = proc->params.getParameter ("liveEngine")) eng->setValueNotifyingHost (1.0f);
        proc->updateLatency();
        check (proc->getLatencySamples() == proc->liveTuner.latencySamples (false), "mixing engine reports its larger latency (samples)", proc->getLatencySamples());
        if (auto* eng = proc->params.getParameter ("liveEngine")) eng->setValueNotifyingHost (0.0f);
        proc->updateLatency();
        for (int i = 0; i < 40; ++i)
        {
            for (int ch = 0; ch < 2; ++ch)
                buf.copyFrom (ch, 0, x.data() + (size_t) (i * 512 + (int) (0.85 * sr)), 512);
            proc->processBlock (buf, midi);
        }
        juce::MessageManager::getInstance()->runDispatchLoopUntil (300);
        write ("ui_full_live.png");
        // bypassed: only the grey (sung) line keeps going
        if (auto* bp = proc->params.getParameter ("liveBypass")) bp->setValueNotifyingHost (1.0f);
        for (int i = 40; i < 120; ++i)
        {
            for (int ch = 0; ch < 2; ++ch)
                buf.copyFrom (ch, 0, x.data() + (size_t) (i * 512 + (int) (0.85 * sr)) % (x.size() - 600), 512);
            proc->processBlock (buf, midi);
        }
        juce::MessageManager::getInstance()->runDispatchLoopUntil (300);
        write ("ui_full_live_bypassed.png");

        // reference tuning: the parameter, typed values and the knob's Hz / cents display
        check (std::abs (NoteForgeProcessor::parseTuningText ("432 Hz") - refHzToCents (432.0f)) < 0.01f
                   && std::abs (NoteForgeProcessor::parseTuningText ("A4 = 442") - refHzToCents (442.0f)) < 0.01f
                   && std::abs (NoteForgeProcessor::parseTuningText ("-31.8 c") + 31.8f) < 0.01f
                   && std::abs (NoteForgeProcessor::parseTuningText ("+8 cents") - 8.0f) < 0.01f
                   && NoteForgeProcessor::parseTuningText ("1000 Hz") == maxRefCents,
               "reference tuning accepts Hz or cents", NoteForgeProcessor::parseTuningText ("432 Hz"));
        if (auto* bp = proc->params.getParameter ("liveBypass")) bp->setValueNotifyingHost (0.0f);
        if (auto* tp = proc->params.getParameter ("tuning"))
        {
            check (proc->getTuningCents() == 0.0f && proc->currentScale().refCents == 0.0f, "reference tuning defaults to 440 Hz", proc->getTuningCents());
            tp->setValueNotifyingHost (tp->convertTo0to1 (refHzToCents (432.0f)));
            check (std::abs (proc->currentScale().refCents - refHzToCents (432.0f)) < 0.02f, "reference tuning reaches the tuner", proc->currentScale().refCents);
            check (tp->getText (tp->getValue(), 64).contains ("432.00 Hz"), ("host shows the tuning: " + tp->getText (tp->getValue(), 64)).toRawUTF8(), 1.0);
        }
        for (int i = 120; i < 160; ++i)
        {
            for (int ch = 0; ch < 2; ++ch)
                buf.copyFrom (ch, 0, x.data() + (size_t) (i * 512 + (int) (0.85 * sr)) % (x.size() - 600), 512);
            proc->processBlock (buf, midi);
        }
        juce::MessageManager::getInstance()->runDispatchLoopUntil (300);
        write ("ui_full_live_432.png");
        if (auto* prm = proc->params.getParameter ("mode")) prm->setValueNotifyingHost (0.0f);
        proc->updateLatency();
        juce::MessageManager::getInstance()->runDispatchLoopUntil (300);
        write ("ui_full_edit_432.png");
        proc->uiState.setProperty ("tuningUnit", "cents", nullptr);
        juce::MessageManager::getInstance()->runDispatchLoopUntil (300);
        write ("ui_full_edit_432_cents.png");
        // saved with the project, like every other setting
        {
            juce::MemoryBlock mb;
            proc->getStateInformation (mb);
            auto reloaded = std::make_unique<NoteForgeProcessor>();
            reloaded->setStateInformation (mb.getData(), (int) mb.getSize());
            check (std::abs (reloaded->getTuningCents() - refHzToCents (432.0f)) < 0.02f
                       && reloaded->uiState.getProperty ("tuningUnit").toString() == "cents",
                   "reference tuning and its unit are saved with the project", reloaded->getTuningCents());
        }

        // polyphonic take: piano chords, the E of the first chord moved down to E flat
        if (auto* tp = proc->params.getParameter ("tuning")) tp->setValueNotifyingHost (tp->convertTo0to1 (0.0f));
        proc->uiState.setProperty ("tuningUnit", "hz", nullptr);
        {
            std::vector<float> chords ((size_t) (4.2 * sr), 0.0f);
            PianoSynth pno;
            pno.prepare (sr);
            struct PN { double t, d; int m; };
            const PN sc[] = { { 0.2, 1.5, 48 }, { 0.2, 1.5, 60 }, { 0.2, 1.5, 64 }, { 0.2, 1.5, 67 },
                              { 2.0, 1.8, 53 }, { 2.0, 1.8, 65 }, { 2.0, 1.8, 69 }, { 2.0, 1.8, 72 } };
            for (int i = 0; i < (int) chords.size(); i += 32)
            {
                const double t0 = (double) i / sr, t1 = (double) (i + 32) / sr;
                for (auto& p : sc)
                {
                    if (p.t >= t0 && p.t < t1) pno.noteOn (p.m, 0.8f);
                    if (p.t + p.d >= t0 && p.t + p.d < t1) pno.noteOff (p.m);
                }
                float* ch[] = { chords.data() + i };
                pno.render (ch, 1, juce::jmin (32, (int) chords.size() - i));
            }
            // doubled-root voicings: a higher sensitivity finds the inner notes too
            proc->engine.setPolyphonic (true);
            proc->engine.setPolySensitivity (0.75f);
            proc->engine.loadTakeBlocking (chords, sr, 0);
            auto innerNotes = [&]
            {
                int inner = 0;
                for (auto& n : proc->engine.getNotes())
                    for (int m : { 60, 64, 67, 65, 69, 72 })
                        if (std::abs (n.origCenter - (float) m) < 0.5f) { ++inner; break; }
                return inner;
            };
            proc->engine.setPolySensitivity (kPolyDefaultSensitivity);
            const int innerDefault = innerNotes();
            proc->engine.setPolySensitivity (0.75f);
            const int innerHigh = innerNotes();
            check (innerHigh >= innerDefault, "higher sensitivity finds at least as many notes doubled over the bass", innerHigh);
            check (innerHigh >= 4, "a higher sensitivity finds the notes doubled over the bass", innerHigh);
            auto ns = proc->engine.getNotes();
            const int hop = proc->engine.getAnalysis()->hop;
            for (auto& n : ns)
                if (std::abs (n.origCenter - 64.0f) < 0.5f && n.startFrame * hop < sr) { n.pitchOffset = -1.0f; n.selected = true; }
            proc->engine.setNotes (ns);
            proc->engine.renderBlocking();
            juce::MessageManager::getInstance()->runDispatchLoopUntil (600);
            write ("ui_full_edit_poly.png");

            // note assignment mode: the Assign button next to the algorithm menu
            juce::TextButton* assign = nullptr;
            for (auto* c : ed->getChildren())
                if (auto* b = dynamic_cast<juce::TextButton*> (c); b != nullptr && b->getButtonText() == "Assign") assign = b;
            check (assign != nullptr && assign->isVisible() && assign->getRight() <= ed->getWidth(), "Assign button shown for a polyphonic take", assign != nullptr);
            if (assign != nullptr)
            {
                assign->triggerClick();
                juce::MessageManager::getInstance()->runDispatchLoopUntil (400);
                check (assign->getToggleState(), "Assign button turns note assignment on", assign->getToggleState());

                // the sensitivity slider of note assignment mode: a drag is one undo step
                std::function<juce::Slider* (juce::Component*)> findSens = [&] (juce::Component* c) -> juce::Slider*
                {
                    if (auto* sl = dynamic_cast<juce::Slider*> (c); sl != nullptr && sl->getTooltip().startsWith ("Detection sensitivity"))
                        return sl;
                    for (auto* k : c->getChildren())
                        if (auto* f = findSens (k)) return f;
                    return nullptr;
                };
                auto* sens = findSens (ed.get());
                const bool sensShown = sens != nullptr && sens->isVisible() && sens->getParentComponent()->isVisible()
                                       && ed->getLocalArea (sens, sens->getLocalBounds()).getBottom() <= ed->getHeight();
                check (sensShown && std::abs (sens->getValue() - 75.0) < 0.5, "sensitivity slider shown in note assignment, at the take's value",
                       sens != nullptr ? sens->getValue() : -1.0);
                if (sens != nullptr)
                {
                    const auto before = proc->engine.getNotes().size();
                    sens->onDragStart();
                    sens->setValue (90.0, juce::sendNotificationSync);
                    sens->setValue (100.0, juce::sendNotificationSync);
                    sens->onDragEnd();
                    check (proc->engine.getPolySensitivity() == 1.0f && proc->engine.getNotes().size() >= before, "dragging the slider shows more notes",
                           (double) proc->engine.getNotes().size());
                    proc->engine.undo();
                    juce::MessageManager::getInstance()->runDispatchLoopUntil (200);
                    check (proc->engine.getPolySensitivity() == 0.75f && std::abs (sens->getValue() - 75.0) < 0.5 && proc->engine.getNotes().size() == before,
                           "one undo takes back the whole slider drag", sens->getValue());
                }
                write ("ui_full_edit_poly_assign.png");
                assign->triggerClick();
                juce::MessageManager::getInstance()->runDispatchLoopUntil (200);
            }
        }
        ed.reset();
    }
#endif

#if NOTEFORGE_UI_SNAPSHOT
    const auto vst3Path = juce::SystemStats::getEnvironmentVariable ("NF_VST3_PATH", {});
    if (vst3Path.isNotEmpty())
    {
        std::printf ("== load built VST3 through a VST3 host\n");
        juce::VST3PluginFormat fmt;
        juce::OwnedArray<juce::PluginDescription> found;
        fmt.findAllTypesForFile (found, vst3Path);
        check (found.size() == 1, "VST3 module exposes one plugin", found.size());
        if (found.size() == 1)
        {
            std::printf ("  found: %s by %s (%s)\n", found[0]->name.toRawUTF8(), found[0]->manufacturerName.toRawUTF8(), found[0]->category.toRawUTF8());
            juce::String err;
            auto inst = fmt.createInstanceFromDescription (*found[0], sr, 512, err);
            check (inst != nullptr, ("plugin instantiated " + err).toRawUTF8(), inst != nullptr);
            if (inst != nullptr)
            {
                inst->setPlayConfigDetails (2, 2, sr, 512);
                inst->prepareToPlay (sr, 512);
                check (inst->getLatencySamples() == 0, "host sees zero latency in edit mode", inst->getLatencySamples());
                juce::AudioBuffer<float> b (2, 512);
                juce::MidiBuffer m;
                bool finite = true;
                double energy = 0;
                for (int blk = 0; blk < (int) (x.size() / 512); ++blk)
                {
                    for (int ch = 0; ch < 2; ++ch) b.copyFrom (ch, 0, x.data() + blk * 512, 512);
                    inst->processBlock (b, m);
                    for (int ch = 0; ch < 2; ++ch)
                        for (int i = 0; i < 512; ++i) { const float v = b.getSample (ch, i); finite &= std::isfinite (v); energy += v * v; }
                }
                check (finite && energy > 1.0, "processes audio (finite, non-silent output)", energy);
                juce::MemoryBlock st;
                inst->getStateInformation (st);
                inst->setStateInformation (st.getData(), (int) st.getSize());
                check (st.getSize() > 0, "state save/restore through the host (bytes)", (double) st.getSize());
                std::unique_ptr<juce::AudioProcessorEditor> ed (inst->createEditorIfNeeded());
                check (ed != nullptr, "editor opens inside the host", ed != nullptr);
                if (ed != nullptr)
                    std::printf ("  editor size %dx%d\n", ed->getWidth(), ed->getHeight());
                ed.reset();
                inst->releaseResources();
            }
        }
    }
#endif

    std::printf ("\n%s (%d failure%s)\n", failures == 0 ? "ALL PASSED" : "FAILURES", failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------
// NF_REAL_WAV=<file>: analyse a real recording, render typical edits and report glitches.
static int realRecordingReport (const juce::File& wav, const juce::File& outDir)
{
    outDir.createDirectory();
    double sr = 44100.0;
    std::printf ("== real recording\n");
    auto chans = readAudioFile (wav, sr);
    if (chans.empty()) { std::printf ("  could not read file\n"); return 1; }
    std::vector<float> x (chans[0].size(), 0.0f);
    for (auto& c : chans) for (size_t i = 0; i < x.size(); ++i) x[i] += c[i] / (float) chans.size();

    float peak = 0; double dc = 0; int clipped = 0;
    for (float v : x) { peak = juce::jmax (peak, std::abs (v)); dc += v; if (std::abs (v) > 0.999f) ++clipped; }
    dc /= (double) x.size();
    std::printf ("  peak %.1f dBFS, DC %.5f, clipped samples %d\n", 20 * std::log10 (peak + 1e-9), dc, clipped);
    if (chans.size() == 2)
    {
        double d = 0, s = 0;
        for (size_t i = 0; i < x.size(); ++i) { d += std::pow (chans[0][i] - chans[1][i], 2); s += x[i] * x[i]; }
        std::printf ("  stereo difference: %.1f dB below the mono mix\n", 10 * std::log10 ((s + 1e-12) / (d + 1e-12)));
    }

    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    const auto res = analyzeTake (x.data(), (int) x.size(), sr);
    std::printf ("  analysis took %.0f ms\n", juce::Time::getMillisecondCounterHiRes() - t0);
    const auto& a = res.analysis;
    int voiced = 0, jumps = 0, inNoteUnvoiced = 0, inNote = 0;
    std::vector<float> rmsDb;
    for (int k = 0; k < a.numFrames(); ++k)
    {
        rmsDb.push_back (20.0f * std::log10 (a.rms[(size_t) k] + 1e-9f));
        if (! a.voiced[(size_t) k]) continue;
        ++voiced;
        if (k > 0 && a.voiced[(size_t) k - 1] && std::abs (a.midi[(size_t) k] - a.midi[(size_t) k - 1]) > 3.0f) ++jumps;
    }
    for (auto& n : res.notes)
        for (int k = n.startFrame; k < n.endFrame; ++k) { ++inNote; if (! a.voiced[(size_t) k]) ++inNoteUnvoiced; }
    std::sort (rmsDb.begin(), rmsDb.end());
    std::printf ("  noise floor (10th pct frame level) %.1f dBFS, loud (90th pct) %.1f dBFS\n",
                 rmsDb[rmsDb.size() / 10], rmsDb[rmsDb.size() * 9 / 10]);
    std::printf ("  voiced frames %.1f%%, pitch jumps >3 st between frames: %d, unvoiced frames inside notes: %d of %d\n",
                 100.0 * voiced / a.numFrames(), jumps, inNoteUnvoiced, inNote);
    if (auto dump = juce::SystemStats::getEnvironmentVariable ("NF_REAL_DUMP", {}); dump.isNotEmpty())
    {
        const double d0 = dump.upToFirstOccurrenceOf (",", false, false).getDoubleValue();
        const double d1 = dump.fromFirstOccurrenceOf (",", false, false).getDoubleValue();
        for (int k = (int) (d0 * sr / a.hop); k < (int) (d1 * sr / a.hop) && k < a.numFrames(); ++k)
            std::printf ("    %.3fs v%d midi %6.2f rawHz %7.2f (%6.2f st) aper %.3f rms %.4f\n", k * a.hop / sr, a.voiced[(size_t) k],
                         a.midi[(size_t) k], a.rawHz[(size_t) k], a.rawHz[(size_t) k] > 0 ? hzToMidi (a.rawHz[(size_t) k]) : 0.0f,
                         a.aperiodicity[(size_t) k], a.rms[(size_t) k]);
    }
    {
        // live-tracker periodicity statistics on this voice: sung frames vs unpitched (breath/noise) frames
        PitchDetector det;
        det.prepare (sr, LiveTuner::autoRangeHz);
        int bins[2][6] = {}; int counts[2] = {};
        const float edges[] = { 0.05f, 0.10f, 0.15f, 0.20f, 0.30f };
        for (int k = 4; k < a.numFrames(); ++k)
        {
            const int s0 = k * a.hop - det.samplesNeeded();
            if (s0 < 0 || s0 + det.samplesNeeded() >= (int) x.size()) continue;
            const auto r = det.analyze (x.data() + s0);
            if (r.aperiodicity >= 0.2f || r.aperiodicity2 < 0.0f || r.rms < 0.002f) continue;
            const int cls = a.voiced[(size_t) k] ? 0 : 1;
            int b = 0; while (b < 5 && r.aperiodicity2 >= edges[b]) ++b;
            ++bins[cls][b]; ++counts[cls];
        }
        {
            // frame-to-frame pitch wander on sung (offline-voiced) frames, live detector
            float prevM = 0; int jc = 0; int jb[4] = {};
            for (int k = 4; k < a.numFrames(); ++k)
            {
                const int s0 = k * a.hop - det.samplesNeeded();
                if (s0 < 0 || s0 + det.samplesNeeded() >= (int) x.size()) { prevM = 0; continue; }
                const auto r = det.analyze (x.data() + s0);
                const float mm = (a.voiced[(size_t) k] && r.aperiodicity < 0.3f && r.freqHz > 0) ? hzToMidi (r.freqHz) : 0.0f;
                if (mm > 0 && prevM > 0) { const float d = std::abs (mm - prevM); ++jc; ++jb[d < 0.1f ? 0 : d < 0.2f ? 1 : d < 0.4f ? 2 : 3]; }
                prevM = mm;
            }
            if (jc) std::printf ("  sung pitch wander per frame: <0.1st %.1f%%  <0.2 %.1f%%  <0.4 %.1f%%  >=0.4 %.1f%%\n",
                                 100.0 * jb[0] / jc, 100.0 * jb[1] / jc, 100.0 * jb[2] / jc, 100.0 * jb[3] / jc);
        }
        for (int cls = 0; cls < 2; ++cls)
        {
            std::printf ("  2-period check, %s frames (%d):", cls == 0 ? "sung" : "breath/noise", counts[cls]);
            const char* lab[] = { "<.05", "<.10", "<.15", "<.20", "<.30", ">=.30" };
            for (int b = 0; b < 6; ++b) std::printf (" %s %.1f%%", lab[b], counts[cls] ? 100.0 * bins[cls][b] / counts[cls] : 0.0);
            std::printf ("\n");
        }
    }
    std::printf ("  %d notes detected:\n", (int) res.notes.size());
    int printed = 0;
    for (auto& n : res.notes)
    {
        const double s0 = n.outStart / sr, s1 = n.outEnd / sr;
        float lo = 200, hi = -200;
        for (int k = n.startFrame; k < n.endFrame; ++k)
            if (a.voiced[(size_t) k]) { lo = juce::jmin (lo, a.midi[(size_t) k]); hi = juce::jmax (hi, a.midi[(size_t) k]); }
        double lv = 0; int lc = 0;
        for (int k = n.startFrame; k < n.endFrame; ++k) { lv += a.rms[(size_t) k]; ++lc; }
        if (printed++ < 200)
            std::printf ("    %6.2f-%6.2fs  %-4s %+4.0fc  range %5.1f st  level %5.1f dBFS\n", s0, s1, midiToName (n.origCenter).c_str(),
                         (n.origCenter - std::round (n.origCenter)) * 100.0f, hi - lo, 20 * std::log10 (lv / juce::jmax (1, lc) + 1e-9));
    }

    std::vector<std::pair<double, double>> spans;
    for (auto& n : res.notes)
        if ((n.outEnd - n.outStart) / sr > 0.2) spans.push_back ({ n.outStart / sr + 0.05, n.outEnd / sr - 0.05 });
    const double total = x.size() / sr;
    const auto base = glitchStats (x, sr, spans);
    const int clicksIn = countClicks (x, sr, 0.0, total);
    std::printf ("  %-26s roughness %.3f  pitch-jumps %5.1f%%  level-jumps %5.1f%%  max-step %4.1f dB  clicks %d\n", "original",
                 base.roughness, base.pitchJumps, base.levelJumps, base.maxLevelJumpDb, clicksIn);

    // transitions between touching notes: abrupt pitch steps that the original does not have
    auto transitionSteps = [&] (const std::vector<float>& y)
    {
        const auto ya = analyzeTake (y.data(), (int) y.size(), sr).analysis;
        int bad = 0, total = 0;
        for (size_t i = 1; i < res.notes.size(); ++i)
        {
            if (res.notes[i - 1].endFrame != res.notes[i].startFrame) continue;
            ++total;
            const int b = res.notes[i].startFrame;
            float stepIn = 0, stepOut = 0;
            for (int k = b - 10; k <= b + 10; ++k)
            {
                if (k < 1 || k >= a.numFrames() || k >= ya.numFrames()) continue;
                if (a.voiced[(size_t) k] && a.voiced[(size_t) k - 1]) stepIn = juce::jmax (stepIn, std::abs (a.midi[(size_t) k] - a.midi[(size_t) k - 1]));
                if (ya.voiced[(size_t) k] && ya.voiced[(size_t) k - 1]) stepOut = juce::jmax (stepOut, std::abs (ya.midi[(size_t) k] - ya.midi[(size_t) k - 1]));
            }
            if (stepOut > stepIn + 0.35f) ++bad;
        }
        return std::make_pair (bad, total);
    };

    struct Case { const char* name; std::function<void (std::vector<Note>&)> edit; };
    const std::vector<Case> cases {
        { "no edit", [] (std::vector<Note>&) {} },
        { "correct pitch 100/50", [] (std::vector<Note>& v) { for (auto& n : v) n.selected = true; correctPitch (v, 1.0f, 0.5f, nullptr); } },
        { "all notes +2 st", [] (std::vector<Note>& v) { for (auto& n : v) n.pitchOffset += 2.0f; } },
        { "all notes -2 st", [] (std::vector<Note>& v) { for (auto& n : v) n.pitchOffset -= 2.0f; } },
        { "vibrato flattened", [] (std::vector<Note>& v) { for (auto& n : v) n.modScale = 0.0f; } },
        { "formant +2", [] (std::vector<Note>& v) { for (auto& n : v) n.formant = 2.0f; } },
    };
    std::vector<const float*> ins;
    for (auto& c : chans) ins.push_back (c.data());
    int idx = 0;
    for (auto& cs : cases)
    {
        auto e = res.notes;
        cs.edit (e);
        std::vector<std::vector<float>> outs;
        renderTake (ins, a, e, outs);
        std::vector<float> y (outs[0].size(), 0.0f);
        for (auto& c : outs) for (size_t i = 0; i < y.size(); ++i) y[i] += c[i] / (float) outs.size();
        const auto g = glitchStats (y, sr, spans);
        const auto tr = transitionSteps (y);
        std::printf ("  %-26s roughness %.3f  pitch-jumps %5.1f%%  level-jumps %5.1f%%  max-step %4.1f dB  clicks %d  new steps at transitions %d/%d\n", cs.name,
                     g.roughness, g.pitchJumps, g.levelJumps, g.maxLevelJumpDb, countClicks (y, sr, 0.0, total), tr.first, tr.second);
        writeWav (outDir.getChildFile ("edit" + juce::String (idx++) + "_" + juce::String (cs.name).replaceCharacters (" /%+", "___p") + ".wav"), y, sr);
    }

    for (bool lowLat : { true, false })
    {
        LiveTuner tuner;
        tuner.prepare (sr, LiveTuner::autoRangeHz);
        LiveTuner::Params p;
        p.scale = Scale::fromPreset (0, 0);
        p.retuneMs = (float) juce::SystemStats::getEnvironmentVariable ("NF_REAL_RETUNE", "20").getDoubleValue();
        p.lowLatency = lowLat;
        std::vector<float> y (x.size());
        for (size_t i = 0; i < x.size(); i += 512)
            tuner.process (x.data() + i, y.data() + i, (int) juce::jmin ((size_t) 512, x.size() - i), p);
        const int lat = tuner.latencySamples (lowLat);
        std::vector<float> al (y.begin() + lat, y.end());
        al.resize (x.size(), 0.0f);
        const auto g = glitchStats (al, sr, spans);
        std::printf ("  live %-21s roughness %.3f  pitch-jumps %5.1f%%  level-jumps %5.1f%%  max-step %4.1f dB  clicks %d\n",
                     lowLat ? "low latency" : "high quality", g.roughness, g.pitchJumps, g.levelJumps, g.maxLevelJumpDb,
                     countClicks (al, sr, 0.0, total));
        const auto art = artifactStats (x, al, sr);
        if (auto sd = juce::SystemStats::getEnvironmentVariable ("NF_STATIC_DUMP", {}); sd.isNotEmpty())
        {
            const double d0 = sd.upToFirstOccurrenceOf (",", false, false).getDoubleValue(), d1 = sd.fromFirstOccurrenceOf (",", false, false).getDoubleValue();
            const auto ai = analyzeTake (x.data(), (int) x.size(), sr).analysis;
            const int hop = ai.hop;
            for (int k = (int) (d0 * sr / hop); k < (int) (d1 * sr / hop); ++k)
            {
                double hi = 0, ho = 0, ri = 0, ro = 0, maxJump = 0;
                for (int i = k * hop - hop; i < k * hop + hop; ++i)
                {
                    if (i < 1 || i >= (int) x.size()) continue;
                    hi += std::pow (x[(size_t) i] - x[(size_t) i - 1], 2); ho += std::pow (al[(size_t) i] - al[(size_t) i - 1], 2);
                    ri += x[(size_t) i] * x[(size_t) i]; ro += al[(size_t) i] * al[(size_t) i];
                    maxJump = juce::jmax (maxJump, (double) std::abs (al[(size_t) i] - al[(size_t) i - 1]));
                }
                std::printf ("      %.3fs in: v%d %5.2f st aper %.2f lvl %5.1f dB hf %5.1f | out: lvl %5.1f dB hf %5.1f maxjump %.4f\n", k * hop / sr,
                             ai.voiced[(size_t) k], ai.midi[(size_t) k], ai.aperiodicity[(size_t) k], 10 * std::log10 (ri / (2 * hop) + 1e-12),
                             10 * std::log10 (hi / (2 * hop) + 1e-12), 10 * std::log10 (ro / (2 * hop) + 1e-12), 10 * std::log10 (ho / (2 * hop) + 1e-12), maxJump);
            }
        }
        std::printf ("    retune %.0f ms: breath frames %d, breath turned buzzy %d, static/crackle frames %d of %d, late grains %d\n", p.retuneMs,
                     art.breathFrames, art.buzzInBreath, art.staticFrames, art.frames, tuner.lateGrains.load());
        if (! art.worst.empty())
        {
            std::printf ("    static at:");
            for (double t : art.worst) std::printf (" %.2fs", t);
            std::printf ("\n");
        }
        writeWav (outDir.getChildFile (lowLat ? "live_lowlatency.wav" : "live_highquality.wav"), al, sr);
    }

    // editor screenshots: the whole take and a few close-ups
    auto snapshot = [&] (int s0, int s1, const juce::String& name)
    {
        Engine eng;
        std::vector<float> part (x.begin() + s0, x.begin() + s1);
        eng.loadTakeBlocking (part, sr, 0);
        eng.renderBlocking();
        EditorState es;
        NoteEditor ed (eng, es);
        ed.setSize (1600, 700);
        ed.zoomToFit();
        auto img = ed.createComponentSnapshot (ed.getLocalBounds());
        juce::PNGImageFormat png;
        auto f = outDir.getChildFile (name);
        f.deleteFile();
        juce::FileOutputStream fos (f);
        png.writeImageToStream (img, fos);
    };
    snapshot (0, (int) x.size(), "editor_full.png");
    const int win = (int) (8.0 * sr);
    for (int i = 0; i < 3; ++i)
    {
        const int s0 = (int) ((double) i / 3.0 * (double) juce::jmax (0, (int) x.size() - win));
        snapshot (s0, juce::jmin ((int) x.size(), s0 + win), "editor_part" + juce::String (i + 1) + ".png");
        std::printf ("  editor_part%d.png = %.1f-%.1f s\n", i + 1, s0 / sr, (s0 + win) / sr);
    }
    return 0;
}
