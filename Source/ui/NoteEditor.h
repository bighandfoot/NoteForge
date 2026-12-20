#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include "Engine.h"
#include <functional>

namespace nf
{
enum class Tool { main, pitch, time, modulation, drift, formant, amplitude, split, slide };
enum class SnapMode { scale, chromatic, off };

// The time magnet, like the snap menu in FL Studio. beats: 0 = none, -1 = follows the zoom, -2 = a whole bar.
struct MagnetOption { const char* menuName; const char* shortName; double beats; };
inline constexpr MagnetOption magnetOptions[] = {
    { "(none)",                  "Off",      0.0 },
    { "Line (follows the zoom)", "Line",     -1.0 },
    { "Bar",                     "Bar",      -2.0 },
    { "Beat (quarter notes)",    "Beat",     1.0 },
    { "1/2 beat (8ths)",         "8ths",     1.0 / 2.0 },
    { "1/3 beat (8th triplets)", "1/3 beat", 1.0 / 3.0 },
    { "Step, 1/4 beat (16ths)",  "16ths",    1.0 / 4.0 },
    { "1/6 beat (16th triplets)", "1/6 beat", 1.0 / 6.0 },
    { "1/2 step (32nds)",        "32nds",    1.0 / 8.0 },
    { "1/4 step (64ths)",        "64ths",    1.0 / 16.0 },
};
inline constexpr int numMagnetOptions = (int) (sizeof (magnetOptions) / sizeof (magnetOptions[0]));

// UI state shared between the toolbar, the note editor and the inspector.
struct EditorState
{
    Tool tool = Tool::main;
    SnapMode snap = SnapMode::chromatic;
    int magnet = 0;                // index into magnetOptions
    Scale scale;
    bool auditionOnClick = true;
    bool assignMode = false;       // note assignment (polyphonic takes): correct what was detected

    // Host info, supplied by the plugin (defaults keep the editor usable stand-alone).
    std::function<juce::int64()> playheadSample = [] { return (juce::int64) -1; };
    std::function<bool()> isPlaying = [] { return false; };
    std::function<double()> bpm = [] { return 120.0; };
    std::function<int()> beatsPerBar = [] { return 4; };

    std::function<void()> onSelectionChanged, onNotesEdited, onToolChanged, onAssignModeChanged;
    std::function<void (int pitchClass)> toggleNote;  // shift+click on the keyboard strip
    std::function<void (int midi, bool on)> playNote; // click on the keyboard strip: piano sound

    // Host transport link (FL bridge): when linked, the marker tab moves FL's song position and Play starts FL.
    std::function<bool()> hostLinked = [] { return false; };
    std::function<void (double songSeconds, bool force)> moveHostPlayhead;
    std::function<void (double songSeconds)> playHostFrom;
    std::function<void()> stopHost;

    // the magnet's grid in beats at the current zoom (0 = magnet off)
    double magnetBeats (double pxPerBeat) const
    {
        const double b = magnetOptions[juce::jlimit (0, numMagnetOptions - 1, magnet)].beats;
        if (b == -2.0) return (double) juce::jmax (1, beatsPerBar());
        if (b != -1.0) return b;
        for (double g : { 1.0 / 16.0, 1.0 / 8.0, 1.0 / 4.0, 1.0 / 2.0, 1.0 })
            if (g * pxPerBeat >= 14.0) return g;
        return (double) juce::jmax (1, beatsPerBar());
    }

    float snapPitch (float midi) const
    {
        switch (snap)
        {
            case SnapMode::scale:     return scale.snap (midi);
            case SnapMode::chromatic: return scale.nearestNote (midi);
            case SnapMode::off:       break;
        }
        return midi;
    }
};

// The Melodyne-style piano roll: note blobs, pitch curves, optional spectrogram backdrop.
class NoteEditor : public juce::Component, public juce::TooltipClient, private juce::Timer, private juce::ScrollBar::Listener
{
public:
    NoteEditor (Engine& engine, EditorState& state);
    ~NoteEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    void mouseMagnify (const juce::MouseEvent&, float scale) override;
    bool keyPressed (const juce::KeyPress&) override;
    juce::String getTooltip() override;

