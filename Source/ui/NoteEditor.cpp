#include "NoteEditor.h"
#include "Theme.h"

namespace nf
{
namespace
{
    bool isBlackKey (int midi)
    {
        const int pc = ((midi % 12) + 12) % 12;
        return pc == 1 || pc == 3 || pc == 6 || pc == 8 || pc == 10;
    }

    // cents from the nearest note of the reference tuning ("" when in tune)
    juce::String centsText (float midi, const Scale& sc)
    {
        const int cents = (int) std::lround (sc.centsOff (midi));
        if (cents == 0) return {};
        return (cents > 0 ? "+" : "") + juce::String (cents);
    }
}

NoteEditor::NoteEditor (Engine& e, EditorState& s) : engine (e), state (s)
{
    setWantsKeyboardFocus (true);
    setOpaque (true);
    addAndMakeVisible (hScroll);
    addAndMakeVisible (vScroll);
    hScroll.addListener (this);
    vScroll.addListener (this);
    hScroll.setAutoHide (false);
    vScroll.setAutoHide (false);

    auto& sl = sensitivityBar.slider;
    sl.setDoubleClickReturnValue (true, (double) kPolyDefaultSensitivity * 100.0);
    sl.setScrollWheelEnabled (false); // every wheel step would be its own undo step; the wheel scrolls the view
    // a click or drag is one gesture, so one undo step however far the slider travels
    sl.onDragStart = [this] { sensitivityDragging = true; sensitivityUndoPending = true; };
    sl.onDragEnd = [this] { sensitivityDragging = false; };
    sl.onValueChange = [this] { sensitivityChanged(); };
    addChildComponent (sensitivityBar);

    refreshFromEngine();
    startTimerHz (30);
}

// ============================================================ sensitivity slider (note assignment)
NoteEditor::SensitivityBar::SensitivityBar()
{
    slider.setRange (0.0, 100.0, 1.0);
    slider.setValue ((double) kPolyDefaultSensitivity * 100.0, juce::dontSendNotification);
    slider.setColour (juce::Slider::backgroundColourId, theme::border);
    slider.setColour (juce::Slider::trackColourId, theme::assign.withAlpha (0.55f));
    slider.setColour (juce::Slider::thumbColourId, theme::assign);
    const juce::String tip ("Detection sensitivity: how many of the notes the detection found are shown. Lower shows only "
                            "the clearest notes; higher also shows quieter and less certain ones (and more false notes). "
                            "Nothing is analysed again, and notes you edited, added or deleted stay as they are. "
                            "Double-click: back to 50%.");
    slider.setTooltip (tip);
    setTooltip (tip);
    addAndMakeVisible (slider);
}

void NoteEditor::SensitivityBar::paint (juce::Graphics& g)
{
    auto r = getLocalBounds().toFloat().reduced (0.5f);
    g.setColour (theme::panel.withAlpha (0.92f));
    g.fillRoundedRectangle (r, 5.0f);
    g.setColour (theme::assign.withAlpha (0.8f));
    g.drawRoundedRectangle (r, 5.0f, 1.0f);
    r.removeFromLeft (10.0f);
    g.setFont (juce::FontOptions (11.5f, juce::Font::bold));
    g.drawText ("SENSITIVITY", r.removeFromLeft (80.0f), juce::Justification::centredLeft, false);
    g.setColour (theme::text);
    g.setFont (juce::FontOptions (12.0f));
    g.drawText (juce::String (juce::roundToInt (slider.getValue())) + "%", r.removeFromRight (42.0f),
                juce::Justification::centred, false);
}

void NoteEditor::SensitivityBar::resized()
{
    slider.setBounds (getLocalBounds().withTrimmedLeft (92).withTrimmedRight (44).reduced (0, 2));
}

juce::Rectangle<int> NoteEditor::sensitivityBarArea() const
{
    const auto g = gridArea();
    return { g.getRight() - 8 - SensitivityBar::barWidth, g.getBottom() - 30, SensitivityBar::barWidth, SensitivityBar::barHeight };
}

void NoteEditor::updateSensitivityBar()
{
    sensitivityBar.setVisible (inAssignMode());
    if (! sensitivityDragging) // e.g. after undo, or a project loaded
        sensitivityBar.slider.setValue ((double) engine.getPolySensitivity() * 100.0, juce::dontSendNotification);
    sensitivityBar.repaint();
}

void NoteEditor::sensitivityChanged()
{
    const float s = (float) (sensitivityBar.slider.getValue() / 100.0);
    if (s == engine.getPolySensitivity())
        return;
    if (! sensitivityDragging || sensitivityUndoPending)
    {
        engine.pushUndo();
        sensitivityUndoPending = false;
    }
    engine.setPolySensitivity (s);
    hoverNote = dragNote = -1;
    refreshFromEngine(); // show the notes right away, while dragging
    if (state.onNotesEdited) state.onNotesEdited();
}

NoteEditor::~NoteEditor()
{
    hScroll.removeListener (this);
    vScroll.removeListener (this);
}

// ============================================================ geometry
juce::Rectangle<int> NoteEditor::gridArea() const
{
    return getLocalBounds().withTrimmedLeft (keyW).withTrimmedTop (rulerH).withTrimmedRight (scrollW).withTrimmedBottom (scrollW);
}

double NoteEditor::sr() const { return analysis ? analysis->sampleRate : 44100.0; }
float NoteEditor::xForSample (double s) const { return (float) gridArea().getX() + (float) ((s - viewStart) / samplesPerPx); }
double NoteEditor::sampleForX (float x) const { return viewStart + (double) (x - (float) gridArea().getX()) * samplesPerPx; }
float NoteEditor::yForMidi (float m) const { return (float) gridArea().getY() + (topMidi - m) * pxPerSemi; }
float NoteEditor::midiForY (float y) const { return topMidi - (y - (float) gridArea().getY()) / pxPerSemi; }

double NoteEditor::noteFrameToOut (const Note& n, double frame) const
{
    const int hop = analysis->hop;
    const double inS = n.inStart (hop), inE = n.inEnd (hop);
    return n.outStart + (frame * hop - inS) * (n.outEnd - n.outStart) / juce::jmax (1.0, inE - inS);
}

juce::Rectangle<float> NoteEditor::noteBounds (const Note& n) const
{
    const float x0 = xForSample (n.outStart), x1 = xForSample (n.outEnd);
    const float cy = yForMidi (n.center());
    const float h = juce::jmax (pxPerSemi * 0.5f, 5.0f);
    return { x0, cy - h, juce::jmax (2.0f, x1 - x0), h * 2.0f };
}

int NoteEditor::hitNote (juce::Point<float> p, bool& nearLeft, bool& nearRight) const
{
    nearLeft = nearRight = false;
    if (analysis == nullptr)
        return -1;
    for (int i = (int) notes.size() - 1; i >= 0; --i)
    {
        if (notes[(size_t) i].deleted)
            continue;
        const auto b = noteBounds (notes[(size_t) i]);
        if (! b.contains (p))
            continue;
        const float edge = juce::jmin (7.0f, b.getWidth() * 0.25f);
        nearLeft = p.x - b.getX() < edge;
        nearRight = b.getRight() - p.x < edge;
        return i;
    }
    return -1;
}

int NoteEditor::closestLineFrame (const Note& n, juce::Point<float> p, float searchPx, float& distancePx) const
{
    distancePx = 1.0e9f;
    if (analysis == nullptr || n.endFrame <= n.startFrame)
        return -1;
    const auto& a = *analysis;
    const auto slow = slowPitch (a, n);
    const double framesPerSample = (double) (n.endFrame - n.startFrame) / juce::jmax (1.0, n.outEnd - n.outStart);
    const int k0 = juce::jmax (n.startFrame, (int) std::floor (n.startFrame + (sampleForX (p.x - searchPx) - n.outStart) * framesPerSample));
    const int k1 = juce::jmin (n.endFrame - 1, (int) std::ceil (n.startFrame + (sampleForX (p.x + searchPx) - n.outStart) * framesPerSample));
    int best = -1;
    for (int k = k0; k <= k1; ++k)
    {
        const float pitch = editedPitch (a, n, slow, k);
        if (pitch <= 0.0f)
            continue;
        const float d = juce::Point<float> (xForSample (noteFrameToOut (n, k)), yForMidi (pitch)).getDistanceFrom (p);
        if (d < distancePx) { distancePx = d; best = k; }
    }
    return best;
}

double NoteEditor::slideRadiusFrames (const juce::ModifierKeys& mods) const
{
    const double ms = mods.isShiftDown() ? 35.0 : mods.isCommandDown() ? 250.0 : 90.0;
    return analysis ? ms * 0.001 * analysis->sampleRate / analysis->hop : 15.0;
}

double NoteEditor::snapToMagnet (double takeSample, const juce::ModifierKeys& mods) const
{
    if (mods.isAltDown()) // like FL Studio: Alt turns the magnet off for this move
        return takeSample;
    const double rate = sr();
    const double secPerBeat = 60.0 / juce::jmax (1.0, state.bpm());
    const double beats = state.magnetBeats (secPerBeat * rate / samplesPerPx);
    if (beats <= 0.0)
        return takeSample;
    const double grid = beats * secPerBeat * rate, origin = (double) engine.getTakeStart();
    return std::round ((takeSample + origin) / grid) * grid - origin;
}

NoteEditor::Zone NoteEditor::zoneAt (juce::Point<float> p, int& noteIndex, int* lineFrame) const
{
    if (inAssignMode())
    {
        // note assignment works on whole notes
        bool l = false, r = false;
        noteIndex = hitNote (p, l, r);
        return noteIndex >= 0 ? Zone::body : Zone::none;
    }
    if (state.tool == Tool::slide)
    {
        // anywhere above or below a note works: the point of its line nearest the mouse, or else straight above/below it
        noteIndex = -1;
        if (analysis == nullptr || ! gridArea().toFloat().contains (p))
            return Zone::none;
        const double s = sampleForX (p.x);
        for (int i = 0; i < (int) notes.size(); ++i)
        {
            const auto& n = notes[(size_t) i];
            if (n.deleted || s < n.outStart || s >= n.outEnd)
                continue;
            noteIndex = i;
            float d = 0.0f;
            int k = closestLineFrame (n, p, 10.0f, d);
            if (k < 0 || d > 12.0f)
                k = juce::jlimit (n.startFrame, n.endFrame - 1,
                                  (int) std::lround (n.startFrame + (s - n.outStart) / juce::jmax (1.0, n.outEnd - n.outStart) * (n.endFrame - n.startFrame)));
            if (lineFrame != nullptr) *lineFrame = k;
            return Zone::line;
        }
        return Zone::none;
    }

    bool left = false, right = false;
    noteIndex = hitNote (p, left, right);
    if (noteIndex >= 0)
        return left ? Zone::edgeLeft : right ? Zone::edgeRight : Zone::body;
    if (state.tool != Tool::main || analysis == nullptr)
        return Zone::none;
    // with the main tool, the strips just above and below a note reach its vibrato and drift
    for (int i = (int) notes.size() - 1; i >= 0; --i)
    {
        const auto b = noteBounds (notes[(size_t) i]);
        if (notes[(size_t) i].deleted || b.getWidth() < 16.0f || p.x < b.getX() || p.x >= b.getRight())
            continue;
        if (p.y < b.getY() && p.y >= b.getY() - zoneHeight) { noteIndex = i; return Zone::vibrato; }
        if (p.y >= b.getBottom() && p.y < b.getBottom() + zoneHeight) { noteIndex = i; return Zone::drift; }
    }
    // a slide sticking out of its note: grab the line itself
    for (int i = (int) notes.size() - 1; i >= 0; --i)
    {
        const auto& n = notes[(size_t) i];
        const double s = sampleForX (p.x);
        if (n.deleted || s < n.outStart - 6.0 * samplesPerPx || s > n.outEnd + 6.0 * samplesPerPx)
            continue;
        float d = 0.0f;
        const int k = closestLineFrame (n, p, 6.0f, d);
        if (k >= 0 && d <= 6.0f)
        {
            noteIndex = i;
            if (lineFrame != nullptr) *lineFrame = k;
            return Zone::line;
        }
    }
    return Zone::none;
}

// ============================================================ model sync
void NoteEditor::refreshFromEngine()
{
    seenModel = engine.getModelVersion();
    analysis = engine.getAnalysis();
    notes = engine.getNotes();
    spectrum = engine.getSpectrogram (specHop, specMin, specMax);
    if (analysis == nullptr)
        viewInitialised = false;
    else if (! viewInitialised && ! getLocalBounds().isEmpty())
    {
        zoomToFit();
        viewInitialised = true;
    }
    updateScrollBars();
    updateSensitivityBar();
    notifySelection();
    repaint();
}

void NoteEditor::commit()
{
    engine.setNotes (notes);
    seenModel = engine.getModelVersion();
    if (state.onNotesEdited) state.onNotesEdited();
    repaint();
}

void NoteEditor::notifySelection()
{
    if (state.onSelectionChanged) state.onSelectionChanged();
}

std::vector<int> NoteEditor::selectedIndices() const
{
    std::vector<int> r;
    for (int i = 0; i < (int) notes.size(); ++i)
        if (notes[(size_t) i].selected) r.push_back (i);
    return r;
}

void NoteEditor::beginGesture() { engine.pushUndo(); }

void NoteEditor::applyToSelection (const std::function<void (Note&)>& fn, bool pushUndo)
{
    if (selectedIndices().empty())
        return;
    if (pushUndo) engine.pushUndo();
    for (auto& n : notes)
        if (n.selected) fn (n);
    commit();
}

void NoteEditor::selectAll (bool select)
{
    for (auto& n : notes) n.selected = select && ! n.deleted;
    engine.setNotes (notes);
    seenModel = engine.getModelVersion();
    notifySelection();
    repaint();
}

void NoteEditor::setAssignMode (bool on)
{
    if (state.assignMode == on)
        return;
    state.assignMode = on;
    hoverNote = -1;
    hoverZone = Zone::none;
    updateSensitivityBar();
    if (state.onAssignModeChanged) state.onAssignModeChanged();
    repaint();
}

void NoteEditor::deleteSelectedNotes()
{
    if (! isPolyTake() || selectedIndices().empty())
        return;
    engine.pushUndo();
    notes.erase (std::remove_if (notes.begin(), notes.end(), [] (const Note& n) { return n.selected; }), notes.end());
    hoverNote = dragNote = -1;
    commit();
    notifySelection();
}

int NoteEditor::addNoteAt (double takeSample, float midi)
{
    if (! isPolyTake())
        return -1;
    const int idx = engine.addPolyNote (takeSample, -1.0, midi);
    if (idx < 0)
        return -1;
    refreshFromEngine();
    if (state.onNotesEdited) state.onNotesEdited();
    pendingAudition = idx; // hear what was added
    return idx;
}

void NoteEditor::undo() { if (engine.undo()) refreshFromEngine(); }
void NoteEditor::redo() { if (engine.redo()) refreshFromEngine(); }

void NoteEditor::correctPitchMacro (float centreAmount, float driftAmount)
{
    if (analysis == nullptr) return;
    if (selectedIndices().empty()) for (auto& n : notes) n.selected = ! n.deleted;
    engine.pushUndo();
    // Snap: Scale -> the chosen notes; otherwise every note of the chromatic scale (both in the reference tuning)
    Scale chromatic = state.scale;
    chromatic.mask = allNotesMask;
    correctPitch (notes, centreAmount, driftAmount, state.snap == SnapMode::scale ? &state.scale : &chromatic);
    commit();
    notifySelection();
}

void NoteEditor::quantizeTimeMacro (double beatsPerGrid, float amount)
{
    if (analysis == nullptr) return;
    if (selectedIndices().empty()) for (auto& n : notes) n.selected = ! n.deleted;
    engine.pushUndo();
    const double grid = 60.0 / juce::jmax (1.0, state.bpm()) * beatsPerGrid * sr();
    quantizeTime (notes, grid, (double) engine.getTakeStart(), amount, *analysis);
    commit();
}

void NoteEditor::zoomToFit()
{
    const auto g = gridArea();
    if (g.isEmpty())
        return;
    if (analysis == nullptr || notes.empty())
    {
        viewStart = 0.0;
        samplesPerPx = 44100.0 * 8.0 / juce::jmax (1, g.getWidth());
        topMidi = 79.0f;
        pxPerSemi = 14.0f;
        updateScrollBars();
        repaint();
        return;
    }
    const double margin = 0.25 * sr();
    double s0 = notes.front().outStart, s1 = notes.back().outEnd;
    for (auto& n : notes) { s0 = juce::jmin (s0, n.outStart); s1 = juce::jmax (s1, n.outEnd); } // chord notes overlap
    s0 -= margin;
    s1 += margin;
    viewStart = s0;
    samplesPerPx = juce::jmax (8.0, (s1 - s0) / g.getWidth());
    float lo = 200.0f, hi = -200.0f;
    for (auto& n : notes) { lo = juce::jmin (lo, n.center()); hi = juce::jmax (hi, n.center()); }
    lo -= 4.0f; hi += 4.0f;
    pxPerSemi = juce::jlimit (6.0f, 36.0f, (float) g.getHeight() / (hi - lo));
    topMidi = juce::jmin (maxMidi, hi + ((float) g.getHeight() / pxPerSemi - (hi - lo)) * 0.5f);
    updateScrollBars();
    repaint();
}

// ============================================================ painting
void NoteEditor::paint (juce::Graphics& g)
{
    g.fillAll (theme::bg);
    const auto area = gridArea();
    {
        juce::Graphics::ScopedSaveState ss (g);
        g.reduceClipRegion (area);
        paintGrid (g, area);
        if (showSpectrum) paintSpectrum (g, area);
        paintTimeGrid (g, area);
        if (inAssignMode())
            g.fillAll (theme::assign.withAlpha (0.07f)); // note assignment: a different place, at a glance
        paintNotes (g, area);
        paintOverlay (g, area);
    }
    paintRuler (g);
    paintKeyboard (g);
    g.setColour (theme::panel);
    g.fillRect (getWidth() - scrollW, getHeight() - scrollW, scrollW, scrollW);
}

void NoteEditor::paintGrid (juce::Graphics& g, juce::Rectangle<int> area)
{
    // rows are centred on the notes of the reference tuning
    const float off = state.scale.refOffset();
    const int lo = (int) std::floor (midiForY ((float) area.getBottom()) - off), hi = (int) std::ceil (topMidi - off);
    for (int m = lo; m <= hi; ++m)
    {
        const float y0 = yForMidi ((float) m + off + 0.5f), y1 = yForMidi ((float) m + off - 0.5f);
        g.setColour (state.scale.contains (m) ? theme::rowIn : theme::rowOut);
        g.fillRect (juce::Rectangle<float> ((float) area.getX(), y0, (float) area.getWidth(), y1 - y0));
        g.setColour (((m % 12) + 12) % 12 == 0 ? theme::barLine : theme::gridLine.withAlpha (0.6f));
        g.drawHorizontalLine ((int) y1, (float) area.getX(), (float) area.getRight());
    }
}

// Beat and bar lines on the host timeline, plus the magnet's subdivisions. Drawn over the spectrum so they stay visible.
void NoteEditor::paintTimeGrid (juce::Graphics& g, juce::Rectangle<int> area)
{
    const double rate = sr();
    const double secPerBeat = 60.0 / juce::jmax (1.0, state.bpm());
    const int bpb = juce::jmax (1, state.beatsPerBar());
    const double takeStartSec = (double) engine.getTakeStart() / rate;
    const double t0 = takeStartSec + sampleForX ((float) area.getX()) / rate;
    const double t1 = takeStartSec + sampleForX ((float) area.getRight()) / rate;
    const double pxPerBeat = secPerBeat * rate / samplesPerPx;
    const int beatStep = pxPerBeat < 6.0 ? bpb * (pxPerBeat * bpb < 24.0 ? 4 : 1) : 1;
    for (long long b = (long long) std::floor (t0 / secPerBeat); b <= (long long) std::ceil (t1 / secPerBeat); ++b)
    {
        if (b % beatStep != 0) continue;
        const double s = (double) b * secPerBeat * rate - (double) engine.getTakeStart();
        const float x = xForSample (s);
        g.setColour (juce::Colours::white.withAlpha (b % bpb == 0 ? 0.42f : 0.26f));
        g.drawVerticalLine ((int) x, (float) area.getY(), (float) area.getBottom());
    }

    const double grid = state.magnetBeats (pxPerBeat);
    if (grid > 0.0 && grid < 1.0 && grid * pxPerBeat >= 4.0)
    {
        g.setColour (juce::Colours::white.withAlpha (0.15f));
        for (long long k = (long long) std::floor (t0 / (secPerBeat * grid)); k <= (long long) std::ceil (t1 / (secPerBeat * grid)); ++k)
        {
            const double beat = (double) k * grid;
            if (std::abs (beat - std::round (beat)) < 1.0e-6)
                continue; // already drawn as a beat line
            g.drawVerticalLine ((int) xForSample (beat * secPerBeat * rate - (double) engine.getTakeStart()), (float) area.getY(), (float) area.getBottom());
        }
    }
}

void NoteEditor::paintSpectrum (juce::Graphics& g, juce::Rectangle<int> area)
{
    if (! spectrum.isValid())
        return;
    const double rps = (double) spectrum.getHeight() / (specMax - specMin);
    const int c0 = juce::jlimit (0, spectrum.getWidth() - 1, (int) std::floor (sampleForX ((float) area.getX()) / specHop));
    const int c1 = juce::jlimit (c0 + 1, spectrum.getWidth(), (int) std::ceil (sampleForX ((float) area.getRight()) / specHop) + 1);
    const float bottomMidi = midiForY ((float) area.getBottom());
    const int r0 = juce::jlimit (0, spectrum.getHeight() - 1, (int) std::floor ((specMax - topMidi) * rps));
    const int r1 = juce::jlimit (r0 + 1, spectrum.getHeight(), (int) std::ceil ((specMax - bottomMidi) * rps) + 1);

    const float dx0 = xForSample (c0 * specHop - specHop * 0.5), dx1 = xForSample (c1 * specHop - specHop * 0.5);
    const float dy0 = yForMidi ((float) (specMax - r0 / rps)), dy1 = yForMidi ((float) (specMax - r1 / rps));
    // close up the harmonics are useful; zoomed out they are just noise behind the notes
    const double zoomedOut = juce::jlimit (0.0, 1.0, std::log (samplesPerPx / 60.0) / std::log (220.0 / 60.0));
    g.setOpacity ((float) (0.8 - 0.55 * zoomedOut));
    g.setImageResamplingQuality (juce::Graphics::mediumResamplingQuality);
    g.drawImage (spectrum, (int) dx0, (int) dy0, (int) std::ceil (dx1 - dx0), (int) std::ceil (dy1 - dy0),
                 c0, r0, c1 - c0, r1 - r0);
    g.setOpacity (1.0f);
}

void NoteEditor::paintNotes (juce::Graphics& g, juce::Rectangle<int> area)
{
    if (analysis == nullptr)
        return;
    const auto& a = *analysis;
    const float visL = (float) area.getX() - 4.0f, visR = (float) area.getRight() + 4.0f;
    const bool showRaw = drag == Drag::param || drag == Drag::move || drag == Drag::pitchOnly || drag == Drag::bend;

    // voiced pitch that is not part of any note (melodic takes only: polyphonic ones have no single pitch track)
    if (! a.poly)
    {
        std::vector<uint8_t> owned ((size_t) a.numFrames(), 0);
        for (auto& n : notes)
            for (int k = juce::jmax (0, n.startFrame); k < juce::jmin (a.numFrames(), n.endFrame); ++k) owned[(size_t) k] = 1;
        TimeMap tm;
        tm.build (withoutClones (notes), a.hop, a.numSamples);
        juce::Path p;
        bool open = false;
        for (int k = 0; k < a.numFrames(); ++k)
        {
            if (! a.voiced[(size_t) k] || owned[(size_t) k]) { open = false; continue; }
            const float x = xForSample (tm.toOutput ((double) k * a.hop));
            if (x < visL || x > visR) { open = false; continue; }
            const float y = yForMidi (a.midi[(size_t) k]);
            if (! open) p.startNewSubPath (x, y); else p.lineTo (x, y);
            open = true;
        }
        g.setColour (theme::textDim.withAlpha (0.45f));
        g.strokePath (p, juce::PathStrokeType (1.0f));
    }

    const juce::Font labelFont (juce::FontOptions (10.5f));
    for (int i = 0; i < (int) notes.size(); ++i)
    {
        const auto& n = notes[(size_t) i];
        const float x0 = xForSample (n.outStart), x1 = xForSample (n.outEnd);
        if (n.deleted || x1 < visL || x0 > visR)
            continue;
        const float cy = yForMidi (n.center());
        const float gainF = n.muted ? 0.25f : juce::jlimit (0.3f, 1.6f, std::sqrt (juce::Decibels::decibelsToGain (n.gainDb)));
        const int frames = n.endFrame - n.startFrame;
        const int step = juce::jmax (1, (int) ((float) frames / juce::jmax (1.0f, x1 - x0))); // ~1 point per pixel

        // amplitude blob
        juce::Path blob;
        bool first = true;
        std::vector<juce::Point<float>> bottom;
        for (int k = n.startFrame; k <= n.endFrame; k += step)
        {
            const int kk = juce::jmin (k, n.endFrame - 1);
            const float x = k >= n.endFrame ? x1 : xForSample (noteFrameToOut (n, k));
            const float level = noteLevel (a, n, kk);
            float amp = n.isPoly() ? level : std::sqrt (level);
            if (k == n.startFrame || k >= n.endFrame) amp *= 0.4f;
            const float h = juce::jlimit (1.2f, pxPerSemi * 1.1f, amp * pxPerSemi * 0.95f * gainF);
            if (first) blob.startNewSubPath (x, cy - h); else blob.lineTo (x, cy - h);
            first = false;
            bottom.push_back ({ x, cy + h });
            if (k >= n.endFrame) break;
            if (k + step > n.endFrame) k = n.endFrame - step;
        }
        for (auto it = bottom.rbegin(); it != bottom.rend(); ++it) blob.lineTo (*it);
        blob.closeSubPath();

        auto col = n.muted ? theme::blobMuted : (n.selected ? theme::blobSel : theme::blob);
        if (i == hoverNote && ! n.selected) col = col.brighter (0.25f);
        if (n.muted)
        {
            g.setColour (col.withAlpha (0.5f));
            g.strokePath (blob, juce::PathStrokeType (1.0f));
        }
        else
        {
            g.setGradientFill (juce::ColourGradient (col.brighter (0.2f).withAlpha (0.85f), 0, cy - pxPerSemi,
                                                     col.darker (0.3f).withAlpha (0.85f), 0, cy + pxPerSemi, false));
            g.fillPath (blob);
            g.setColour (col.darker (0.6f));
            g.strokePath (blob, juce::PathStrokeType (0.8f));
        }

        // note assignment: every detected note is outlined, so each one reads as a separate object
        if (inAssignMode())
        {
            g.setColour (theme::assign.withAlpha (n.selected ? 1.0f : 0.7f));
            g.drawRoundedRectangle (noteBounds (n).expanded (1.0f, 1.0f), 3.0f, n.selected ? 2.0f : 1.0f);
        }

        // clones: a dashed outline and a tag, so a copy is never mistaken for (or hidden behind) its original
        if (n.clone)
        {
            juce::Path outline, dashed;
            outline.addRoundedRectangle (noteBounds (n).expanded (2.0f, 2.0f), 4.0f);
            const float dashes[] = { 4.0f, 3.0f };
            juce::PathStrokeType (1.5f).createDashedStroke (dashed, outline, dashes, 2);
            g.setColour (theme::formant.withAlpha (n.selected ? 1.0f : 0.8f));
            g.fillPath (dashed);
            if (x1 - x0 > 30.0f)
            {
                g.setFont (juce::FontOptions (9.5f, juce::Font::bold));
                g.drawText ("clone", juce::Rectangle<float> (x0 + 2.0f, cy + pxPerSemi * 0.5f + 2.0f, 40.0f, 11.0f),
                            juce::Justification::left, false);
            }
        }

        // raw (unedited) pitch while editing
        const auto slow = slowPitch (a, n);
        if (showRaw && n.selected)
        {
            juce::Path raw;
            bool open = false;
            for (int k = n.startFrame; k < n.endFrame; ++k)
            {
                const float rawPitch = noteRawMidi (a, n, k);
                if (rawPitch <= 0.0f) { open = false; continue; }
                const float x = xForSample (noteFrameToOut (n, k)), y = yForMidi (rawPitch);
                if (! open) raw.startNewSubPath (x, y); else raw.lineTo (x, y);
                open = true;
            }
            g.setColour (theme::text.withAlpha (0.3f));
            g.strokePath (raw, juce::PathStrokeType (1.0f));
        }

        // edited pitch curve
        juce::Path curve;
        bool open = false;
        for (int k = n.startFrame; k < n.endFrame; ++k)
        {
            const float p = editedPitch (a, n, slow, k);
            if (p <= 0.0f) { open = false; continue; }
            const float x = xForSample (noteFrameToOut (n, k)), y = yForMidi (p);
            if (! open) curve.startNewSubPath (x, y); else curve.lineTo (x, y);
            open = true;
        }
        g.setColour (theme::pitchLine.withAlpha (n.muted ? 0.3f : 0.9f));
        g.strokePath (curve, juce::PathStrokeType (1.5f, juce::PathStrokeType::curved));

        // formant bar
        if (state.tool == Tool::formant || std::abs (n.formant) > 0.01f)
        {
            const float fy = cy - n.formant * pxPerSemi * 0.5f;
            g.setColour (theme::formant);
            g.drawLine (x0 + 3.0f, fy, juce::jmax (x0 + 4.0f, x1 - 3.0f), fy, 2.0f);
        }

        // boundary marker between touching notes
        if (! a.poly && i > 0 && std::abs (notes[(size_t) i - 1].outEnd - n.outStart) < a.hop)
        {
            g.setColour (theme::bg.withAlpha (0.9f));
            g.drawVerticalLine ((int) x0, cy - pxPerSemi * 0.9f, cy + pxPerSemi * 0.9f);
        }

        if (pxPerSemi >= 10.0f && x1 - x0 > 34.0f && ! (i == hoverNote && state.tool == Tool::main && x1 - x0 < 140.0f))
        {
            g.setFont (labelFont);
            g.setColour ((n.selected ? theme::blobSel : theme::text).withAlpha (0.85f));
            const auto label = juce::String (midiToName ((float) state.scale.noteNumber (n.center()))) + " " + centsText (n.center(), state.scale);
            g.drawText (label, juce::Rectangle<float> (x0 + 2.0f, cy - pxPerSemi * 1.1f - 13.0f, 90.0f, 12.0f),
                        juce::Justification::left, false);
        }
    }
}

void NoteEditor::paintOverlay (juce::Graphics& g, juce::Rectangle<int> area)
{
    const auto cap = engine.getCaptureState();
    auto message = [&] (const juce::String& title, const juce::String& sub)
    {
        auto r = area.toFloat().withSizeKeepingCentre (juce::jmin (560.0f, (float) area.getWidth() - 40.0f), 96.0f);
        g.setColour (theme::panel.withAlpha (0.92f));
        g.fillRoundedRectangle (r, 8.0f);
        g.setColour (theme::border);
        g.drawRoundedRectangle (r, 8.0f, 1.0f);
        g.setColour (theme::text);
        g.setFont (juce::FontOptions (18.0f, juce::Font::bold));
        g.drawText (title, r.removeFromTop (52.0f).withTrimmedTop (14.0f), juce::Justification::centred);
        g.setColour (theme::textDim);
        g.setFont (juce::FontOptions (13.0f));
        g.drawFittedText (sub, r.reduced (16.0f, 4.0f).toNearestInt(), juce::Justification::centredTop, 2);
    };

    if (engine.isAnalysing())
    {
        message ("Detecting notes " + juce::String (juce::roundToInt (engine.getAnalysisProgress() * 100.0f)) + "%",
                 "Tracking pitch, finding notes and pitch marks...");
    }
    else if (cap == Engine::CaptureState::capturing)
    {
        message (juce::String::fromUTF8 ("\xe2\x97\x8f Recording ") + juce::String (engine.getCapturedSeconds(), 1) + " s",
                 "Let the song play through the vocal. Stop playback when you're done.");
    }
    else if (cap == Engine::CaptureState::armed)
    {
        message ("Ready to transfer", "Press play in FL Studio. NoteForge records this track's audio while it plays.");
    }
    else if (analysis == nullptr)
    {
        message ("Drop a vocal file here",
                 "Drag it from FL's browser or Explorer (or click Import...). Or put NoteForge first on the track, click TRANSFER and play the vocal.");
    }

    // imported file waiting to be lined up with the song
    if (analysis != nullptr && ! engine.isSynced() && ! engine.isAnalysing())
    {
        auto banner = area.toFloat().removeFromTop (34.0f).reduced (8.0f, 4.0f);
        g.setColour (theme::accent.withAlpha (0.9f));
        g.fillRoundedRectangle (banner, 6.0f);
        g.setColour (juce::Colours::black);
        g.setFont (juce::FontOptions (13.5f, juce::Font::bold));
        g.drawText ("Press play in FL Studio - NoteForge is listening to find where this file sits in your song",
                    banner.reduced (10.0f, 0.0f), juce::Justification::centredLeft);
    }

    // playhead (what is currently being heard)
    if (analysis != nullptr)
    {
        const auto ph = state.playheadSample();
        if (ph >= 0 && state.isPlaying())
        {
            const float x = xForSample ((double) (ph - engine.getTakeStart()));
            g.setColour (theme::playhead);
            g.drawLine (x, (float) area.getY(), x, (float) area.getBottom(), 1.5f);
        }
        {
            // marker line
            const float mx = xForSample (marker);
            const float dashes[] = { 4.0f, 4.0f };
            g.setColour (theme::accent.withAlpha (0.45f));
            g.drawDashedLine (juce::Line<float> (mx, (float) area.getY(), mx, (float) area.getBottom()), dashes, 2, 1.0f);
        }
        if (engine.isPreviewing())
        {
            const float x = xForSample (engine.getPreviewPosition());
            g.setColour (juce::Colours::limegreen.withAlpha (0.8f));
            g.drawLine (x, (float) area.getY(), x, (float) area.getBottom(), 1.0f);
        }
    }

    if (drag == Drag::rubber)
    {
        g.setColour (theme::accent.withAlpha (0.12f));
        g.fillRect (rubberBand);
        g.setColour (theme::accent.withAlpha (0.7f));
        g.drawRect (rubberBand, 1.0f);
    }

    // the part of the pitch line that will move, and the point being held
    if (analysis != nullptr && (drag == Drag::bend || (drag == Drag::none && hoverZone == Zone::line)))
    {
        const int idx = drag == Drag::bend ? dragNote : hoverNote;
        if (juce::isPositiveAndBelow (idx, (int) notes.size()))
        {
            const auto& n = notes[(size_t) idx];
            const double f0 = drag == Drag::bend ? bendFrame : (double) hoverLineFrame;
            const double radius = slideRadiusFrames (juce::ModifierKeys::currentModifiers);
            const auto slow = slowPitch (*analysis, n);
            juce::Path line;
            bool open = false, haveDot = false;
            juce::Point<float> dot;
            double dotDist = 1.0e9;
            for (int k = juce::jmax (n.startFrame, (int) std::ceil (f0 - radius)); k <= juce::jmin (n.endFrame - 1, (int) std::floor (f0 + radius)); ++k)
            {
                const float p = editedPitch (*analysis, n, slow, k);
                if (p <= 0.0f) { open = false; continue; }
                const juce::Point<float> q (xForSample (noteFrameToOut (n, k)), yForMidi (p));
                if (! open) line.startNewSubPath (q); else line.lineTo (q);
                open = true;
                if (std::abs (k - f0) < dotDist) { dotDist = std::abs (k - f0); dot = q; haveDot = true; }
            }
            g.setColour (theme::accent);
            g.strokePath (line, juce::PathStrokeType (2.5f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            if (haveDot)
            {
                g.fillEllipse (juce::Rectangle<float> (10.0f, 10.0f).withCentre (dot));
                g.setColour (juce::Colours::black);
                g.drawEllipse (juce::Rectangle<float> (10.0f, 10.0f).withCentre (dot), 1.0f);
            }
        }
    }

    // while dragging pitch: the row the note will land on
    if ((((drag == Drag::move || drag == Drag::pitchOnly) && pitchEngaged) || (drag == Drag::assignPitch && gestureUndoPushed))
        && juce::isPositiveAndBelow (dragNote, (int) notes.size()))
    {
        const float y = yForMidi (notes[(size_t) dragNote].center());
        g.setColour (theme::accent.withAlpha (0.13f));
        g.fillRect (juce::Rectangle<float> ((float) area.getX(), y - pxPerSemi * 0.5f, (float) area.getWidth(), pxPerSemi));
    }

    // main tool: show what can be grabbed around the note under the mouse
    if (state.tool == Tool::main && ! inAssignMode() && drag == Drag::none && juce::isPositiveAndBelow (hoverNote, (int) notes.size()))
    {
        const auto b = noteBounds (notes[(size_t) hoverNote]);
        if (b.getWidth() >= 16.0f)
        {
            const bool wide = b.getWidth() > 64.0f;
            const float w = wide ? 56.0f : 16.0f;
            const float x = wide ? b.getRight() - w - 8.0f : b.getCentreX() - w * 0.5f;
            auto pill = [&] (float y, const juce::String& text, bool active)
            {
                const juce::Rectangle<float> r (x, y, w, 12.0f);
                g.setColour (active ? theme::accent : theme::panel.withAlpha (0.85f));
                g.fillRoundedRectangle (r, 4.0f);
                g.setColour (active ? juce::Colours::black : theme::text);
                g.setFont (juce::FontOptions (10.0f));
                g.drawText (text, r, juce::Justification::centred, false);
            };
            pill (b.getY() - 13.0f, wide ? "Vibrato" : "~", hoverZone == Zone::vibrato);
            pill (b.getBottom() + 1.0f, wide ? "Drift" : "/", hoverZone == Zone::drift);
        }
    }

    // note assignment: what can be done here
    if (inAssignMode())
    {
        const juce::String head ("NOTE ASSIGNMENT"),
            help (juce::String::fromUTF8 ("Double-click: add a missed note   \xc2\xb7   Drag a note up/down: fix its detected pitch   \xc2\xb7   "
                                          "Delete: remove a note that isn't there   \xc2\xb7   A: done"));
        const juce::Font hf (juce::FontOptions (11.5f, juce::Font::bold)), tf (juce::FontOptions (12.0f));
        const float hw = juce::GlyphArrangement::getStringWidth (hf, head), tw = juce::GlyphArrangement::getStringWidth (tf, help);
        // the sensitivity slider takes the right end of the same row
        const float room = (float) area.getWidth() - 24.0f - (float) SensitivityBar::barWidth;
        auto r = juce::Rectangle<float> ((float) area.getX() + 8.0f, (float) area.getBottom() - 30.0f,
                                         juce::jmax (0.0f, juce::jmin (room, hw + tw + 36.0f)), 22.0f);
        g.setColour (theme::panel.withAlpha (0.92f));
        g.fillRoundedRectangle (r, 5.0f);
        g.setColour (theme::assign.withAlpha (0.8f));
        g.drawRoundedRectangle (r, 5.0f, 1.0f);
        r.removeFromLeft (10.0f);
        g.setFont (hf);
        g.drawText (head, r.removeFromLeft (hw + 14.0f), juce::Justification::centredLeft, false);
        g.setColour (theme::text);
        g.setFont (tf);
        g.drawText (help, r, juce::Justification::centredLeft, true);
    }

    // the value being changed, right next to the mouse
    if (dragReadout.isNotEmpty())
    {
        const juce::Font f (juce::FontOptions (12.5f, juce::Font::bold));
        const float w = juce::GlyphArrangement::getStringWidth (f, dragReadout) + 16.0f;
        auto r = juce::Rectangle<float> (lastMouse.x + 16.0f, lastMouse.y - 28.0f, w, 20.0f);
        r = r.constrainedWithin (area.toFloat());
        g.setColour (theme::panel.withAlpha (0.94f));
        g.fillRoundedRectangle (r, 5.0f);
        g.setColour (theme::accent);
        g.drawRoundedRectangle (r, 5.0f, 1.0f);
        g.setColour (theme::text);
        g.setFont (f);
        g.drawText (dragReadout, r, juce::Justification::centred, false);
    }

    if (state.tool == Tool::split && ! inAssignMode() && hoverNote >= 0)
    {
        const auto mp = getMouseXYRelative().toFloat();
        const auto b = noteBounds (notes[(size_t) hoverNote]);
        g.setColour (theme::text.withAlpha (0.8f));
        const float dashes[] = { 3.0f, 3.0f };
        g.drawDashedLine (juce::Line<float> (mp.x, b.getY() - 6.0f, mp.x, b.getBottom() + 6.0f), dashes, 2, 1.0f);
    }
}

void NoteEditor::paintRuler (juce::Graphics& g)
{
    auto r = juce::Rectangle<int> (keyW, 0, getWidth() - keyW - scrollW, rulerH);
    g.setColour (theme::panel);
    g.fillRect (r);
    g.setColour (theme::border);
    g.drawHorizontalLine (rulerH - 1, (float) r.getX(), (float) r.getRight());

    const double rate = sr();
    const double secPerBeat = 60.0 / juce::jmax (1.0, state.bpm());
    const int bpb = juce::jmax (1, state.beatsPerBar());
    const double secPerBar = secPerBeat * bpb;
    const double takeStartSec = (double) engine.getTakeStart() / rate;
    const double t0 = takeStartSec + sampleForX ((float) r.getX()) / rate;
    const double t1 = takeStartSec + sampleForX ((float) r.getRight()) / rate;
    const double pxPerBar = secPerBar * rate / samplesPerPx;
    const int barStep = pxPerBar >= 40.0 ? 1 : pxPerBar >= 12.0 ? 4 : 16;

    juce::Graphics::ScopedSaveState ss (g);
    g.reduceClipRegion (r);
    g.setFont (juce::FontOptions (11.0f));
    for (long long bar = (long long) std::floor (t0 / secPerBar); bar <= (long long) std::ceil (t1 / secPerBar); ++bar)
    {
        if (bar < 0 || bar % barStep != 0) continue;
        const float x = xForSample ((double) bar * secPerBar * rate - (double) engine.getTakeStart());
        g.setColour (theme::textDim);
        g.drawVerticalLine ((int) x, (float) rulerH - 14.0f, (float) rulerH);
        g.setColour (theme::text);
        g.drawText (juce::String (bar + 1), (int) x + 3, 2, 40, rulerH - 6, juce::Justification::left);
    }

    // small ridges between the bar numbers: beats, and the magnet's subdivisions (16ths when it is off)
    {
        const double pxPerBeat = secPerBeat * rate / samplesPerPx;
        const double magnet = state.magnetBeats (pxPerBeat);
        const double sub = magnet > 0.0 && magnet < 1.0 ? magnet : 0.25;
        const double origin = (double) engine.getTakeStart();
        const double tickBeats = sub * pxPerBeat >= 5.0 ? sub : pxPerBeat >= 5.0 ? 1.0 : 0.0;
        if (tickBeats > 0.0)
            for (long long k = (long long) std::floor (t0 / (secPerBeat * tickBeats)); k <= (long long) std::ceil (t1 / (secPerBeat * tickBeats)); ++k)
            {
                const double beat = (double) k * tickBeats;
                const bool wholeBeat = std::abs (beat - std::round (beat)) < 1.0e-6;
                if (beat < 0.0 || (wholeBeat && (long long) std::llround (beat) % bpb == 0))
                    continue; // bars already have their own line
                g.setColour (theme::textDim.withAlpha (wholeBeat ? 0.9f : 0.55f));
                g.drawVerticalLine ((int) xForSample (beat * secPerBeat * rate - origin), (float) rulerH - (wholeBeat ? 10.0f : 7.0f), (float) rulerH);
            }
    }

    // take extent
    if (analysis != nullptr)
    {
        const float x0 = xForSample (0.0), x1 = xForSample ((double) analysis->numSamples);
        g.setColour (theme::accent.withAlpha (0.5f));
        g.fillRect (juce::Rectangle<float> (x0, (float) rulerH - 3.0f, x1 - x0, 3.0f));

        // playback marker tab (like FL's song position marker)
        const float mx = xForSample (marker);
        juce::Path tab;
        tab.addRoundedRectangle (mx - 6.0f, 2.0f, 12.0f, 9.0f, 2.0f);
        tab.addTriangle (mx - 6.0f, 10.0f, mx + 6.0f, 10.0f, mx, (float) rulerH - 2.0f);
        g.setColour (engine.isPreviewing() ? juce::Colours::limegreen : theme::accent);
        g.fillPath (tab);
        g.setColour (theme::bg);
        g.strokePath (tab, juce::PathStrokeType (1.0f));
    }
}

void NoteEditor::paintKeyboard (juce::Graphics& g)
{
    auto r = juce::Rectangle<int> (0, rulerH, keyW, getHeight() - rulerH - scrollW);
    g.setColour (theme::panel);
    g.fillRect (0, 0, keyW, rulerH);
    juce::Graphics::ScopedSaveState ss (g);
    g.reduceClipRegion (r);
    const float off = state.scale.refOffset();
    const int lo = (int) std::floor (midiForY ((float) r.getBottom()) - off), hi = (int) std::ceil (topMidi - off);
    g.setFont (juce::FontOptions (10.0f));
    for (int m = lo; m <= hi; ++m)
    {
        const float y0 = yForMidi ((float) m + off + 0.5f), y1 = yForMidi ((float) m + off - 0.5f);
        const bool black = isBlackKey (m);
        const bool inScale = state.scale.contains (m);
        auto c = black ? juce::Colour (0xff2b2e35) : juce::Colour (0xffc9ced8);
        if (! inScale) c = c.interpolatedWith (theme::bg, 0.45f);
        if (m == soundingKey) c = theme::accent;
        g.setColour (c);
        g.fillRect (juce::Rectangle<float> (0.0f, y0, (float) keyW - 1.0f, y1 - y0));
        g.setColour (theme::bg.withAlpha (0.6f));
        g.drawHorizontalLine ((int) y1, 0.0f, (float) keyW);
        const bool isC = ((m % 12) + 12) % 12 == 0;
        if ((isC && pxPerSemi >= 8.0f) || pxPerSemi >= 12.0f)
        {
            // C gets its octave number; the other keys get their letter when there is room
            g.setColour (black ? theme::text.withAlpha (inScale ? 0.8f : 0.4f) : juce::Colour (0xff2b2e35));
            const auto name = juce::String (midiToName ((float) m));
            g.drawText (isC ? name : name.dropLastCharacters (m >= 0 && m < 12 ? 2 : 1),
                        juce::Rectangle<float> (2.0f, y0, (float) keyW - 6.0f, y1 - y0), juce::Justification::centredRight, false);
        }
        if (inScale && state.scale.mask != allNotesMask && pxPerSemi >= 7.0f)
        {
            g.setColour (theme::accent.withAlpha (0.8f));
            g.fillEllipse (4.0f, (y0 + y1) * 0.5f - 2.0f, 4.0f, 4.0f);
        }
    }
    g.setColour (theme::border);
    g.drawVerticalLine (keyW - 1, (float) r.getY(), (float) r.getBottom());
}

void NoteEditor::resized()
{
    hScroll.setBounds (keyW, getHeight() - scrollW, getWidth() - keyW - scrollW, scrollW);
    sensitivityBar.setBounds (sensitivityBarArea());
    vScroll.setBounds (getWidth() - scrollW, rulerH, scrollW, getHeight() - rulerH - scrollW);
    if (analysis != nullptr && ! viewInitialised)
    {
        zoomToFit();
        viewInitialised = true;
    }
    updateScrollBars();
}

void NoteEditor::updateScrollBars()
{
    const auto g = gridArea();
    const double total = analysis ? (double) analysis->numSamples : 44100.0 * 8.0;
    const double visible = g.getWidth() * samplesPerPx;
    // the view stops at the start of the audio (a few pixels of room so the marker tab at 0 is not cut in half)
    const double leftLimit = -8.0 * samplesPerPx;
    viewStart = juce::jmax (viewStart, leftLimit);
    hScroll.setRangeLimits (leftLimit, juce::jmax (total, viewStart + visible), juce::dontSendNotification);
    hScroll.setCurrentRange (viewStart, visible, juce::dontSendNotification);
    const double visSemis = g.getHeight() / (double) pxPerSemi;
    vScroll.setRangeLimits (0.0, maxMidi - minMidi, juce::dontSendNotification);
    vScroll.setCurrentRange (maxMidi - topMidi, visSemis, juce::dontSendNotification);
}

void NoteEditor::scrollBarMoved (juce::ScrollBar* bar, double start)
{
    if (bar == &hScroll) viewStart = start;
    else topMidi = maxMidi - (float) start;
    repaint();
}

// ============================================================ interaction
void NoteEditor::audition (const Note& n)
{
    if (state.auditionOnClick && ! state.isPlaying())
        engine.startPreview (n.outStart, n.outEnd);
}

void NoteEditor::mouseMove (const juce::MouseEvent& e)
{
    int h = -1, lineFrame = -1;
    const Zone zone = zoneAt (e.position, h, &lineFrame);
    const bool l = zone == Zone::edgeLeft, r = zone == Zone::edgeRight;
    if (h != hoverNote || zone != hoverZone || lineFrame != hoverLineFrame || state.tool == Tool::split)
    {
        hoverNote = h;
        hoverZone = zone;
        hoverLineFrame = lineFrame;
        repaint();
    }
    if (inAssignMode())
        setMouseCursor (h >= 0 ? juce::MouseCursor::UpDownResizeCursor : juce::MouseCursor::CrosshairCursor);
    else if (zone == Zone::vibrato || zone == Zone::drift || zone == Zone::line)
        setMouseCursor (juce::MouseCursor::UpDownResizeCursor);
    else if (h >= 0 && (l || r) && (state.tool == Tool::main || state.tool == Tool::time))
        setMouseCursor (juce::MouseCursor::LeftRightResizeCursor);
    else if (h >= 0 && state.tool == Tool::split && toolAvailable (Tool::split))
        setMouseCursor (juce::MouseCursor::IBeamCursor);
    else if (h >= 0 && (state.tool == Tool::modulation || state.tool == Tool::drift || state.tool == Tool::formant || state.tool == Tool::amplitude || state.tool == Tool::pitch))
        setMouseCursor (juce::MouseCursor::UpDownResizeCursor);
    else if (h >= 0)
        setMouseCursor (juce::MouseCursor::DraggingHandCursor);
    else
        setMouseCursor (juce::MouseCursor::NormalCursor);
}

void NoteEditor::mouseExit (const juce::MouseEvent&)
{
    if (hoverNote >= 0 || hoverZone != Zone::none)
    {
        hoverNote = -1;
        hoverZone = Zone::none;
        repaint();
    }
}

void NoteEditor::showEditMenu (int noteIndex, juce::Point<float> position)
{
    if (noteIndex >= 0 && ! notes[(size_t) noteIndex].selected)
    {
        for (auto& n : notes) n.selected = false;
        notes[(size_t) noteIndex].selected = true;
        engine.setNotes (notes);
        seenModel = engine.getModelVersion();
        notifySelection();
        repaint();
    }

    juce::PopupMenu m;
    if (noteIndex >= 0)
    {
        const auto& n = notes[(size_t) noteIndex];
        const bool canMerge = canMergeWithNext (notes, noteIndex, *analysis);
        m.addItem (1, "Snap to nearest note");
        m.addItem (2, "Flatten vibrato");
        m.addItem (3, "Straighten pitch drift");
        m.addSeparator();
        const bool timing = ! isPolyTake(); // chord notes are never joined: nothing to cut apart
        m.addItem (4, "Split here");
        m.addItem (5, isPolyTake() ? "Merge with next note of the same pitch" : "Merge with next note", canMerge);
        m.addItem (10, "Cut from next note", timing && noteIndex + 1 < (int) notes.size() && canCutBetween (n, notes[(size_t) noteIndex + 1], analysis->hop));
        m.addItem (11, "Cut from previous note", timing && noteIndex > 0 && canCutBetween (notes[(size_t) noteIndex - 1], n, analysis->hop));
        m.addItem (6, n.muted ? "Unmute" : "Mute");
        m.addItem (7, "Reset note");
        m.addItem (9, "Clear slide shape", ! n.bend.empty());
        juce::PopupMenu cloneMenu;
        cloneMenu.addItem (20, "Third above (in key)");
        cloneMenu.addItem (21, "Fifth above (in key)");
        cloneMenu.addItem (22, "Octave above");
        cloneMenu.addItem (23, "Octave below");
        cloneMenu.addItem (24, "Same pitch (then drag it)");
        m.addSubMenu ("Clone note (for harmonies)", cloneMenu);
        m.addItem (15, n.clone ? "Delete clone" : "Delete note");
        if (isPolyTake())
            m.addItem (12, "Remove note (not really played)", inAssignMode());
        m.addSeparator();
    }
    if (isPolyTake())
        m.addItem (13, "Note assignment mode (A)", true, inAssignMode());
    m.addItem (8, "Select all notes");
    juce::PopupMenu tools;
    const char* names[] = { "Main", "Pitch", "Time", "Vibrato", "Drift", "Formant", "Volume", "Split", "Slide" };
    for (int i = 0; i < 9; ++i)
        tools.addItem (100 + i, names[i], toolAvailable ((Tool) i), (int) state.tool == i);
    m.addSubMenu ("Tool", tools);

    const auto screen = localPointToGlobal (position.toInt());
    const double clickSample = snapToMagnet (sampleForX (position.x), juce::ModifierKeys::currentModifiers);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetScreenArea ({ screen.x, screen.y, 1, 1 }),
                     [safe = juce::Component::SafePointer<NoteEditor> (this), noteIndex, clickSample] (int choice)
                     {
                         if (safe != nullptr && choice != 0)
                             safe->runEditMenuChoice (choice, noteIndex, clickSample);
                     });
}

void NoteEditor::runEditMenuChoice (int choice, int noteIndex, double clickSample)
{
    if (choice >= 100)
    {
        state.tool = (Tool) (choice - 100);
        if (state.onToolChanged) state.onToolChanged();
        repaint();
        return;
    }
    if (choice == 8) { selectAll (true); return; }
    if (choice == 13) { setAssignMode (! state.assignMode); return; }
    if (analysis == nullptr || ! juce::isPositiveAndBelow (noteIndex, (int) notes.size()))
        return;

    if (isPolyTake() && (choice == 10 || choice == 11))
        return;
    switch (choice)
    {
        case 1: applyToSelection ([this] (Note& n) { n.pitchOffset += (state.snap == SnapMode::off ? state.scale.nearestNote (n.center()) : state.snapPitch (n.center())) - n.center(); }); break;
        case 2: applyToSelection ([] (Note& n) { n.modScale = 0.0f; }); break;
        case 3: applyToSelection ([] (Note& n) { n.driftScale = 0.0f; }); break;
        case 4:
        {
            const auto& n = notes[(size_t) noteIndex];
            const double frac = (clickSample - n.outStart) / juce::jmax (1.0, n.outEnd - n.outStart);
            const int frame = (int) std::lround (n.startFrame + frac * (n.endFrame - n.startFrame));
            engine.pushUndo();
            for (auto& o : notes) o.selected = false;
            splitNote (notes, noteIndex, frame, *analysis);
            commit();
            notifySelection();
            break;
        }
        case 5:
            engine.pushUndo();
            mergeWithNext (notes, noteIndex, *analysis);
            commit();
            notifySelection();
            break;
        case 6: { const bool mute = ! notes[(size_t) noteIndex].muted; applyToSelection ([mute] (Note& n) { n.muted = mute; }); break; }
        case 7: applyToSelection ([] (Note& n) { resetNote (n); }); break;
        case 9: applyToSelection ([] (Note& n) { n.bend.clear(); }); break;
        case 12: deleteSelectedNotes(); break;
        case 20: case 21: case 22: case 23: case 24:
        {
            engine.pushUndo();
            const int ci = cloneNote (notes, noteIndex, *analysis);
            if (ci >= 0)
            {
                auto& c = notes[(size_t) ci];
                const float from = c.center();
                const float to = choice == 20 ? state.scale.snap (from + 3.5f)   // major or minor third, whichever is in key
                               : choice == 21 ? state.scale.snap (from + 7.0f)
                               : choice == 22 ? from + 12.0f
                               : choice == 23 ? from - 12.0f
                                              : from;
                c.pitchOffset += to - from;
            }
            commit();
            notifySelection();
            break;
        }
        case 15:
        {
            // clones go away; a recorded note is silenced and hidden (its place in the take stays, undo brings it back)
            engine.pushUndo();
            notes.erase (std::remove_if (notes.begin(), notes.end(), [] (const Note& o) { return o.selected && o.clone; }), notes.end());
            for (auto& o : notes)
                if (o.selected)
                {
                    o.deleted = o.muted = true;
                    o.selected = false;
                }
            hoverNote = dragNote = -1;
            commit();
            notifySelection();
            break;
        }
        case 10:
        case 11:
        {
            const int left = choice == 10 ? noteIndex : noteIndex - 1;
            engine.pushUndo();
            cutBetweenNotes (notes, left, *analysis);
            commit();
            break;
        }
        default: break;
    }
}

void NoteEditor::mouseDown (const juce::MouseEvent& e)
{
    grabKeyboardFocus();
    dragStart = lastMouse = e.position;
    dragReadout.clear();
    pendingAudition = -1;
    drag = Drag::none;
    gestureUndoPushed = false;
    timeEngaged = pitchEngaged = fineDrag = false;
    if (e.position.x < (float) keyW && e.position.y > (float) rulerH)
    {
        // click = hear the key; shift+click also turns that note on/off for snapping and correction
        const int m = state.scale.noteNumber (midiForY (e.position.y));
        if (e.mods.isShiftDown())
        {
            // shift+click only toggles the note for tuning - no sound
            if (state.toggleNote) state.toggleNote (((m % 12) + 12) % 12);
            repaint();
            return;
        }
        if (state.playNote)
        {
            state.playNote (m, true);
            soundingKey = m;
            drag = Drag::keys;
        }
        repaint();
        return;
    }
    if (e.position.y < (float) rulerH && e.position.x >= (float) keyW && analysis != nullptr)
    {
        setMarker (snapToMagnet (sampleForX (e.position.x), e.mods), true);
        drag = Drag::marker;
        return;
    }
    if (! gridArea().contains (e.getPosition()) || analysis == nullptr)
        return;

    if (e.mods.isMiddleButtonDown() || (e.mods.isAltDown() && e.mods.isCommandDown()))
    {
        drag = Drag::scrollView;
        dragInitial.clear();
        rubberBand = { (float) viewStart, topMidi, 0, 0 }; // stash view origin
        return;
    }

    int hit = -1, grabbedFrame = -1;
    const Zone zone = zoneAt (e.position, hit, &grabbedFrame);
    const bool nearL = zone == Zone::edgeLeft, nearR = zone == Zone::edgeRight;

    if (e.mods.isPopupMenu())
    {
        showEditMenu (hit, e.position);
        return;
    }

    if (inAssignMode() && hit >= 0)
    {
        // note assignment: select, then drag up/down to correct what was detected
        auto& an = notes[(size_t) hit];
        if (! an.selected)
        {
            if (! e.mods.isShiftDown() && ! e.mods.isCommandDown())
                for (auto& n : notes) n.selected = false;
            an.selected = true;
        }
        else if (e.mods.isCommandDown())
            an.selected = false;
        notifySelection();
        dragInitial = notes;
        dragNote = hit;
        drag = Drag::assignPitch;
        repaint();
        return;
    }

    if (state.tool == Tool::split && ! inAssignMode())
    {
        if (hit < 0) return;
        // on the line where two joined notes meet (melodic takes): cut them apart
        const int leftOfCut = nearL ? hit - 1 : nearR ? hit : -1;
        if (! e.mods.isAltDown() && ! isPolyTake() && leftOfCut >= 0 && leftOfCut + 1 < (int) notes.size()
            && canCutBetween (notes[(size_t) leftOfCut], notes[(size_t) leftOfCut + 1], analysis->hop))
        {
            engine.pushUndo();
            cutBetweenNotes (notes, leftOfCut, *analysis);
            commit();
            notifySelection();
            return;
        }
        engine.pushUndo();
        auto& n = notes[(size_t) hit];
        if (e.mods.isAltDown())
            mergeWithNext (notes, hit, *analysis);
        else
        {
            // convert the click position back to an original analysis frame within this note
            const double out = snapToMagnet (sampleForX (e.position.x), e.mods);
            const double frac = (out - n.outStart) / juce::jmax (1.0, n.outEnd - n.outStart);
            const int frame = (int) std::lround (n.startFrame + frac * (n.endFrame - n.startFrame));
            for (auto& o : notes) o.selected = false;
            splitNote (notes, hit, frame, *analysis);
        }
        commit();
        notifySelection();
        return;
    }

    if (hit < 0)
    {
        if (! e.mods.isShiftDown() && ! e.mods.isCommandDown())
            for (auto& n : notes) n.selected = false;
        dragInitial = notes;
        drag = Drag::rubber;
        rubberBand = { e.position, e.position };
        notifySelection();
        repaint();
        return;
    }

    auto& hn = notes[(size_t) hit];
    if (! hn.selected)
    {
        if (! e.mods.isShiftDown() && ! e.mods.isCommandDown())
            for (auto& n : notes) n.selected = false;
        hn.selected = true;
    }
    else if (e.mods.isCommandDown())
        hn.selected = false;
    notifySelection();

    dragInitial = notes;
    dragNote = hit;
    if (zone == Zone::line)
    {
        drag = Drag::bend;
        bendFrame = (double) grabbedFrame;
        repaint();
        return;
    }
    switch (state.tool)
    {
        case Tool::main:
            if (zone == Zone::vibrato || zone == Zone::drift)
            {
                drag = Drag::param;
                dragTool = zone == Zone::vibrato ? Tool::modulation : Tool::drift;
            }
            else
                drag = nearL ? Drag::stretchLeft : nearR ? Drag::stretchRight : Drag::move;
            break;
        case Tool::time:
            drag = nearL ? Drag::stretchLeft : nearR ? Drag::stretchRight : Drag::timeOnly;
            break;
        case Tool::formant:
        case Tool::split:
            drag = Drag::param;
            dragTool = state.tool;
            break;
        case Tool::pitch:
            drag = Drag::pitchOnly;
            break;
        default:
            drag = Drag::param;
            dragTool = state.tool;
            break;
    }
    if (hn.selected && (state.tool == Tool::main || state.tool == Tool::pitch) && zone == Zone::body)
        audition (hn);
    repaint();
}

void NoteEditor::mouseDrag (const juce::MouseEvent& e)
{
    if (drag == Drag::none || (analysis == nullptr && drag != Drag::keys))
        return;
    if (drag == Drag::keys)
    {
        const int m = state.scale.noteNumber (midiForY (e.position.y));
        if (m != soundingKey && state.playNote)
        {
            state.playNote (soundingKey, false);
            state.playNote (m, true);
            soundingKey = m;
            repaint();
        }
        return;
    }
    if (drag == Drag::marker)
    {
        dragMarkerTo (e.position.x);
        return;
    }
    const float dx = e.position.x - dragStart.x, dy = e.position.y - dragStart.y;
    lastMouse = e.position;
    auto ensureUndo = [this]
    {
        if (! gestureUndoPushed) { engine.pushUndo(); gestureUndoPushed = true; }
    };

    switch (drag)
    {
        case Drag::scrollView:
            viewStart = rubberBand.getX() - dx * samplesPerPx;
            topMidi = juce::jlimit (minMidi + 6.0f, maxMidi, rubberBand.getY() + dy / pxPerSemi);
            updateScrollBars();
            repaint();
            return;

        case Drag::rubber:
        {
            rubberBand = juce::Rectangle<float> (dragStart, e.position);
            for (size_t i = 0; i < notes.size(); ++i)
                notes[i].selected = ! notes[i].deleted && (dragInitial[i].selected || noteBounds (notes[i]).intersects (rubberBand));
            notifySelection();
            repaint();
            return;
        }

        case Drag::move:
        case Drag::pitchOnly:
        case Drag::timeOnly:
        {
            // A move starts in whichever direction the hand went first. Changing pitch must not nudge the note
            // sideways by accident (or the reverse): the other direction takes a clear, deliberate move.
            // Shift: fine pitch, one pixel = one cent with no snapping. It stays on until the mouse is let go,
            // so lifting Shift a moment before the button does not throw the fine adjustment away.
            if (drag != Drag::timeOnly && e.mods.isShiftDown() && ! fineDrag)
            {
                fineDrag = true;
                fineFromDy = pitchEngaged ? dy : 0.0f;
                fineFromDelta = pitchEngaged ? notes[(size_t) dragNote].pitchOffset - dragInitial[(size_t) dragNote].pitchOffset : 0.0f;
            }
            const float pitchPx = fineDrag ? 1.5f : juce::jmax (3.0f, pxPerSemi * 0.35f);
            if (drag == Drag::timeOnly)
                timeEngaged = timeEngaged || std::abs (dx) > 2.0f;
            else if (drag == Drag::pitchOnly)
                pitchEngaged = pitchEngaged || std::abs (dy) > pitchPx;
            else
            {
                if (! timeEngaged && ! fineDrag && (pitchEngaged ? (std::abs (dx) > 36.0f && std::abs (dx) > 2.0f * std::abs (dy))
                                                   : (std::abs (dx) > 8.0f && std::abs (dx) > std::abs (dy))))
                    timeEngaged = true;
                if (! pitchEngaged && (timeEngaged && ! fineDrag ? std::abs (dy) > juce::jmax (12.0f, pxPerSemi * 1.2f) : std::abs (dy) > pitchPx))
                    pitchEngaged = true;
            }
            if (! timeEngaged && ! pitchEngaged)
                return;
            ensureUndo();
            notes = dragInitial;
            if (timeEngaged)
            {
                const double from = dragInitial[(size_t) dragNote].outStart;
                moveNotesInTime (notes, dragInitial, snapToMagnet (from + dx * samplesPerPx, e.mods) - from, *analysis);
            }
            if (pitchEngaged)
            {
                const auto& anchor = dragInitial[(size_t) dragNote];
                float target = anchor.center() - dy / pxPerSemi;
                if (! e.mods.isAltDown())
                    target = state.snapPitch (target);
                const float delta = fineDrag ? fineFromDelta - std::round (dy - fineFromDy) * 0.01f : target - anchor.center();
                for (size_t i = 0; i < notes.size(); ++i)
                    if (notes[i].selected) notes[i].pitchOffset = dragInitial[i].pitchOffset + delta;
            }
            commit();
            {
                const auto& n = notes[(size_t) dragNote];
                juce::String text;
                if (pitchEngaged) text << midiToName ((float) state.scale.noteNumber (n.center())) << " " << centsText (n.center(), state.scale);
                if (pitchEngaged && fineDrag && centsText (n.center(), state.scale).isNotEmpty()) text << " cents";
                if (timeEngaged)
                {
                    const int ms = juce::roundToInt ((n.outStart - dragInitial[(size_t) dragNote].outStart) / sr() * 1000.0);
                    if (text.isNotEmpty()) text << "   ";
                    text << (ms > 0 ? "+" : "") << ms << " ms";
                }
                dragReadout = text;
            }
            return;
        }

        case Drag::stretchLeft:
        case Drag::stretchRight:
            ensureUndo();
            {
                const auto& o = dragInitial[(size_t) dragNote];
                const double edge = drag == Drag::stretchLeft ? o.outStart : o.outEnd;
                stretchNoteEdge (notes, dragInitial, dragNote, drag == Drag::stretchLeft, snapToMagnet (edge + dx * samplesPerPx, e.mods) - edge, *analysis);
            }
            commit();
            {
                const auto& n = notes[(size_t) dragNote];
                const auto& o = dragInitial[(size_t) dragNote];
                const int ms = juce::roundToInt ((n.outEnd - n.outStart) / sr() * 1000.0);
                const int change = juce::roundToInt (((n.outEnd - n.outStart) - (o.outEnd - o.outStart)) / sr() * 1000.0);
                dragReadout = "Length " + juce::String (ms) + " ms (" + (change >= 0 ? "+" : "") + juce::String (change) + ")";
            }
            return;

        case Drag::bend:
        {
            if (std::abs (dy) < 1.0f && ! gestureUndoPushed)
                return;
            ensureUndo();
            const float semis = -dy / pxPerSemi;
            pullPitchLine (notes[(size_t) dragNote], dragInitial[(size_t) dragNote], bendFrame, slideRadiusFrames (e.mods), semis);
            commit();
            dragReadout = "Slide " + juce::String (semis >= 0.0f ? "+" : "") + juce::String (semis, 1) + " st";
            return;
        }

        case Drag::param:
        {
            if (std::abs (dy) < 2.0f && ! gestureUndoPushed)
                return;
            ensureUndo();
            const float v = -dy * (e.mods.isShiftDown() ? 0.2f : 1.0f);
            for (size_t i = 0; i < notes.size(); ++i)
            {
                if (! notes[i].selected) continue;
                const auto& o = dragInitial[i];
                auto& n = notes[i];
                switch (dragTool)
                {
                    case Tool::modulation: n.modScale = juce::jlimit (0.0f, 3.0f, o.modScale + v / 100.0f); break;
                    case Tool::drift:      n.driftScale = juce::jlimit (0.0f, 3.0f, o.driftScale + v / 100.0f); break;
                    case Tool::formant:    n.formant = juce::jlimit (-12.0f, 12.0f, o.formant + v / 15.0f); break;
                    case Tool::amplitude:  n.gainDb = juce::jlimit (-48.0f, 12.0f, o.gainDb + v / 5.0f); break;
                    default: break;
                }
            }
            commit();
            notifySelection();
            {
                const auto& n = notes[(size_t) dragNote];
                switch (dragTool)
                {
                    case Tool::modulation: dragReadout = "Vibrato " + juce::String (juce::roundToInt (n.modScale * 100.0f)) + "%"; break;
                    case Tool::drift:      dragReadout = "Drift " + juce::String (juce::roundToInt (n.driftScale * 100.0f)) + "%"; break;
                    case Tool::formant:    dragReadout = "Formant " + juce::String (n.formant, 1) + " st"; break;
                    case Tool::amplitude:  dragReadout = "Volume " + juce::String (n.gainDb, 1) + " dB"; break;
                    default: break;
                }
            }
            return;
        }

        case Drag::assignPitch:
        {
            const int semis = (int) std::lround (-dy / pxPerSemi);
            if (semis == 0 && ! gestureUndoPushed)
                return;
            ensureUndo();
            notes = dragInitial;
            if (semis != 0)
                for (auto& n : notes)
                    if (n.selected) reassignPolyPitch (n, semis);
            commit();
            notifySelection();
            const auto& n = notes[(size_t) dragNote];
            dragReadout = "Detected as " + juce::String (midiToName ((float) state.scale.noteNumber (n.center())))
                          + " (" + (semis > 0 ? "+" : "") + juce::String (semis) + " st)";
            return;
        }

        case Drag::none:
            return;
    }
}

void NoteEditor::mouseUp (const juce::MouseEvent&)
{
    if (drag == Drag::keys && state.playNote && soundingKey >= 0)
        state.playNote (soundingKey, false);
    soundingKey = -1;
    if (drag == Drag::marker)
        setMarker (marker, true); // jump the running preview to where the marker was dropped
    if (drag == Drag::rubber)
    {
        engine.setNotes (notes);
        seenModel = engine.getModelVersion();
    }
    // after moving a note's pitch, play it back so you hear the result right away
    if (((drag == Drag::move || drag == Drag::pitchOnly) && pitchEngaged) || ((drag == Drag::bend || drag == Drag::assignPitch) && gestureUndoPushed))
        pendingAudition = dragNote;
    dragReadout.clear();
    drag = Drag::none;
    notifySelection();
    repaint();
}

double NoteEditor::markerSongSeconds() const
{
    const double rate = engine.getTakeRate() > 0.0 ? engine.getTakeRate() : sr();
    return ((double) engine.getTakeStart() + marker) / rate;
}

void NoteEditor::dragMarkerTo (float x)
{
    // dragging past the left/right edge scrolls the view along with the marker (faster the further out)
    const auto g = gridArea();
    const float edge = 24.0f;
    float over = 0.0f;
    if (x < (float) g.getX() + edge) over = x - ((float) g.getX() + edge);
    else if (x > (float) g.getRight() - edge) over = x - ((float) g.getRight() - edge);
    if (over != 0.0f && analysis != nullptr)
    {
        const double step = (double) juce::jlimit (-60.0f, 60.0f, over * 0.5f) * samplesPerPx;
        const double maxStart = (double) analysis->numSamples - g.getWidth() * samplesPerPx * 0.5;
        viewStart = juce::jlimit (-g.getWidth() * samplesPerPx * 0.5, juce::jmax (0.0, maxStart), viewStart + step);
        updateScrollBars();
    }
    setMarker (snapToMagnet (sampleForX (juce::jlimit ((float) g.getX(), (float) g.getRight(), x)), juce::ModifierKeys::currentModifiers), false);
}

double NoteEditor::currentMagnetBeats() const
{
    return state.magnetBeats (60.0 / juce::jmax (1.0, state.bpm()) * sr() / samplesPerPx);
}

bool NoteEditor::spaceBar()
{
    if (engine.isPreviewing())
    {
        engine.stopPreview();
        repaint();
        return true;
    }
    if (state.hostLinked() || ! state.isPlaying())
    {
        togglePreview();
        return true;
    }
    return false; // FL is playing and there is no link: FL's own Space shortcut should get it
}

void NoteEditor::focusPitchOnVisibleNotes()
{
    const auto g = gridArea();
    const double s0 = sampleForX ((float) g.getX()), s1 = sampleForX ((float) g.getRight());
    float lo = 200.0f, hi = -200.0f;
    for (auto& n : notes)
        if (n.outEnd > s0 && n.outStart < s1) { lo = juce::jmin (lo, n.center()); hi = juce::jmax (hi, n.center()); }
    if (hi < lo)
        return;
    lo -= 3.0f;
    hi += 3.0f;
    if (hi - lo < 14.0f) { const float mid = (lo + hi) * 0.5f; lo = mid - 7.0f; hi = mid + 7.0f; }
    pxPerSemi = juce::jlimit (6.0f, 36.0f, (float) g.getHeight() / (hi - lo));
    topMidi = juce::jmin (maxMidi, hi + ((float) g.getHeight() / pxPerSemi - (hi - lo)) * 0.5f);
}

void NoteEditor::togglePreview()
{
    if (state.hostLinked())
    {
        // FL link: play/stop FL itself, starting from the marker (with the whole beat)
        engine.stopPreview();
        if (state.isPlaying()) { if (state.stopHost) state.stopHost(); }
        else if (state.playHostFrom) state.playHostFrom (markerSongSeconds());
        repaint();
        return;
    }
    if (engine.isPreviewing())
        engine.stopPreview();
    else if (analysis != nullptr && ! state.isPlaying())
    {
        if (marker >= analysis->numSamples - 1)
            marker = 0.0;
        engine.startPreview (marker, (double) analysis->numSamples);
    }
    repaint();
}

void NoteEditor::setMarker (double s, bool restartIfPlaying)
{
    const double len = analysis ? (double) analysis->numSamples : 0.0;
    marker = juce::jlimit (0.0, juce::jmax (0.0, len - 1.0), s);
    if (restartIfPlaying && engine.isPreviewing())
        engine.startPreview (marker, len);
    if (state.hostLinked() && state.moveHostPlayhead && analysis != nullptr)
        state.moveHostPlayhead (markerSongSeconds(), restartIfPlaying);
    repaint();
}

juce::String NoteEditor::getTooltip()
{
    const auto p = getMouseXYRelative();
    if (p.x < keyW && p.y > rulerH)
        return "Click a key to hear it (drag to play up and down). Shift+click: turn that note on/off for snapping and correction.";
    if (p.y < rulerH && p.x >= keyW)
        return state.hostLinked()
                   ? "Playback marker (linked to FL): click or drag to move FL's song position. Double-click or press P to play/stop FL from here; Home jumps to the start of the take."
                   : "Playback marker: click or drag to move it. Double-click or press P to play the edited vocal from here; Home jumps to the start. "
                     "Set up the FL link (button in the toolbar) to make this move FL's own playhead.";
    if (inAssignMode() && p.x >= keyW && p.y >= rulerH)
        return "Note assignment: correct what was detected. Double-click an empty spot to add a note the detection missed "
               "(it lasts as long as that pitch rings in the recording). Select a note and press Delete if it isn't really there "
               "(its sound stays as recorded). Drag a note up or down to fix its detected pitch, e.g. an octave error. Press A to finish.";
    if (state.tool == Tool::slide && p.x >= keyW && p.y >= rulerH)
        return "Slide tool: drag up or down to pull the pitch line at this spot, leaving the rest of the note where it is. "
               "Hold Shift for a small area, Ctrl for a large one. Double-click clears the note's slide shape.";
    if (state.tool == Tool::main && p.x >= keyW && p.y >= rulerH)
    {
        int idx = -1;
        switch (zoneAt (p.toFloat(), idx))
        {
            case Zone::body:     return "Drag up or down to change the pitch (it snaps to notes, hold Alt for free). Drag sideways to move it in time. Double-click: snap to the nearest note. Right-click: more options.";
            case Zone::edgeLeft:
            case Zone::edgeRight: return "Drag to make this note longer or shorter.";
            case Zone::vibrato:  return "Vibrato: drag up for more, down for less. Double-click to flatten it or bring it back.";
            case Zone::drift:    return "Pitch drift: drag down to straighten slow wobbles and scoops, up to exaggerate them. Double-click to straighten it or bring it back.";
            case Zone::line:     return "Pitch line: drag up or down to reshape this part of the slide. Double-click clears the slide shape.";
            case Zone::none:     break;
        }
    }
    return {};
}

void NoteEditor::mouseDoubleClick (const juce::MouseEvent& e)
{
    if (e.position.y < (float) rulerH && e.position.x >= (float) keyW)
    {
        setMarker (sampleForX (e.position.x), false);
        if (! engine.isPreviewing()) togglePreview();
        else setMarker (marker, true);
        return;
    }
    if (e.mods.isPopupMenu())
        return;
    int hit = -1;
    const Zone zone = zoneAt (e.position, hit);
    if (inAssignMode())
    {
        if (hit < 0 && gridArea().contains (e.getPosition()))
            addNoteAt (snapToMagnet (sampleForX (e.position.x), e.mods), state.scale.nearestNote (midiForY (e.position.y)));
        return;
    }
    if (hit < 0 || analysis == nullptr)
        return;
    engine.pushUndo();
    auto& n = notes[(size_t) hit];
    switch (zone == Zone::vibrato ? Tool::modulation : zone == Zone::drift ? Tool::drift : zone == Zone::line ? Tool::slide : state.tool)
    {
        case Tool::slide: n.bend.clear(); break;
        case Tool::main:
        case Tool::pitch:
            // snap the pitch centre (to the nearest semitone when snapping is off)
            for (auto& o : notes)
                if (o.selected) o.pitchOffset += (state.snap == SnapMode::off ? state.scale.nearestNote (o.center()) : state.snapPitch (o.center())) - o.center();
            break;
        case Tool::modulation: { const float v = n.modScale > 0.01f ? 0.0f : 1.0f; for (auto& o : notes) if (o.selected) o.modScale = v; break; }
        case Tool::drift:      { const float v = n.driftScale > 0.01f ? 0.0f : 1.0f; for (auto& o : notes) if (o.selected) o.driftScale = v; break; }
        case Tool::formant:    for (auto& o : notes) if (o.selected) o.formant = 0.0f; break;
        case Tool::amplitude:  for (auto& o : notes) if (o.selected) o.gainDb = 0.0f; break;
        case Tool::time:
        {
            if (isPolyTake())
            {
                // chord notes are placed one by one: back to where it was played, at its own length
                n.outStart = n.inStart (analysis->hop);
                n.outEnd = n.inEnd (analysis->hop);
                break;
            }
            auto init = notes;
            for (auto& o : init) o.selected = (&o - init.data()) == hit;
            moveNotesInTime (notes, init, n.inStart (analysis->hop) - n.outStart, *analysis);
            notes[(size_t) hit].selected = true;
            break;
        }
        case Tool::split: break;
    }
    commit();
    notifySelection();
}

void NoteEditor::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    const auto g = gridArea();
    // like FL Studio: the wheel over the timeline ruler zooms in/out around the mouse
    if ((e.mods.isCommandDown() && ! e.mods.isShiftDown()) || (e.position.y < (float) rulerH && e.position.x >= (float) keyW))
    {
        const double anchor = sampleForX (e.position.x);
        samplesPerPx = juce::jlimit (2.0, 4000.0, samplesPerPx * std::exp (-w.deltaY * 2.5));
        viewStart = anchor - (e.position.x - (float) g.getX()) * samplesPerPx;
        if (w.deltaY < 0.0f)
        {
            viewStart = juce::jmax (viewStart, -8.0 * samplesPerPx);
            focusPitchOnVisibleNotes(); // zooming out to see more notes: fit the height to those notes
        }
    }
    else if (e.mods.isCommandDown() && e.mods.isShiftDown())
    {
        const float anchor = midiForY (e.position.y);
        pxPerSemi = juce::jlimit (5.0f, 48.0f, pxPerSemi * std::exp (w.deltaY * 2.5f));
        topMidi = anchor + (e.position.y - (float) g.getY()) / pxPerSemi;
    }
    else if (e.mods.isShiftDown())
        viewStart -= (w.deltaY + w.deltaX) * 400.0 * samplesPerPx;
    else
    {
        topMidi += w.deltaY * 14.0f;
        viewStart -= w.deltaX * 400.0 * samplesPerPx;
    }
    topMidi = juce::jlimit (minMidi + (float) g.getHeight() / pxPerSemi, maxMidi, topMidi);
    updateScrollBars();
    repaint();
}

void NoteEditor::mouseMagnify (const juce::MouseEvent& e, float scale)
{
    const double anchor = sampleForX (e.position.x);
    samplesPerPx = juce::jlimit (2.0, 4000.0, samplesPerPx / scale);
    viewStart = anchor - (e.position.x - (float) gridArea().getX()) * samplesPerPx;
    if (scale < 1.0f)
    {
        viewStart = juce::jmax (viewStart, -8.0 * samplesPerPx);
        focusPitchOnVisibleNotes();
    }
    updateScrollBars();
    repaint();
}

void NoteEditor::transposeSelection (int dir, bool fine)
{
    if (selectedIndices().empty()) return;
    engine.pushUndo();
    for (auto& n : notes)
    {
        if (! n.selected) continue;
        if (fine) n.pitchOffset += 0.1f * (float) dir;
        else if (state.snap == SnapMode::scale) n.pitchOffset = (float) state.scale.step (state.scale.noteNumber (n.center()), dir) + state.scale.refOffset() - n.origCenter;
        else if (state.snap == SnapMode::chromatic) n.pitchOffset = state.scale.nearestNote (n.center()) + (float) dir - n.origCenter;
        else n.pitchOffset += (float) dir;
    }
    commit();
    notifySelection();
}

bool NoteEditor::keyPressed (const juce::KeyPress& k)
{
    const auto mods = k.getModifiers();
    const int code = k.getKeyCode();
    if (mods.isCommandDown() && (code == 'Z' || code == 'z'))
    {
        if (mods.isShiftDown()) redo(); else undo();
        return true;
    }
    if (mods.isCommandDown() && (code == 'Y' || code == 'y')) { redo(); return true; }
    if (mods.isCommandDown() && (code == 'A' || code == 'a')) { selectAll (true); return true; }
    if (code == juce::KeyPress::escapeKey) { selectAll (false); return true; }
    if ((code == juce::KeyPress::deleteKey || code == juce::KeyPress::backspaceKey) && inAssignMode())
    {
        deleteSelectedNotes();
        return true;
    }
    if (! mods.isAnyModifierKeyDown() && (code == 'A' || code == 'a') && isPolyTake())
    {
        setAssignMode (! state.assignMode);
        return true;
    }
    if (code == juce::KeyPress::deleteKey || code == juce::KeyPress::backspaceKey)
    {
        const bool anyUnmuted = std::any_of (notes.begin(), notes.end(), [] (const Note& n) { return n.selected && ! n.muted; });
        applyToSelection ([anyUnmuted] (Note& n) { n.muted = anyUnmuted; });
        return true;
    }
    if (code == juce::KeyPress::upKey) { transposeSelection (1, mods.isAltDown()); return true; }
    if (code == juce::KeyPress::downKey) { transposeSelection (-1, mods.isAltDown()); return true; }
    if (code == juce::KeyPress::leftKey || code == juce::KeyPress::rightKey)
    {
        auto sel = selectedIndices();
        const int dir = code == juce::KeyPress::rightKey ? 1 : -1;
        int idx = sel.empty() ? 0 : (dir > 0 ? sel.back() + 1 : sel.front() - 1);
        if (notes.empty()) return true;
        idx = juce::jlimit (0, (int) notes.size() - 1, idx);
        while (notes[(size_t) idx].deleted && idx + dir >= 0 && idx + dir < (int) notes.size())
            idx += dir; // deleted notes are skipped
        if (notes[(size_t) idx].deleted) return true;
        for (auto& n : notes) n.selected = false;
        notes[(size_t) idx].selected = true;
        engine.setNotes (notes);
        seenModel = engine.getModelVersion();
        audition (notes[(size_t) idx]);
        notifySelection();
        repaint();
        return true;
    }
    if (code == '0') { applyToSelection ([] (Note& n) { resetNote (n); }); return true; }
    if (! mods.isAnyModifierKeyDown() && (code == 'P' || code == 'p')) { togglePreview(); return true; }
    if (code == juce::KeyPress::homeKey) { setMarker (0.0, true); viewStart = juce::jmin (viewStart, 0.0); updateScrollBars(); return true; }
    if (! mods.isAnyModifierKeyDown() && code >= '1' && code <= '9')
    {
        if (code == heldToolKey)
            return true; // the key is only being held down: don't flip back and forth
        heldToolKey = code;
        const auto pressed = (Tool) (code - '1');
        if (! toolAvailable (pressed))
            return true;
        state.tool = state.tool == pressed ? Tool::main : pressed; // the same key again goes back to the main tool
        if (state.onToolChanged) state.onToolChanged();
        repaint();
        return true;
    }
    return false;
}

void NoteEditor::timerCallback()
{
    if (heldToolKey != 0 && ! juce::KeyPress::isKeyCurrentlyDown (heldToolKey))
        heldToolKey = 0;
    // keep scrolling while the marker is held past the edge of the view
    if (drag == Drag::marker && juce::ModifierKeys::currentModifiers.isLeftButtonDown())
    {
        const auto mp = getMouseXYRelative();
        const auto g = gridArea();
        if (mp.x < g.getX() + 24 || mp.x > g.getRight() - 24)
            dragMarkerTo ((float) mp.x);
    }
    if (drag == Drag::none && engine.getModelVersion() != seenModel)
        refreshFromEngine();
    if (pendingAudition >= 0 && drag == Drag::none && engine.isRenderCurrent())
    {
        if (juce::isPositiveAndBelow (pendingAudition, (int) notes.size()))
            audition (notes[(size_t) pendingAudition]);
        pendingAudition = -1;
    }

    const bool live = state.isPlaying() || engine.isPreviewing() || engine.isAnalysing()
                      || engine.getCaptureState() == Engine::CaptureState::capturing;
    // while FL is stopped, the marker follows FL's own song position when you move it in FL
    if (analysis != nullptr && ! state.isPlaying() && drag != Drag::marker)
    {
        const auto hp = state.playheadSample();
        if (hp >= 0 && hp != lastHostPosition)
        {
            if (lastHostPosition >= 0)
            {
                marker = juce::jlimit (0.0, juce::jmax (0.0, (double) analysis->numSamples - 1.0), (double) (hp - engine.getTakeStart()));
                repaint();
            }
            lastHostPosition = hp;
        }
    }
    if (live || wasLive)
        repaint();
    wasLive = live;
}
} // namespace nf
