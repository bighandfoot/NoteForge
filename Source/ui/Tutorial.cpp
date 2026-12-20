#include "Tutorial.h"
#include "Theme.h"

namespace nf
{
namespace
{
    constexpr int pad = 16, rowH = 22, keysW = 168, buttonsH = 28;

    juce::PropertiesFile::Options settingsOptions()
    {
        juce::PropertiesFile::Options o;
        o.applicationName = "NoteForge";
        o.filenameSuffix = "settings";
        o.folderName = "NoteForge";
        o.osxLibrarySubFolder = "Application Support";
        return o;
    }

    juce::TextLayout bodyLayout (const juce::String& text, int width)
    {
        juce::AttributedString s;
        s.append (text, juce::FontOptions (14.0f), theme::text);
        s.setLineSpacing (2.0f);
        juce::TextLayout l;
        l.createLayout (s, (float) width);
        return l;
    }
} // namespace

bool TutorialOverlay::hasBeenSeen()
{
    juce::PropertiesFile f (settingsOptions());
    return f.getBoolValue ("tutorialSeen", false);
}

void TutorialOverlay::markSeen()
{
    juce::PropertiesFile f (settingsOptions());
    f.setValue ("tutorialSeen", true);
    f.saveIfNeeded();
}

TutorialOverlay::TutorialOverlay()
{
    setWantsKeyboardFocus (true);
    setAlwaysOnTop (true);
    closeButton.setButtonText (juce::String::fromUTF8 ("\xc3\x97"));
    closeButton.setTooltip ("Close the tour (Esc). Reopen it any time with the ? button or F1.");
    backButton.onClick = [this] { go (current - 1); };
    nextButton.onClick = [this] { if (current + 1 < (int) steps.size()) go (current + 1); else close(); };
    closeButton.onClick = [this] { close(); };
    nextButton.setColour (juce::TextButton::buttonColourId, theme::accent.withAlpha (0.85f));
    nextButton.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
    for (auto* b : { &backButton, &nextButton, &closeButton })
        addAndMakeVisible (b);
}

TutorialOverlay::~TutorialOverlay() { stopTimer(); }

void TutorialOverlay::setSteps (std::vector<Step> s) { steps = std::move (s); }

void TutorialOverlay::start()
{
    markSeen(); // from now on it only opens when asked for
    setVisible (true);
    toFront (true);
    shownHole = {};
    go (0);
    grabKeyboardFocus();
    startTimerHz (60);
}

void TutorialOverlay::close()
{
    stopTimer();
    setVisible (false);
    if (onClose) onClose();
}

juce::Rectangle<int> TutorialOverlay::targetRect() const
{
    if (! juce::isPositiveAndBelow (current, (int) steps.size()) || ! steps[(size_t) current].target)
        return {};
    return steps[(size_t) current].target().getIntersection (getLocalBounds().reduced (4));
}

void TutorialOverlay::go (int index)
{
    if (steps.empty())
        return;
    current = juce::jlimit (0, (int) steps.size() - 1, index);
    const auto t = targetRect();
    if (t.isEmpty())
        shownHole = {};
    else if (shownHole.isEmpty())
        shownHole = t.toFloat().withSizeKeepingCentre (t.getWidth() * 1.3f, t.getHeight() * 1.3f); // zooms in on first show
    backButton.setEnabled (current > 0);
    nextButton.setButtonText (current + 1 < (int) steps.size() ? "Next" : "Finish");
    layoutCard();
    repaint();
}

int TutorialOverlay::cardHeightFor (int width) const
{
    const auto& s = steps[(size_t) current];
    int h = pad + 16 + 8 + 24 + 6;                                        // progress + title
    h += (int) std::ceil (bodyLayout (s.body, width - 2 * pad).getHeight());
    if (! s.shortcuts.empty())
        h += 12 + rowH * (int) s.shortcuts.size();
    return h + 16 + buttonsH + pad;
}

void TutorialOverlay::layoutCard()
{
    if (steps.empty())
        return;
    const auto area = getLocalBounds().reduced (10);
    const int w = juce::jmin (420, area.getWidth());
    const int h = juce::jmin (cardHeightFor (w), area.getHeight());
    const auto t = targetRect();
    juce::Rectangle<int> c (0, 0, w, h);

    if (t.isEmpty())
        c = c.withCentre (area.getCentre());
    else
    {
        const int gap = 18;
        const int cx = juce::jlimit (area.getX(), area.getRight() - w, t.getCentreX() - w / 2);
        const int cy = juce::jlimit (area.getY(), area.getBottom() - h, t.getCentreY() - h / 2);
        if (t.getBottom() + gap + h <= area.getBottom())      c.setPosition (cx, t.getBottom() + gap);
        else if (t.getY() - gap - h >= area.getY())           c.setPosition (cx, t.getY() - gap - h);
        else if (t.getRight() + gap + w <= area.getRight())   c.setPosition (t.getRight() + gap, cy);
        else if (t.getX() - gap - w >= area.getX())           c.setPosition (t.getX() - gap - w, cy);
        else // the target fills the screen (e.g. the note editor): sit inside its lower right corner
            c.setPosition (juce::jlimit (area.getX(), area.getRight() - w, t.getRight() - w - 24),
                           juce::jlimit (area.getY(), area.getBottom() - h, t.getBottom() - h - 24));
    }
    card = c;

    auto inner = card.reduced (pad);
    closeButton.setBounds (card.getRight() - pad - 22, card.getY() + pad - 4, 22, 22);
    auto buttons = inner.removeFromBottom (buttonsH);
    nextButton.setBounds (buttons.removeFromRight (90));
    buttons.removeFromRight (6);
    backButton.setBounds (buttons.removeFromRight (70));
}

void TutorialOverlay::resized() { layoutCard(); }

void TutorialOverlay::timerCallback()
{
    pulse += 0.06f;
    const auto t = targetRect().toFloat();
    if (! t.isEmpty())
    {
        auto lerp = [] (float a, float b) { return a + (b - a) * 0.22f; };
        shownHole = { lerp (shownHole.getX(), t.getX()), lerp (shownHole.getY(), t.getY()),
                      lerp (shownHole.getWidth(), t.getWidth()), lerp (shownHole.getHeight(), t.getHeight()) };
    }
    repaint();
}

bool TutorialOverlay::keyPressed (const juce::KeyPress& k)
{
    if (k == juce::KeyPress::escapeKey)                                    { close(); return true; }
    if (k == juce::KeyPress::rightKey || k == juce::KeyPress::returnKey)  { nextButton.triggerClick(); return true; }
    if (k == juce::KeyPress::leftKey)                                      { if (current > 0) go (current - 1); return true; }
    return true; // the tour is in front: keys don't reach the editor behind it
}

void TutorialOverlay::paint (juce::Graphics& g)
{
    if (steps.empty())
        return;
    const auto& s = steps[(size_t) current];

    // dim everything but the highlighted part
    juce::Path dim;
    dim.addRectangle (getLocalBounds().toFloat());
    const auto hole = shownHole.expanded (6.0f);
    if (! shownHole.isEmpty())
        dim.addRoundedRectangle (hole, 8.0f);
    dim.setUsingNonZeroWinding (false);
    g.setColour (juce::Colours::black.withAlpha (0.66f));
    g.fillPath (dim);

    if (! shownHole.isEmpty())
    {
        const float beat = 0.5f + 0.5f * std::sin (pulse);
        for (int i = 3; i >= 1; --i)
        {
            g.setColour (theme::accent.withAlpha (0.10f * beat * (float) (4 - i)));
            g.drawRoundedRectangle (hole.expanded ((float) i * 3.0f * (0.6f + beat)), 10.0f, 3.0f);
        }
        g.setColour (theme::accent);
        g.drawRoundedRectangle (hole, 8.0f, 2.0f);
    }

    // the card
    const auto cf = card.toFloat();
    juce::DropShadow (juce::Colours::black.withAlpha (0.7f), 24, { 0, 6 }).drawForRectangle (g, card);
    g.setColour (theme::panel);
    g.fillRoundedRectangle (cf, 10.0f);
    g.setColour (theme::accent.withAlpha (0.55f));
    g.drawRoundedRectangle (cf.reduced (0.5f), 10.0f, 1.0f);

    auto inner = card.reduced (pad);

    // progress: "3 / 11" and a thin bar
    auto top = inner.removeFromTop (16);
    g.setColour (theme::textDim);
    g.setFont (juce::FontOptions (12.0f));
    const auto counter = juce::String (current + 1) + " / " + juce::String ((int) steps.size());
    g.drawText (counter, top.removeFromLeft (44), juce::Justification::centredLeft);
    auto bar = top.withTrimmedRight (34).withSizeKeepingCentre (top.getWidth() - 34, 4).toFloat();
    g.setColour (theme::border);
    g.fillRoundedRectangle (bar, 2.0f);
    g.setColour (theme::accent);
    g.fillRoundedRectangle (bar.withWidth (bar.getWidth() * (float) (current + 1) / (float) steps.size()), 2.0f);
    inner.removeFromTop (8);

    g.setColour (theme::text);
    g.setFont (juce::FontOptions (18.0f, juce::Font::bold));
    g.drawText (s.title, inner.removeFromTop (24), juce::Justification::centredLeft);
    inner.removeFromTop (6);

    const auto body = bodyLayout (s.body, inner.getWidth());
    const int bodyH = (int) std::ceil (body.getHeight());
    body.draw (g, inner.removeFromTop (bodyH).toFloat());

    if (! s.shortcuts.empty())
    {
        inner.removeFromTop (12);
        for (const auto& sc : s.shortcuts)
        {
            auto row = inner.removeFromTop (rowH);
            auto keys = row.removeFromLeft (keysW);
            // each key combination as a little key cap
            const juce::Font keyFont (juce::FontOptions (12.5f, juce::Font::bold));
            const int tw = (int) std::ceil (juce::GlyphArrangement::getStringWidth (keyFont, sc.keys)) + 14;
            const auto cap = keys.removeFromLeft (juce::jmin (tw, keysW - 6)).reduced (0, 2).toFloat();
            g.setColour (theme::panelHi);
            g.fillRoundedRectangle (cap, 4.0f);
            g.setColour (theme::border.brighter (0.3f));
            g.drawRoundedRectangle (cap.reduced (0.5f), 4.0f, 1.0f);
            g.setColour (theme::accent);
            g.setFont (keyFont);
            g.drawText (sc.keys, cap, juce::Justification::centred);
            g.setColour (theme::text.withAlpha (0.85f));
            g.setFont (juce::FontOptions (13.0f));
            g.drawText (sc.action, row, juce::Justification::centredLeft, true);
        }
    }
}
} // namespace nf
