#pragma once
#include "FFT.h"
#include "model/NoteModel.h"
#include <complex>
#include <set>
#include <vector>

namespace nf
{
// ---------------------------------------------------------------------------------------------
// Note assignment for polyphonic takes: building a note the detector missed.
//
// The level of a note at some pitch is estimated from the harmonics of that pitch in a short-time
// spectrum (the sum of the energy of its partials, with a little room for piano inharmonicity), then
// put on the same scale as the detected notes' levels by measuring some of them the same way.
// ---------------------------------------------------------------------------------------------

// A stretch of the take's (mono) audio: sample s of the take is data[s - begin]; outside it is silence.
struct AudioSpan
{
    const float* data = nullptr;
    int begin = 0, length = 0;
};

// Short-time spectra of a take (the polyphonic analysis window, zero-padded), one at a time, and what the
// partials of a pitch look like in the last one. Used to measure added notes and the model detector's notes.
class HarmonicProbe
{
public:
    HarmonicProbe (const AudioSpan& audio, double sampleRate);

    // Takes the spectrum around take sample `centre`.
    void analyse (double centre);
    // Amplitude of a harmonic tone at `midi` (its partials summed by energy) in the last spectrum.
    float level (float midi) const;
    // Pitch (MIDI) of the harmonic tone near `midi` in the last spectrum, from the peaks of its lowest partials
    // that lie within `cents` of where they should be, or 0 if none does.
    float refinePitch (float midi, float cents) const;

    float level (double centre, float midi) { analyse (centre); return level (midi); }

private:
    AudioSpan audio;
    double sr;
    int N, M;
    FFT fft;
    std::vector<float> win, mag;
    std::vector<std::complex<float>> buf;
};

// Amplitude of a harmonic tone at `midi` (its partials summed by energy) around take sample `centre`.
float harmonicLevel (const AudioSpan& audio, double sampleRate, double centre, float midi);

// Builds the polyphonic note at `midi` that starts at take sample `start`. With end > start it ends there;
// otherwise it lasts until the harmonics of that pitch die away (at most maxSeconds), or `defaultSeconds` when
// nothing of that pitch sounds there. Its pitch curve is flat at `midi`; its level curve is measured from the
// audio and scaled to match `others` (the take's detected notes). Returns a note with endFrame == startFrame
// if it cannot be made.
Note makePolyNote (const AudioSpan& audio, const Analysis& a, const std::vector<Note>& others,
                   double start, double end, float midi, double maxSeconds = 4.0, double defaultSeconds = 0.5);

// ---- detection sensitivity: which of the analysis' candidates are shown ----
// The analysis returns every candidate note with a confidence (Note::polyConf); the sensitivity slider decides
// which of them are shown, without analysing again. Notes the user worked on are never hidden.

// True if `n` is exactly candidate n.polyId as the analysis found it: not added, edited, moved, split, merged or
// re-assigned. Only such notes are shown or hidden by the sensitivity.
bool polyNoteUntouched (const Note& n, const std::vector<Note>& candidates, int hop);

// The notes to show at `sensitivity` (0..1): every note of `current` the user worked on, plus each candidate whose
// confidence reaches polyConfidenceThreshold (sensitivity) - unless it is in `deleted`, already shown, or would
// double a kept note (same detected pitch, overlapping in time). Sorted like the analysis (start, then pitch).
std::vector<Note> polyVisibleNotes (const std::vector<Note>& candidates, const std::vector<Note>& current,
                                    const std::set<int>& deleted, float sensitivity, int hop);
} // namespace nf