    // ---- commands used by the toolbar / inspector ----
    const std::vector<Note>& getNotes() const noexcept { return notes; }
    const Scale& getScale() const noexcept { return state.scale; } // includes the reference tuning
    // Polyphonic takes: notes overlap; every tool works on them, each note is moved and stretched on its own.
    bool isPolyTake() const noexcept { return analysis != nullptr && analysis->poly; }
    bool toolAvailable (Tool) const noexcept { return true; }

    // Note assignment mode (polyphonic takes, like Melodyne's): correct the detection itself. Double-click adds a
    // missed note, Delete removes one that isn't really there, dragging a note up/down fixes its detected pitch.
    bool inAssignMode() const noexcept { return state.assignMode && isPolyTake(); }
    void setAssignMode (bool on);
    void deleteSelectedNotes();                        // assignment: these notes were not really played
    int addNoteAt (double takeSample, float midi);     // assignment: a note the detector missed (-1: none added)
    std::vector<int> selectedIndices() const;
    void applyToSelection (const std::function<void (Note&)>& fn, bool pushUndo = true);
    void beginGesture();                 // push an undo snapshot before a continuous edit
    void selectAll (bool select);
    void undo();
    void redo();
    void correctPitchMacro (float centreAmount, float driftAmount);
    void quantizeTimeMacro (double beatsPerGrid, float amount);
    void zoomToFit();
    void setSpectrumVisible (bool shouldShow) { showSpectrum = shouldShow; repaint(); }
    bool isSpectrumVisible() const noexcept { return showSpectrum; }
    void refreshFromEngine();

    // ---- preview transport (the marker tab on the ruler, like FL's song position marker) ----
    void togglePreview();
    bool spaceBar();                     // stops whatever NoteForge is playing; false = leave the key to the host
    double currentMagnetBeats() const;   // the magnet's grid at the current zoom, in beats (0 = off)
    void setMarker (double takeSample, bool restartIfPlaying);
    double getMarker() const noexcept { return marker; }
    double getViewStart() const noexcept { return viewStart; }      // take samples at the left edge
    double getSamplesPerPixel() const noexcept { return samplesPerPx; }
    float getPixelsPerSemitone() const noexcept { return pxPerSemi; }
    bool isPreviewing() const { return engine.isPreviewing(); }
    const juce::String& getDragReadout() const noexcept { return dragReadout; } // the live value shown next to the mouse
    void runEditMenuChoice (int choice, int noteIndex, double clickSample);     // right-click menu actions

private:
    enum class Drag { none, rubber, move, pitchOnly, timeOnly, stretchLeft, stretchRight, param, bend, scrollView, marker, keys, assignPitch };
    enum class Zone { none, body, edgeLeft, edgeRight, vibrato, drift, line }; // what a click at some spot on a note would grab
    static constexpr float zoneHeight = 14.0f;

    // geometry
    juce::Rectangle<int> gridArea() const;
    float xForSample (double s) const;
    double sampleForX (float x) const;
    float yForMidi (float m) const;
    float midiForY (float y) const;
    double sr() const;

    int hitNote (juce::Point<float> p, bool& nearLeft, bool& nearRight) const;
    Zone zoneAt (juce::Point<float> p, int& noteIndex, int* lineFrame = nullptr) const;
    int closestLineFrame (const Note& n, juce::Point<float> p, float searchPx, float& distancePx) const;
    double slideRadiusFrames (const juce::ModifierKeys& mods) const;
    double snapToMagnet (double takeSample, const juce::ModifierKeys& mods) const;
    void showEditMenu (int noteIndex, juce::Point<float> position);
    juce::Rectangle<float> noteBounds (const Note& n) const;
    double noteFrameToOut (const Note& n, double frame) const;

