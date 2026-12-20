#pragma once
#include "Scale.h"
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

namespace nf
{
// Result of pitch analysis on a captured take. Frame k describes the audio centred at sample k * hop.
struct Analysis
{
    double sampleRate = 44100.0;
    int hop = 256;
    int numSamples = 0;

    std::vector<float> midi;      // f0 as fractional MIDI pitch; meaningful only where voiced
    std::vector<float> rms;       // linear RMS per frame
    std::vector<uint8_t> voiced;
    float maxRms = 0.0f;

    // Raw detector output before cleanup, kept so a later transfer can re-analyse only what changed.
    std::vector<float> rawHz, aperiodicity;

    // Polyphonic takes (chords, guitars, pianos...): notes overlap in time and each carries its own
    // pitch and level curves (Note::polyMidi / polyAmp); midi/voiced above stay empty.
    bool poly = false;

    // Pitch marks for PSOLA: glottal-pulse aligned in voiced regions, fixed spacing elsewhere.
    std::vector<int> marks;
    std::vector<uint8_t> markVoiced;

    int numFrames() const noexcept { return (int) midi.size(); }
    double frameToSample (double frame) const noexcept { return frame * hop; }
    double sampleToFrame (double sample) const noexcept { return sample / hop; }
    float midiAtFrame (double frame) const;     // interpolated, voiced frames only
    bool voicedAtFrame (int frame) const noexcept
    {
        return frame >= 0 && frame < numFrames() && voiced[(size_t) frame] != 0;
    }
};

// A detected note ("blob") plus every edit the user made to it.
struct Note
{
    int startFrame = 0, endFrame = 0; // analysis frames [start, end) in the original take
    float origCenter = 60.0f;         // perceived pitch centre of the original performance

    float pitchOffset = 0.0f;         // semitones added to the centre
    float modScale = 1.0f;            // vibrato / fast modulation amount (1 = original)
    float driftScale = 1.0f;          // slow drift amount (1 = original, 0 = flat)
    float formant = 0.0f;             // formant shift in semitones
    float gainDb = 0.0f;
    bool muted = false;
    std::vector<float> bend;          // hand-drawn semitone offsets per frame of this note (empty = none)

    // Polyphonic notes only: this note's own pitch (MIDI, 0 = not sounding) and level (0..1) per frame,
    // indexed from startFrame. Melodic notes leave these empty and use the take's single pitch track.
    std::vector<float> polyMidi, polyAmp;
    // Polyphonic notes only: how sure the detector is that this note is really there (0..1). Analysis
    // returns weak candidates too; the editor shows a note when polyConf >= polyConfidenceThreshold().
    float polyConf = 1.0f;
    // Polyphonic notes only: which of the analysis' candidates this note came from (its index in the engine's
    // candidate list; the halves of a split note share it), or -1 for a note the user added. Lets the
    // sensitivity slider show and hide candidates without losing or duplicating the notes the user worked on.
    int polyId = -1;

    double outStart = 0.0, outEnd = 0.0; // position on the output timeline, in samples
    bool selected = false;
    // A copy of another note's audio, played on top of the take (e.g. to build a harmony). Clones are rendered
    // on their own and added; they never take part in the take's chain of joined notes.
    bool clone = false;
    // Deleted by the user: silent (muted) and no longer shown or selectable. It stays in the list so the take's
    // timing around it is kept and undo brings it back. Clones are removed outright instead.
    bool deleted = false;

    float center() const noexcept { return origCenter + pitchOffset; }
    bool isPoly() const noexcept { return ! polyMidi.empty(); }
    double inStart (int hop) const noexcept { return (double) startFrame * hop; }
    double inEnd (int hop) const noexcept { return (double) endFrame * hop; }
};

// Piecewise-linear mapping between original and edited time, built from note boundaries.
class TimeMap
{
public:
    void build (const std::vector<Note>& notes, int hop, int numSamples);
    double toOutput (double inSample) const;
    double toInput (double outSample) const;

