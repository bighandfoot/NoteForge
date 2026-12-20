#pragma once
#include "Analysis.h"
#include <atomic>
#include <utility>
#include <vector>

namespace nf
{
// ---------------------------------------------------------------------------------------------
// Polyphonic mode: chords, guitars, pianos, several instruments at once.
//
// Analysis finds every note that sounds at the same time. By default it runs Spotify's basic-pitch network
// (BasicPitch.h) and keeps its notes, with each note's pitch curve from the network's contour output refined on
// the spectrum, and its level measured from the audio. The classical detector (iterative harmonic-salience
// multi-pitch estimation with spectral cancellation, after Klapuri 2006, note tracking that splits re-struck notes
// at their onsets) remains as a fallback.
//
// Rendering works in the frequency domain: for each edited note, the partials that belong to it are
// lifted out of the mix (shared partials are divided between the notes that own them), moved to the
// edited pitch with phase-coherent bin shifting (after Laroche & Dolson), scaled to the edited level,
// re-shaped by the formant shift and put back - at a new time and stretched, if the note was moved, by
// re-synthesising its partials with phase-vocoder phase propagation. The broadband strike at a note's
// onset follows the note too. Everything that is not an edited note's partial stays exactly as recorded, so an
// unedited take renders bit-identical to the input.
// ---------------------------------------------------------------------------------------------

struct PolySettings
{
    bool useModel = true;       // basic-pitch; false: the classical detector, which uses the settings below
    float minMidi = 28.0f;      // E1
    float maxMidi = 96.0f;      // C7
    int maxPolyphony = 8;
    float sensitivity = 1.0f;   // > 1 finds quieter notes, < 1 only the clearest ones
    bool denseChords = false;   // find more notes in thick voicings (doubled roots), accepting some octave ghosts
};

AnalysisResult analyzePolyphonic (const float* x, int numSamples, double sampleRate,
                                  std::atomic<float>* progress = nullptr, const std::atomic<bool>* cancel = nullptr,
                                  const PolySettings& settings = {});

// Renders samples [begin, end) of every output channel (end = -1: to the end). The result for any
// sample is the same whatever range is requested, so ranges can be re-rendered independently.
void renderPolyphonic (const std::vector<const float*>& inputs, const Analysis& a, const std::vector<Note>& notes,
                       std::vector<std::vector<float>>& outputs, int begin = 0, int end = -1);

// Samples of the take [first, second) that an edit of note n can change (its old and its new place).
std::pair<int, int> polyNoteReach (const Analysis& a, const Note& n);

// True if the note's pitch, level, formant or mute state differs from the recording.
bool polyNoteEdited (const Note& n);
// True if the note was moved or stretched in time: outStart/outEnd differ from its place in the take.
bool polyNoteMoved (const Note& n, int hop);
// Either of the above: the renderer touches this note.
bool polyNoteEdited (const Note& n, int hop);

// Detection sensitivity, as set by the slider in note assignment mode: 0 = only the surest notes,
// 1 = every candidate the analysis found. Changing it only shows or hides notes; it never re-analyses.
constexpr float kPolyDefaultSensitivity = 0.5f;
// Smallest Note::polyConf that is shown at this sensitivity (0..1): 0.95 at 0, falling linearly to 0.5 at the
// default 0.5 and to 0 at 1. Analysis gives the notes it is sure of (with the model: exactly basic-pitch's own
// output at its default thresholds) polyConf in [0.5, 1], ranked by how strongly the network saw them, and weaker
// candidates polyConf in (0, 0.5). So the default shows the sure set, less shows its strongest notes only, more
// adds candidates, 1 shows all of them, and a higher sensitivity always shows a superset of a lower one.
float polyConfidenceThreshold (float sensitivity);

// STFT size used by polyphonic analysis and rendering at this sample rate.
int polyWindowSize (double sampleRate);
} // namespace nf