    void paintGrid (juce::Graphics&, juce::Rectangle<int> area);
    void paintSpectrum (juce::Graphics&, juce::Rectangle<int> area);
    void paintTimeGrid (juce::Graphics&, juce::Rectangle<int> area);
    void focusPitchOnVisibleNotes();
    void paintNotes (juce::Graphics&, juce::Rectangle<int> area);
    void paintRuler (juce::Graphics&);
    void paintKeyboard (juce::Graphics&);
    void paintOverlay (juce::Graphics&, juce::Rectangle<int> area);

    void commit();                       // push local notes to the engine
    void notifySelection();
    void updateScrollBars();
    void scrollBarMoved (juce::ScrollBar*, double newRangeStart) override;
    void timerCallback() override;
    void audition (const Note& n);
    void transposeSelection (int direction, bool fine);

    Engine& engine;
    EditorState& state;

    // Note assignment: how many of the detected notes are shown (Engine::setPolySensitivity), at the bottom
    // right of the grid next to the assignment help, like Melodyne's sensitivity slider.
    class SensitivityBar : public juce::Component, public juce::SettableTooltipClient
    {
    public:
        SensitivityBar();
        void paint (juce::Graphics&) override;
        void resized() override;
        juce::Slider slider { juce::Slider::LinearHorizontal, juce::Slider::NoTextBox };
        static constexpr int barWidth = 268, barHeight = 22;
    };
    SensitivityBar sensitivityBar;
    bool sensitivityDragging = false, sensitivityUndoPending = false; // one undo step per slider gesture
    juce::Rectangle<int> sensitivityBarArea() const;
    void sensitivityChanged();
    void updateSensitivityBar();
    std::shared_ptr<const Analysis> analysis;
    std::vector<Note> notes;
    juce::uint32 seenModel = 0;

    // view
    double viewStart = 0.0;      // take-relative samples at the left edge of the grid
    double samplesPerPx = 200.0;
    float topMidi = 84.0f;       // pitch at the top edge
    float pxPerSemi = 14.0f;
    bool showSpectrum = true;
    bool viewInitialised = false;

    // interaction
    Drag drag = Drag::none;
    juce::Point<float> dragStart;
    std::vector<Note> dragInitial;
    int dragNote = -1;
    bool gestureUndoPushed = false;
    bool timeEngaged = false, pitchEngaged = false;
    bool fineDrag = false;           // Shift-drag: pitch moves in cents
    float fineFromDy = 0.0f, fineFromDelta = 0.0f; // where the mouse and the pitch change were when Shift went down
    juce::Rectangle<float> rubberBand;
    int hoverNote = -1;
    Zone hoverZone = Zone::none;
    int hoverLineFrame = -1;         // the point of the pitch line under the mouse
    double bendFrame = 0.0;          // the point of the pitch line being pulled
    Tool dragTool = Tool::main;      // which parameter a Drag::param gesture changes
    juce::String dragReadout;        // live value drawn next to the mouse while dragging
    juce::Point<float> lastMouse;
    int heldToolKey = 0;             // the tool key still held down, so its auto-repeat does not toggle the tool
    int pendingAudition = -1;        // play this note once the pitch change just made has been rendered
    bool wasLive = false;
    double marker = 0.0;     // preview start, take-relative samples
    int soundingKey = -1;    // piano key held down on the keyboard strip
    juce::int64 lastHostPosition = -1; // to let the marker follow FL's playhead while stopped
    double markerSongSeconds() const;
    void dragMarkerTo (float x); // move the marker, auto-scrolling when dragged past the view edges

    juce::ScrollBar hScroll { false }, vScroll { true };
    juce::Image spectrum;
    double specHop = 512.0;
    float specMin = 24.0f, specMax = 108.0f;

    static constexpr int rulerH = 24, keyW = 56, scrollW = 12;
    static constexpr float minMidi = 24.0f, maxMidi = 108.0f;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NoteEditor)
};
} // namespace nf