    // Silent stretches of the output: gaps opened between notes that were sung joined together.
    double holdEndAt (double outSample) const;              // end of the silence containing this position, or -1
    bool overlapsHold (double outStart, double outEnd) const;

private:
    std::vector<double> in, out;
    std::vector<std::pair<double, double>> holds;
};

// True when notes sung joined together have been pulled apart: there is no audio to fill that gap, so it is silence.
bool isCutApart (const Note& left, const Note& right, int hop);

// Per-frame control curves consumed by the renderer (indexed by ORIGINAL frame).
struct RenderCurves
{
    std::vector<float> shift;   // semitones
    std::vector<float> formant; // semitones
    std::vector<float> gain;    // linear
};

float computeCenter (const Analysis& a, int startFrame, int endFrame);
// Original (unedited) pitch of note n at `frame`, or 0 where it has none: the note's own curve for
// polyphonic notes, the take's pitch track otherwise.
inline float noteRawMidi (const Analysis& a, const Note& n, int frame) noexcept
{
    if (n.isPoly())
    {
        const int i = frame - n.startFrame;
        return i >= 0 && i < (int) n.polyMidi.size() ? n.polyMidi[(size_t) i] : 0.0f;
    }
    return a.voicedAtFrame (frame) ? a.midi[(size_t) frame] : 0.0f;
}
// Level of note n at `frame` for drawing (0..~1).
float noteLevel (const Analysis& a, const Note& n, int frame);
// Centre pitch of a polyphonic note from its own curve.
float polyCenter (const Note& n);
// Slow component of a note's pitch (vibrato removed). Indexed relative to note.startFrame.
std::vector<float> slowPitch (const Analysis& a, const Note& n);
// Pitch the edited note will have at `frame` (needs slowPitch(a, n)). Returns 0 for unvoiced frames.
float editedPitch (const Analysis& a, const Note& n, const std::vector<float>& slow, int frame);
RenderCurves buildCurves (const Analysis& a, const std::vector<Note>& notes);

// ---- edit operations (all operate on notes sorted by startFrame) ----
double minNoteSamples (const Analysis& a);
// Moves the selected notes by `delta` samples from the `initial` state. Touching neighbours stretch to follow.
// In polyphonic takes this is movePolyNotesInTime.
void moveNotesInTime (std::vector<Note>& notes, const std::vector<Note>& initial, double delta, const Analysis& a);
// In polyphonic takes this is stretchPolyNoteEdge.
void stretchNoteEdge (std::vector<Note>& notes, const std::vector<Note>& initial, int index, bool leftEdge,
                      double delta, const Analysis& a);
// Splits note `index` at analysis `frame` (polyphonic notes: their own curves are sliced there too).
bool splitNote (std::vector<Note>& notes, int index, int frame, const Analysis& a);
bool canCutBetween (const Note& left, const Note& right, int hop);        // are these two notes joined?
// Opens a short silent gap between note `leftIndex` and the next one, so they stop following each other.
bool cutBetweenNotes (std::vector<Note>& notes, int leftIndex, const Analysis& a);
// Joins note `index` with the note after it. Polyphonic notes join the next note of the same pitch that
// touches (or nearly touches) them, wherever it is in the list (see polyMergePartner).
bool mergeWithNext (std::vector<Note>& notes, int index, const Analysis& a);
bool canMergeWithNext (const std::vector<Note>& notes, int index, const Analysis& a);

// ---- polyphonic takes: notes overlap, and each one is placed on the output timeline on its own ----
// Moves the selected notes by `delta` samples; other notes stay where they are. Clamped to the take.
void movePolyNotesInTime (std::vector<Note>& notes, const std::vector<Note>& initial, double delta, const Analysis& a);
// Moves one edge of note `index` (its outStart or outEnd) and nothing else.
void stretchPolyNoteEdge (std::vector<Note>& notes, const std::vector<Note>& initial, int index, bool leftEdge,
                          double delta, const Analysis& a);
// The note that note `index` would merge with: same detected pitch (within half a semitone), starting after it,
// touching or nearly touching its end. -1 if there is none.
int polyMergePartner (const std::vector<Note>& notes, int index, const Analysis& a);
// Note assignment: corrects what was detected for a polyphonic note (e.g. an octave error). Its pitch curve and
// centre move by whole semitones and its pitch edits are reset, so it sounds as recorded.
void reassignPolyPitch (Note& n, int semitones);
// Inserts a note keeping the list sorted like the analysis does (start, then pitch). Returns its index.
int insertSorted (std::vector<Note>& notes, Note n);
// Adds a clone of note `index`, selected (and nothing else selected). Returns its index.
int cloneNote (std::vector<Note>& notes, int index, const Analysis& a);
// The notes that are not clones, in order.
std::vector<Note> withoutClones (const std::vector<Note>& notes);
void correctPitch (std::vector<Note>& notes, float centerAmount, float driftAmount, const Scale* scale);
void quantizeTime (std::vector<Note>& notes, double gridSamples, double gridOffset, float amount, const Analysis& a);
// Pulls the pitch line of `n` by `semitones` at `frame` (absolute analysis frame), fading out smoothly over
// `radiusFrames` on both sides, starting from the shape the note had in `before`.
void pullPitchLine (Note& n, const Note& before, double frame, double radiusFrames, float semitones);
void resetNote (Note& n);                              // pitch/formant/gain edits only
void resetTiming (std::vector<Note>& notes, int hop);  // all notes back to original timing
} // namespace nf
