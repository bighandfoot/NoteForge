#pragma once
#include <atomic>
#include <vector>

// ---------------------------------------------------------------------------------------------
// Note detection with Spotify's basic-pitch model (Bittner et al., "A Lightweight Instrument-Agnostic Model for
// Polyphonic Note Transcription and Multipitch Estimation", ICASSP 2022), ported to plain C++.
//
// basic-pitch is Copyright 2022 Spotify AB and licensed under the Apache License 2.0; the model weights
// (BasicPitchWeights.cpp, generated from its nmp.onnx) and the code here that follows basic_pitch/inference.py
// and basic_pitch/note_creation.py are derived from it. See THIRD_PARTY_NOTICES.md.
//
// The network takes 2 s windows of 22050 Hz audio, computes a harmonic-stacked constant-Q spectrum (36 bins per
// octave from A0) and returns three posteriorgrams every 256 samples: note (88 keys), onset (88 keys) and contour
// (264 bins, 3 per semitone, for pitch bends). Validated against onnxruntime by Tools/bench/validate_basic_pitch.py.
// ---------------------------------------------------------------------------------------------

namespace nf::basicpitch
{
constexpr int kSampleRate = 22050;
constexpr int kHop = 256;           // model frame step, samples at 22050 Hz
constexpr int kKeys = 88;           // note / onset bins: MIDI 21 (A0) .. 108 (C8)
constexpr int kContourBins = 264;   // contour bins: 3 per semitone from A0
constexpr int kWindow = 2 * kSampleRate - kHop; // samples per model window (43844)
constexpr int kWindowFrames = 172;  // frames per model window
constexpr int kOverlapFrames = 30;  // windows overlap by this many frames; half is dropped at each side
constexpr int kMidiOffset = 21;

// Frame-major posteriorgrams for a whole take: note[f * kKeys + key], contour[f * kContourBins + bin].
struct Posteriors
{
    int frames = 0;
    std::vector<float> note, onset, contour;
};

// Band-limited resampling (Kaiser-windowed sinc, ~100 dB stop band, flat to ~0.9 of the lower Nyquist).
std::vector<float> resample (const float* x, int n, double fromRate, double toRate);

// Runs the network on one window of kWindow samples at 22050 Hz. Outputs are [kWindowFrames][kKeys] (note,
// onset) and [kWindowFrames][kContourBins] (contour). Exposed for validation.
void runWindow (const float* audio, float* note, float* onset, float* contour);

// Runs the network over a whole take at 22050 Hz exactly like basic-pitch's run_inference: the take is preceded by
// half an overlap of silence, cut into overlapping windows, and the windows' middles are joined. Returns false
// if cancelled. progress goes from progressFrom to progressTo.
bool runModel (const float* audio, int numSamples, Posteriors& out, std::atomic<float>* progress = nullptr,
               const std::atomic<bool>* cancel = nullptr, float progressFrom = 0.0f, float progressTo = 1.0f);

// Time in seconds (in the take) of the centre of joined frame `frame`. basic-pitch's model_frames_to_time
// approximates this; the windows advance 141.27 frames but each contributes 142, which this accounts for exactly.
double frameTime (int frame);

// A note as basic-pitch's output_to_notes_polyphonic makes it: model frames [start, end), MIDI key, mean
// note posterior. onsetPeak is the (inferred) onset value at its start: what triggered it, or, for a note found
// by the "melodia trick" (frame energy alone), how much of an onset there is where it starts.
struct NoteEvent
{
    int start = 0, end = 0, pitch = 0;
    float amplitude = 0.0f, onsetPeak = 0.0f;
};

// basic-pitch's note creation (infer_onsets and melodia_trick on, energy_tol 11). Its defaults in predict()
// are onsetThreshold 0.5, frameThreshold 0.3, minNoteFrames 11 (127.7 ms).
std::vector<NoteEvent> createNotes (const Posteriors& p, double onsetThreshold = 0.5, double frameThreshold = 0.3,
                                    int minNoteFrames = 11);

// basic-pitch's get_pitch_bends: for each frame of the note, the contour bin with the largest Gaussian-weighted
// (std 5 bins) value within `tolerance` bins (basic-pitch: 25) of the note's key, relative to the key, in thirds
// of a semitone. With `fine`, the fractional bin from a parabola through that peak and its neighbours is added.
std::vector<float> pitchBends (const Posteriors& p, const NoteEvent& e, bool fine = false, int tolerance = 25);
} // namespace nf::basicpitch
