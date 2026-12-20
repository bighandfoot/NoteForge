#pragma once
#include <array>
#include <cmath>
#include <string>
#include <vector>

namespace nf
{
struct ScaleDef
{
    const char* name;
    std::array<int, 12> degrees; // 1 = pitch class is in the scale (relative to the root)
};

const std::vector<ScaleDef>& allScales();
std::vector<std::string> keyNames();

// Bit set of allowed pitch classes for a preset (bit 0 = C ... bit 11 = B).
unsigned presetMask (int root, int type);
constexpr unsigned allNotesMask = 0xFFFu;

// The notes pitch correction may snap to. `root`/`type` name the preset it came from;
// `mask` is authoritative (the user can toggle individual notes on the note picker).
struct Scale
{
    int root = 0;
    int type = 0;
    unsigned mask = allNotesMask;
    // Reference tuning: how far every target note sits from standard A4 = 440 Hz, in cents
    // (e.g. -31.8 for A4 = 432 Hz). 0 = standard tuning.
    float refCents = 0.0f;

    static Scale fromPreset (int root, int type) { return { root, type, presetMask (root, type) }; }
    bool contains (int midiNote) const;
    // Nearest scale note, as a pitch (MIDI units, A440 based). Integer-valued when refCents is 0,
    // otherwise shifted by the reference tuning.
    float snap (float midi) const;
    // Nearest chromatic note in the reference tuning (std::round when refCents is 0).
    float nearestNote (float midi) const { return std::round (midi - refOffset()) + refOffset(); }
    // Next scale note strictly above/below `midiNote` (an integer note number, not shifted by the reference tuning).
    int step (int midiNote, int direction) const;
    // The reference tuning in semitones.
    float refOffset() const noexcept { return refCents * 0.01f; }
    // Integer note number a pitch belongs to in the reference tuning (for names and the piano keys).
    int noteNumber (float midi) const { return (int) std::lround (midi - refOffset()); }
    // How far a pitch is from its nearest note in the reference tuning, in cents (-50..+50).
    float centsOff (float midi) const { return (midi - nearestNote (midi)) * 100.0f; }
};

// Reference tuning range and conversions (cents relative to A4 = 440 Hz <-> the frequency of A4).
constexpr float minRefCents = -100.0f, maxRefCents = 100.0f; // A4 = 415.3 .. 466.2 Hz
float refCentsToHz (float cents);
float refHzToCents (float hz);

std::string midiToName (float midi);  // e.g. "A4"
float hzToMidi (float hz);
float midiToHz (float midi);

// Krumhansl–Schmuckler key estimate from (pitch, weight) pairs. Returns a Scale with type 1 (major) or 2 (minor).
Scale estimateKey (const std::vector<std::pair<float, float>>& pitchWeights);
} // namespace nf
