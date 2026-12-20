#include "NoteModel.h"
#include <algorithm>
#include <cmath>

namespace nf
{
float Analysis::midiAtFrame (double frame) const
{
    if (midi.empty())
        return 0.0f;
    const int k0 = std::clamp ((int) std::floor (frame), 0, numFrames() - 1);
    const int k1 = std::min (k0 + 1, numFrames() - 1);
    const float t = (float) std::clamp (frame - k0, 0.0, 1.0);
    const bool v0 = voiced[(size_t) k0] != 0, v1 = voiced[(size_t) k1] != 0;
    if (v0 && v1)
        return midi[(size_t) k0] + (midi[(size_t) k1] - midi[(size_t) k0]) * t;
    if (v0) return midi[(size_t) k0];
    if (v1) return midi[(size_t) k1];
    return 0.0f;
}

// ---------------------------------------------------------------- TimeMap
bool isCutApart (const Note& left, const Note& right, int hop)
{
    const double inGap = right.inStart (hop) - left.inEnd (hop), outGap = right.outStart - left.outEnd;
    return inGap >= 0.0 && inGap <= 4.0 * hop && outGap >= inGap + 2.0 * hop;
}

void TimeMap::build (const std::vector<Note>& notes, int hop, int numSamples)
{
    in.clear();
    out.clear();
    holds.clear();
    auto push = [this] (double i, double o)
    {
        if (! in.empty())
        {
            i = std::max (i, in.back());
            o = std::max (o, out.back());
            if (i == in.back() && o == out.back())
                return;
        }
        in.push_back (i);
        out.push_back (o);
    };
    push (0.0, 0.0);
    for (size_t i = 0; i < notes.size(); ++i)
    {
        const auto& n = notes[i];
        if (i > 0 && isCutApart (notes[i - 1], n, hop))
        {
            // whatever little audio lay between them keeps its speed, split around the silence
            const auto& p = notes[i - 1];
            const double half = (n.inStart (hop) - p.inEnd (hop)) * 0.5;
            push (p.inEnd (hop) + half, p.outEnd + half);
            push (p.inEnd (hop) + half, n.outStart - half);
            holds.push_back ({ p.outEnd + half, n.outStart - half });
        }
        push (n.inStart (hop), n.outStart);
        push (n.inEnd (hop), n.outEnd);
    }
    push ((double) numSamples, (double) numSamples);
}

static double mapPiecewise (const std::vector<double>& from, const std::vector<double>& to, double x)
{
    if (from.size() < 2)
        return x;
    if (x <= from.front())
        return to.front() + (x - from.front());
    if (x >= from.back())
        return to.back() + (x - from.back());
    auto it = std::upper_bound (from.begin(), from.end(), x);
    size_t j = (size_t) (it - from.begin()) - 1;
    // skip zero-width source segments
    while (j + 1 < from.size() && from[j + 1] == from[j])
        ++j;
    if (j + 1 >= from.size())
        return to.back();
    const double span = from[j + 1] - from[j];
    return to[j] + (x - from[j]) * (to[j + 1] - to[j]) / span;
}

double TimeMap::toOutput (double s) const { return mapPiecewise (in, out, s); }
double TimeMap::toInput (double s) const { return mapPiecewise (out, in, s); }

double TimeMap::holdEndAt (double s) const
{
    for (auto& h : holds)
        if (s >= h.first && s < h.second)
            return h.second;
    return -1.0;
}

bool TimeMap::overlapsHold (double a, double b) const
{
    for (auto& h : holds)
        if (a < h.second && b > h.first)
            return true;
    return false;
}

// ---------------------------------------------------------------- pitch decomposition
float computeCenter (const Analysis& a, int s, int e)
{
    const int len = e - s;
    const int trim = len >= 10 ? len / 10 : 0;
    double sum = 0.0, wsum = 0.0;
    for (int k = s + trim; k < e - trim; ++k)
    {
        if (! a.voicedAtFrame (k))
            continue;
        const double w = a.rms[(size_t) k] + 1.0e-6;
        sum += a.midi[(size_t) k] * w;
        wsum += w;
    }
    if (wsum <= 0.0)
    {
        for (int k = s; k < e; ++k)
            if (a.voicedAtFrame (k)) { sum += a.midi[(size_t) k]; wsum += 1.0; }
    }
    return wsum > 0.0 ? (float) (sum / wsum) : 60.0f;
}

float noteLevel (const Analysis& a, const Note& n, int k)
{
    if (n.isPoly())
    {
        const int i = std::clamp (k - n.startFrame, 0, (int) n.polyAmp.size() - 1);
        return n.polyAmp.empty() ? 0.0f : n.polyAmp[(size_t) i];
    }
    if (a.rms.empty())
        return 0.0f;
    return a.rms[(size_t) std::clamp (k, 0, a.numFrames() - 1)] / std::max (1.0e-6f, a.maxRms);
}

float polyCenter (const Note& n)
{
    // level-weighted mean pitch, ignoring the first and last tenth (attack scoops, release droop)
    const int len = (int) n.polyMidi.size();
    const int trim = len >= 10 ? len / 10 : 0;
    double sum = 0.0, wsum = 0.0;
    for (int i = trim; i < len - trim; ++i)
    {
        const float m = n.polyMidi[(size_t) i];
        if (m <= 0.0f)
            continue;
        const double w = (i < (int) n.polyAmp.size() ? n.polyAmp[(size_t) i] : 1.0f) + 1.0e-6;
        sum += m * w;
        wsum += w;
    }
    if (wsum <= 0.0)
        for (float m : n.polyMidi)
            if (m > 0.0f) { sum += m; wsum += 1.0; }
    return wsum > 0.0 ? (float) (sum / wsum) : n.origCenter;
}

std::vector<float> slowPitch (const Analysis& a, const Note& n)
{
    const int len = n.endFrame - n.startFrame;
    std::vector<float> out ((size_t) std::max (0, len), n.origCenter);
    // window of ~180 ms removes typical 4-8 Hz vibrato; it shrinks at note edges so glides stay "drift"
    const int radius = std::max (1, (int) std::lround (0.09 * a.sampleRate / a.hop));
    for (int i = 0; i < len; ++i)
    {
        const int k = n.startFrame + i;
        const int r = std::min ({ radius, i, len - 1 - i });
        double sum = 0.0;
        int cnt = 0;
        for (int j = k - r; j <= k + r; ++j)
            if (const float m = noteRawMidi (a, n, j); m > 0.0f) { sum += m; ++cnt; }
        const float own = noteRawMidi (a, n, k);
        out[(size_t) i] = cnt > 0 ? (float) (sum / cnt) : (own > 0.0f ? own : n.origCenter);
    }
    return out;
}

float editedPitch (const Analysis& a, const Note& n, const std::vector<float>& slow, int frame)
{
    if (frame < n.startFrame || frame >= n.endFrame)
        return 0.0f;
    const float p = noteRawMidi (a, n, frame);
    if (p <= 0.0f)
        return 0.0f;
    const float lp = slow[(size_t) (frame - n.startFrame)];
    const size_t i = (size_t) (frame - n.startFrame);
    const float bend = i < n.bend.size() ? n.bend[i] : 0.0f;
    return n.center() + n.driftScale * (lp - n.origCenter) + n.modScale * (p - lp) + bend;
}

RenderCurves buildCurves (const Analysis& a, const std::vector<Note>& notes)
{
    const int nf = a.numFrames();
    RenderCurves c;
    c.shift.assign ((size_t) nf, 0.0f);
    c.formant.assign ((size_t) nf, 0.0f);
    c.gain.assign ((size_t) nf, 1.0f);
    std::vector<int> owner ((size_t) nf, -1);

    // Raw per-note values, kept so boundaries can be cross-faded.
    std::vector<std::vector<float>> noteShift (notes.size());
    for (size_t i = 0; i < notes.size(); ++i)
    {
        const auto& n = notes[i];
        const auto slow = slowPitch (a, n);
        auto& sh = noteShift[i];
        sh.resize ((size_t) std::max (0, n.endFrame - n.startFrame));
        for (int k = n.startFrame; k < n.endFrame; ++k)
        {
            const float ep = editedPitch (a, n, slow, k);
            const float v = ep > 0.0f ? ep - a.midi[(size_t) k] : n.pitchOffset;
            sh[(size_t) (k - n.startFrame)] = v;
            if (k >= 0 && k < nf)
            {
                c.shift[(size_t) k] = v;
                c.formant[(size_t) k] = n.formant;
                c.gain[(size_t) k] = n.muted ? 0.0f : std::pow (10.0f, n.gainDb / 20.0f);
                owner[(size_t) k] = (int) i;
            }
        }
    }

    auto valueOf = [&] (int noteIdx, int k, int which) -> float
    {
        if (noteIdx < 0)
            return which == 2 ? 1.0f : 0.0f;
        const auto& n = notes[(size_t) noteIdx];
        if (which == 1) return n.formant;
        if (which == 2) return n.muted ? 0.0f : std::pow (10.0f, n.gainDb / 20.0f);
        const auto& sh = noteShift[(size_t) noteIdx];
        if (sh.empty()) return n.pitchOffset;
        return sh[(size_t) std::clamp (k - n.startFrame, 0, (int) sh.size() - 1)];
    };

    const int fade = std::max (2, (int) std::lround (0.022 * a.sampleRate / a.hop));
    auto cs = c; // read from raw values, write smoothed
    for (int b = 1; b < nf; ++b)
    {
        const int L = owner[(size_t) b - 1], R = owner[(size_t) b];
        if (L == R)
            continue;
        if (L >= 0 && R >= 0 && isCutApart (notes[(size_t) L], notes[(size_t) R], a.hop))
            continue; // cut apart: each note keeps its own pitch right up to its edge
        for (int k = std::max (0, b - fade); k < std::min (nf, b + fade); ++k)
        {
            const float t = (float) (k - (b - fade) + 0.5f) / (float) (2 * fade);
            const float w = t * t * (3.0f - 2.0f * t);
            for (int which = 0; which < 3; ++which)
            {
                auto& dst = which == 0 ? cs.shift : which == 1 ? cs.formant : cs.gain;
                dst[(size_t) k] = (1.0f - w) * valueOf (L, k, which) + w * valueOf (R, k, which);
            }
        }
    }
    return cs;
}

// ---------------------------------------------------------------- editing
double minNoteSamples (const Analysis& a) { return std::max (0.03 * a.sampleRate, 3.0 * a.hop); }

static bool touching (const Note& left, const Note& right, int hop)
{
    return std::abs (left.outEnd - right.outStart) < 0.5 * hop;
}

static bool hasClones (const std::vector<Note>& notes)
{
    return std::any_of (notes.begin(), notes.end(), [] (const Note& n) { return n.clone; });
}

// Runs a melodic timing edit on the notes that are not clones (clones are not part of the chain of joined
// notes), then puts the result back in place. `cloneEdit` edits the clones on their own.
template <typename MainEdit, typename CloneEdit>
static void editAroundClones (std::vector<Note>& notes, const std::vector<Note>& init, MainEdit&& mainEdit, CloneEdit&& cloneEdit)
{
    std::vector<Note> mainInit, cloneInit;
    for (const auto& n : init)
        (n.clone ? cloneInit : mainInit).push_back (n);
    std::vector<Note> mainOut = mainInit, cloneOut = cloneInit;
    mainEdit (mainOut, mainInit);
    cloneEdit (cloneOut, cloneInit);
    notes = init;
    size_t m = 0, c = 0;
    for (auto& n : notes)
        n = n.clone ? cloneOut[c++] : mainOut[m++];
}

void moveNotesInTime (std::vector<Note>& notes, const std::vector<Note>& init, double delta, const Analysis& a)
{
    if (a.poly)
    {
        movePolyNotesInTime (notes, init, delta, a);
        return;
    }
    if (hasClones (init))
    {
        editAroundClones (notes, init,
                          [&] (std::vector<Note>& o, const std::vector<Note>& i) { moveNotesInTime (o, i, delta, a); },
                          [&] (std::vector<Note>& o, const std::vector<Note>& i) { movePolyNotesInTime (o, i, delta, a); });
        return;
    }
    // Neighbours may be squeezed down to minLen; touching neighbours also stretch to follow.
    const double minLen = minNoteSamples (a);
    double lo = -1.0e18, hi = 1.0e18;
    const int count = (int) init.size();
    for (int i = 0; i < count; ++i)
    {
        if (! init[(size_t) i].selected)
            continue;
        const auto& n = init[(size_t) i];
        if (i == 0) lo = std::max (lo, -n.outStart);
        else if (! init[(size_t) i - 1].selected)
            lo = std::max (lo, (init[(size_t) i - 1].outStart + minLen) - n.outStart);
        if (i == count - 1) hi = std::min (hi, (double) a.numSamples - n.outEnd);
        else if (! init[(size_t) i + 1].selected)
            hi = std::min (hi, (init[(size_t) i + 1].outEnd - minLen) - n.outEnd);
    }
    if (lo > hi)
        return;
    delta = std::clamp (delta, lo, hi);

    notes = init;
    for (int i = 0; i < count; ++i)
    {
        if (! init[(size_t) i].selected)
            continue;
        auto& n = notes[(size_t) i];
        n.outStart += delta;
        n.outEnd += delta;
        if (i > 0 && ! init[(size_t) i - 1].selected)
        {
            auto& p = notes[(size_t) i - 1];
            if (touching (init[(size_t) i - 1], init[(size_t) i], a.hop) || p.outEnd > n.outStart)
                p.outEnd = n.outStart;
        }
        if (i + 1 < count && ! init[(size_t) i + 1].selected)
        {
            auto& q = notes[(size_t) i + 1];
            if (touching (init[(size_t) i], init[(size_t) i + 1], a.hop) || q.outStart < n.outEnd)
                q.outStart = n.outEnd;
        }
    }
}

void stretchNoteEdge (std::vector<Note>& notes, const std::vector<Note>& init, int idx, bool leftEdge,
                      double delta, const Analysis& a)
{
    if (a.poly || (idx >= 0 && idx < (int) init.size() && init[(size_t) idx].clone))
    {
        stretchPolyNoteEdge (notes, init, idx, leftEdge, delta, a);
        return;
    }
    if (hasClones (init))
    {
        int mainIdx = 0;
        for (int i = 0; i < idx; ++i)
            mainIdx += init[(size_t) i].clone ? 0 : 1;
        editAroundClones (notes, init,
                          [&] (std::vector<Note>& o, const std::vector<Note>& i) { stretchNoteEdge (o, i, mainIdx, leftEdge, delta, a); },
                          [] (std::vector<Note>&, const std::vector<Note>&) {});
        return;
    }
    const double minLen = minNoteSamples (a);
    notes = init;
    const int count = (int) init.size();
    const auto& n = init[(size_t) idx];
    if (leftEdge)
    {
        double v = n.outStart + delta;
        v = std::min (v, n.outEnd - minLen);
        bool follow = false;
        if (idx > 0)
        {
            const auto& p = init[(size_t) idx - 1];
            v = std::max (v, p.outStart + minLen);
            follow = touching (p, n, a.hop) || v < p.outEnd;
        }
        v = std::max (v, 0.0);
        notes[(size_t) idx].outStart = v;
        if (follow)
            notes[(size_t) idx - 1].outEnd = v;
    }
    else
    {
        double v = n.outEnd + delta;
        v = std::max (v, n.outStart + minLen);
        bool follow = false;
        if (idx + 1 < count)
        {
            const auto& q = init[(size_t) idx + 1];
            v = std::min (v, q.outEnd - minLen);
            follow = touching (n, q, a.hop) || v > q.outStart;
        }
        v = std::min (v, (double) a.numSamples);
        notes[(size_t) idx].outEnd = v;
        if (follow)
            notes[(size_t) idx + 1].outStart = v;
    }
}

bool canCutBetween (const Note& left, const Note& right, int hop)
{
    return ! left.clone && ! right.clone && ! left.deleted && ! right.deleted && touching (left, right, hop);
}

bool cutBetweenNotes (std::vector<Note>& notes, int idx, const Analysis& a)
{
    if (idx < 0 || idx + 1 >= (int) notes.size() || ! canCutBetween (notes[(size_t) idx], notes[(size_t) idx + 1], a.hop))
        return false;
    auto& left = notes[(size_t) idx];
    const double room = (left.outEnd - left.outStart) - minNoteSamples (a);
    const double gap = std::min (0.06 * a.sampleRate, room);
    if (gap < 3.0 * a.hop)
        return false;
    left.outEnd -= gap;
    return true;
}

bool splitNote (std::vector<Note>& notes, int idx, int frame, const Analysis& a)
{
    if (idx < 0 || idx >= (int) notes.size())
        return false;
    const Note n = notes[(size_t) idx];
    if (frame - n.startFrame < 3 || n.endFrame - frame < 3)
        return false;

    const double inLen = n.inEnd (a.hop) - n.inStart (a.hop);
    const double outK = n.outStart + ((double) frame * a.hop - n.inStart (a.hop)) * (n.outEnd - n.outStart) / inLen;

    Note left = n, right = n;
    left.endFrame = frame;
    left.outEnd = outK;
    right.startFrame = frame;
    right.outStart = outK;
    const auto cut = (std::ptrdiff_t) (frame - n.startFrame);
    if (n.isPoly())
    {
        left.polyMidi.assign (n.polyMidi.begin(), n.polyMidi.begin() + cut);
        right.polyMidi.assign (n.polyMidi.begin() + cut, n.polyMidi.end());
        const auto ampCut = std::min (cut, (std::ptrdiff_t) n.polyAmp.size());
        left.polyAmp.assign (n.polyAmp.begin(), n.polyAmp.begin() + ampCut);
        right.polyAmp.assign (n.polyAmp.begin() + ampCut, n.polyAmp.end());
        left.polyAmp.resize (left.polyMidi.size(), left.polyAmp.empty() ? 0.0f : left.polyAmp.back());
        right.polyAmp.resize (right.polyMidi.size(), right.polyAmp.empty() ? 0.0f : right.polyAmp.front());
        left.origCenter = polyCenter (left);
        right.origCenter = polyCenter (right);
    }
    else
    {
        left.origCenter = computeCenter (a, left.startFrame, left.endFrame);
        right.origCenter = computeCenter (a, right.startFrame, right.endFrame);
    }
    left.selected = right.selected = true;
    if (! n.bend.empty())
    {
        left.bend.assign (n.bend.begin(), n.bend.begin() + cut);
        right.bend.assign (n.bend.begin() + cut, n.bend.end());
    }

    notes[(size_t) idx] = left;
    if (n.isPoly())
    {
        // chord notes overlap: the second half goes where its start belongs in the list
        auto pos = (size_t) idx + 1;
        while (pos < notes.size() && notes[pos].startFrame <= right.startFrame)
            ++pos;
        notes.insert (notes.begin() + (std::ptrdiff_t) pos, right);
    }
    else
        notes.insert (notes.begin() + idx + 1, right);
    return true;
}

static bool mergePolyNotes (std::vector<Note>& notes, int idx, int other, const Analysis& a)
{
    auto& l = notes[(size_t) idx];
    const auto& r = notes[(size_t) other];
    const float displayed = l.center();
    const int s = l.startFrame, e = std::max (l.endFrame, r.endFrame), len = e - s;
    auto at = [] (const std::vector<float>& v, int i, float dflt) { return i >= 0 && i < (int) v.size() ? v[(size_t) i] : dflt; };
    std::vector<float> pm ((size_t) len), pa ((size_t) len), bd;
    const bool bends = ! l.bend.empty() || ! r.bend.empty();
    if (bends) bd.assign ((size_t) len, 0.0f);
    const float lastMidi = at (l.polyMidi, l.endFrame - l.startFrame - 1, l.origCenter), firstMidi = at (r.polyMidi, 0, r.origCenter);
    const float lastAmp = at (l.polyAmp, l.endFrame - l.startFrame - 1, 0.0f), firstAmp = at (r.polyAmp, 0, 0.0f);
    for (int k = s; k < e; ++k)
    {
        const auto i = (size_t) (k - s);
        const bool inL = k < l.endFrame, inR = k >= r.startFrame && k < r.endFrame;
        if (inL && (k < r.startFrame || ! inR))
        {
            pm[i] = at (l.polyMidi, k - l.startFrame, lastMidi);
            pa[i] = at (l.polyAmp, k - l.startFrame, lastAmp);
            if (bends) bd[i] = at (l.bend, k - l.startFrame, 0.0f);
        }
        else if (inR)
        {
            pm[i] = at (r.polyMidi, k - r.startFrame, firstMidi);
            pa[i] = at (r.polyAmp, k - r.startFrame, firstAmp);
            if (bends) bd[i] = at (r.bend, k - r.startFrame, 0.0f);
        }
        else
        {
            // the short gap between them: glide from one to the other
            const float t = (float) (k - l.endFrame + 1) / (float) (r.startFrame - l.endFrame + 1);
            pm[i] = lastMidi > 0.0f && firstMidi > 0.0f ? lastMidi + (firstMidi - lastMidi) * t : std::max (lastMidi, firstMidi);
            pa[i] = lastAmp + (firstAmp - lastAmp) * t;
        }
    }
    l.outEnd = r.endFrame >= l.endFrame ? std::max (l.outEnd, r.outEnd) : l.outEnd;
    l.outEnd = std::min ((double) a.numSamples, std::max (l.outEnd, l.outStart + minNoteSamples (a)));
    l.endFrame = e;
    l.polyMidi = std::move (pm);
    l.polyAmp = std::move (pa);
    l.bend = std::move (bd);
    l.origCenter = polyCenter (l);
    // halves of one note keep their edit as it is (an unedited note stays unedited); otherwise the merged note
    // sits where the first one was shown
    if (l.pitchOffset != r.pitchOffset)
        l.pitchOffset = displayed - l.origCenter;
    notes.erase (notes.begin() + other);
    return true;
}

int polyMergePartner (const std::vector<Note>& notes, int idx, const Analysis& a)
{
    if (idx < 0 || idx >= (int) notes.size() || ! notes[(size_t) idx].isPoly())
        return -1;
    const auto& l = notes[(size_t) idx];
    const int nearly = std::max (2, (int) std::lround (0.06 * a.sampleRate / a.hop)); // ~60 ms
    int best = -1, bestDist = 1 << 30;
    for (int j = 0; j < (int) notes.size(); ++j)
    {
        const auto& r = notes[(size_t) j];
        if (j == idx || ! r.isPoly() || r.clone != l.clone || r.deleted || r.startFrame <= l.startFrame || std::abs (r.origCenter - l.origCenter) >= 0.5f)
            continue;
        const int dist = std::abs (r.startFrame - l.endFrame);
        if (dist <= nearly && dist < bestDist) { best = j; bestDist = dist; }
    }
    return best;
}

bool canMergeWithNext (const std::vector<Note>& notes, int idx, const Analysis& a)
{
    if (idx < 0 || idx >= (int) notes.size())
        return false;
    if (notes[(size_t) idx].isPoly())
        return polyMergePartner (notes, idx, a) >= 0;
    return idx + 1 < (int) notes.size() && ! notes[(size_t) idx].clone && ! notes[(size_t) idx + 1].clone
           && ! notes[(size_t) idx].deleted && ! notes[(size_t) idx + 1].deleted
           && notes[(size_t) idx].endFrame == notes[(size_t) idx + 1].startFrame;
}

bool mergeWithNext (std::vector<Note>& notes, int idx, const Analysis& a)
{
    if (idx >= 0 && idx < (int) notes.size() && notes[(size_t) idx].isPoly())
    {
        const int other = polyMergePartner (notes, idx, a);
        return other >= 0 && mergePolyNotes (notes, idx, other, a);
    }
    if (idx < 0 || idx + 1 >= (int) notes.size())
        return false;
    auto& l = notes[(size_t) idx];
    const auto& r = notes[(size_t) idx + 1];
    if (l.endFrame != r.startFrame || l.clone || r.clone || l.deleted || r.deleted)
        return false;
    const float displayed = l.center();
    if (! l.bend.empty() || ! r.bend.empty())
    {
        std::vector<float> joined ((size_t) (r.endFrame - l.startFrame), 0.0f);
        std::copy (l.bend.begin(), l.bend.end(), joined.begin());
        std::copy (r.bend.begin(), r.bend.end(), joined.begin() + (l.endFrame - l.startFrame));
        l.bend = std::move (joined);
    }
    l.endFrame = r.endFrame;
    l.outEnd = r.outEnd;
    l.origCenter = computeCenter (a, l.startFrame, l.endFrame);
    l.pitchOffset = displayed - l.origCenter;
    notes.erase (notes.begin() + idx + 1);
    return true;
}

void movePolyNotesInTime (std::vector<Note>& notes, const std::vector<Note>& init, double delta, const Analysis& a)
{
    notes = init;
    double lo = -1.0e18, hi = 1.0e18;
    for (const auto& n : init)
    {
        if (! n.selected) continue;
        lo = std::max (lo, -n.outStart);
        hi = std::min (hi, (double) a.numSamples - n.outEnd);
    }
    if (lo > hi)
        return;
    delta = std::clamp (delta, lo, hi);
    for (auto& n : notes)
    {
        if (! n.selected) continue;
        n.outStart += delta;
        n.outEnd += delta;
    }
}

void stretchPolyNoteEdge (std::vector<Note>& notes, const std::vector<Note>& init, int idx, bool leftEdge,
                          double delta, const Analysis& a)
{
    notes = init;
    if (idx < 0 || idx >= (int) notes.size())
        return;
    const double minLen = minNoteSamples (a);
    auto& n = notes[(size_t) idx];
    if (leftEdge)
        n.outStart = std::clamp (n.outStart + delta, 0.0, std::max (0.0, n.outEnd - minLen));
    else
        n.outEnd = std::clamp (n.outEnd + delta, std::min ((double) a.numSamples, n.outStart + minLen), (double) a.numSamples);
}

void reassignPolyPitch (Note& n, int semitones)
{
    if (! n.isPoly())
        return;
    for (auto& m : n.polyMidi)
        if (m > 0.0f) m += (float) semitones;
    n.origCenter += (float) semitones;
    n.pitchOffset = 0.0f;
    n.modScale = n.driftScale = 1.0f;
    n.bend.clear();
}

int insertSorted (std::vector<Note>& notes, Note n)
{
    const auto it = std::upper_bound (notes.begin(), notes.end(), n, [] (const Note& p, const Note& q)
                                      { return p.startFrame != q.startFrame ? p.startFrame < q.startFrame : p.origCenter < q.origCenter; });
    const auto pos = it - notes.begin();
    notes.insert (it, std::move (n));
    return (int) pos;
}

int cloneNote (std::vector<Note>& notes, int idx, const Analysis& a)
{
    if (idx < 0 || idx >= (int) notes.size())
        return -1;
    Note c = notes[(size_t) idx];
    c.clone = true;
    c.polyId = -1; // not one of the detected candidates: the sensitivity slider leaves it alone
    for (auto& n : notes)
        n.selected = false;
    c.selected = true;
    if (a.poly)
        return insertSorted (notes, std::move (c));
    // melodic notes form one chain in time order: clones go after it
    notes.push_back (std::move (c));
    return (int) notes.size() - 1;
}

std::vector<Note> withoutClones (const std::vector<Note>& notes)
{
    std::vector<Note> out;
    for (const auto& n : notes)
        if (! n.clone)
            out.push_back (n);
    return out;
}

void correctPitch (std::vector<Note>& notes, float centerAmount, float driftAmount, const Scale* scale)
{
    for (auto& n : notes)
    {
        if (! n.selected)
            continue;
        const float cur = n.center();
        const float target = scale ? scale->snap (cur) : std::round (cur);
        n.pitchOffset += (target - cur) * centerAmount;
        n.driftScale *= (1.0f - driftAmount);
    }
}

void quantizeTime (std::vector<Note>& notes, double grid, double gridOffset, float amount, const Analysis& a)
{
    if (grid <= 0.0)
        return;
    for (size_t i = 0; i < notes.size(); ++i)
    {
        if (! notes[i].selected)
            continue;
        const double t = notes[i].outStart + gridOffset;
        const double target = std::round (t / grid) * grid - gridOffset;
        const double delta = (target - notes[i].outStart) * amount;
        auto init = notes;
        for (size_t j = 0; j < init.size(); ++j)
            init[j].selected = (j == i);
        auto moved = init;
        moveNotesInTime (moved, init, delta, a);
        for (size_t j = 0; j < moved.size(); ++j)
            moved[j].selected = notes[j].selected;
        notes = moved;
    }
}

void pullPitchLine (Note& n, const Note& before, double frame, double radiusFrames, float semitones)
{
    const int len = std::max (0, n.endFrame - n.startFrame);
    n.bend.assign ((size_t) len, 0.0f);
    for (int i = 0; i < len; ++i)
    {
        const float base = (size_t) i < before.bend.size() ? before.bend[(size_t) i] : 0.0f;
        const double u = std::abs ((double) (n.startFrame + i) - frame) / std::max (1.0, radiusFrames);
        const float w = u < 1.0 ? (float) (0.5 * (1.0 + std::cos (3.14159265358979323846 * u))) : 0.0f;
        n.bend[(size_t) i] = std::clamp (base + semitones * w, -24.0f, 24.0f);
    }
}

void resetNote (Note& n)
{
    n.bend.clear();
    n.pitchOffset = 0.0f;
    n.modScale = 1.0f;
    n.driftScale = 1.0f;
    n.formant = 0.0f;
    n.gainDb = 0.0f;
    n.muted = false;
}

void resetTiming (std::vector<Note>& notes, int hop)
{
    for (auto& n : notes)
    {
        n.outStart = n.inStart (hop);
        n.outEnd = n.inEnd (hop);
    }
}
} // namespace nf
