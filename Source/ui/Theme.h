#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <utility>
#include <vector>

namespace nf::theme
{
// The current colours. They change when the user picks another colour scheme (applyScheme), so read them
// when painting rather than keeping copies.
inline juce::Colour bg        { 0xff15171c };
inline juce::Colour panel     { 0xff1d2027 };
inline juce::Colour panelHi   { 0xff262a33 };
inline juce::Colour border    { 0xff31353f };
inline juce::Colour text      { 0xffd9dde5 };
inline juce::Colour textDim   { 0xff8a909c };
inline juce::Colour rowIn     { 0xff20232a };
inline juce::Colour rowOut    { 0xff191b20 };
inline juce::Colour gridLine  { 0xff2a2d35 };
inline juce::Colour barLine   { 0xff3a3f4a };
inline juce::Colour blob      { 0xff2fb8c9 };
inline juce::Colour blobSel   { 0xffff9f43 };
inline juce::Colour blobMuted { 0xff5a5f6a };
inline juce::Colour pitchLine { 0xfff4f6fa };
inline juce::Colour accent    { 0xffff9f43 };
inline juce::Colour record    { 0xffe5484d };
inline juce::Colour formant   { 0xffb287ff }; // formant bars and clones
inline juce::Colour playhead  { 0xffff5a5f };
inline juce::Colour assign    { 0xff7fe08a }; // note assignment mode (correcting what was detected)

// ---- colour schemes ----
struct Scheme
{
    const char* name;
    juce::uint32 accent, blob, blobSel, formant, assign, playhead;
    // backgrounds: bg, panel, panelHi, border, rowIn, rowOut, gridLine, barLine
    juce::uint32 back[8];
};
inline constexpr juce::uint32 graphite[8] = { 0xff15171c, 0xff1d2027, 0xff262a33, 0xff31353f, 0xff20232a, 0xff191b20, 0xff2a2d35, 0xff3a3f4a };
inline constexpr juce::uint32 midnight[8] = { 0xff0f1522, 0xff151d2e, 0xff1c273c, 0xff2a3650, 0xff182237, 0xff111829, 0xff222e45, 0xff34425e };
inline constexpr juce::uint32 plum[8]     = { 0xff17131d, 0xff1f1927, 0xff2a2234, 0xff382e44, 0xff231c2c, 0xff1a1521, 0xff2d2537, 0xff40354d };
inline constexpr juce::uint32 forest[8]   = { 0xff121815, 0xff18201c, 0xff212b26, 0xff2d3a33, 0xff1b241f, 0xff141b17, 0xff24302a, 0xff35443c };

inline const Scheme schemes[] = {
    { "Ember (orange)",  0xffff9f43, 0xff2fb8c9, 0xffff9f43, 0xffb287ff, 0xff7fe08a, 0xffff5a5f, { graphite[0], graphite[1], graphite[2], graphite[3], graphite[4], graphite[5], graphite[6], graphite[7] } },
    { "Ocean (blue)",    0xff4da3ff, 0xff3ccfb4, 0xff4da3ff, 0xffc58cff, 0xff8fe388, 0xffff6b6b, { midnight[0], midnight[1], midnight[2], midnight[3], midnight[4], midnight[5], midnight[6], midnight[7] } },
    { "Violet",          0xffb48cff, 0xff58c7e6, 0xffb48cff, 0xffff8fb8, 0xff8fe388, 0xffff6b6b, { plum[0], plum[1], plum[2], plum[3], plum[4], plum[5], plum[6], plum[7] } },
    { "Mint",            0xff3ddc97, 0xff7aa2ff, 0xff3ddc97, 0xffc58cff, 0xffffd166, 0xffff6b6b, { forest[0], forest[1], forest[2], forest[3], forest[4], forest[5], forest[6], forest[7] } },
    { "Rose",            0xffff6f91, 0xff56c6d8, 0xffff6f91, 0xffb48cff, 0xff8fe388, 0xffffd166, { graphite[0], graphite[1], graphite[2], graphite[3], graphite[4], graphite[5], graphite[6], graphite[7] } },
    { "Mono (graphite)", 0xffe4e7ee, 0xff8f99ad, 0xff9fb6dc, 0xffb7a6e0, 0xff9ad6a4, 0xffff6b6b, { graphite[0], graphite[1], graphite[2], graphite[3], graphite[4], graphite[5], graphite[6], graphite[7] } },
};
inline constexpr int numSchemes = (int) (sizeof (schemes) / sizeof (schemes[0]));
inline int currentScheme = 0;

// NoteForge's own settings file (per computer, not per project): the tour, the colour scheme...
inline juce::PropertiesFile::Options settingsOptions()
{
    juce::PropertiesFile::Options o;
    o.applicationName = "NoteForge";
    o.filenameSuffix = "settings";
    o.folderName = "NoteForge";
    o.osxLibrarySubFolder = "Application Support";
    return o;
}

inline void applyScheme (int index)
{
    currentScheme = juce::jlimit (0, numSchemes - 1, index);
    const auto& s = schemes[currentScheme];
    accent = juce::Colour (s.accent); blob = juce::Colour (s.blob); blobSel = juce::Colour (s.blobSel);
    formant = juce::Colour (s.formant); assign = juce::Colour (s.assign); playhead = juce::Colour (s.playhead);
    juce::Colour* backs[] = { &bg, &panel, &panelHi, &border, &rowIn, &rowOut, &gridLine, &barLine };
    for (int i = 0; i < 8; ++i)
        *backs[i] = juce::Colour (s.back[i]);
}

inline int savedScheme()
{
    juce::PropertiesFile f (settingsOptions());
    return f.getIntValue ("colourScheme", 0);
}

inline void saveScheme (int index)
{
    juce::PropertiesFile f (settingsOptions());
    f.setValue ("colourScheme", index);
    f.saveIfNeeded();
}

// Colours that components keep a copy of (setColour) are swapped for their counterpart in the new scheme.
// `from` and `to` are the same colours (accent, assign, panelHi...) before and after the change.
inline void recolourTree (juce::Component& c, const std::vector<std::pair<juce::Colour, juce::Colour>>& map)
{
    static const int ids[] = { juce::TextButton::buttonColourId, juce::TextButton::buttonOnColourId, juce::TextButton::textColourOffId,
                               juce::TextButton::textColourOnId, juce::Slider::trackColourId, juce::Slider::thumbColourId,
                               juce::Slider::backgroundColourId, juce::Label::textColourId };
    for (int id : ids)
    {
        if (! c.isColourSpecified (id))
            continue;
        const auto old = c.findColour (id);
        for (const auto& [from, to] : map)
            if (old.withAlpha (1.0f) == from.withAlpha (1.0f))
            {
                c.setColour (id, to.withAlpha (old.getFloatAlpha()));
                break;
            }
    }
    for (auto* child : c.getChildren())
        recolourTree (*child, map);
}

class LookAndFeel : public juce::LookAndFeel_V4
{
public:
    LookAndFeel() { applyColours(); }

    // (re)reads the current scheme
    void applyColours()
    {
        setColourScheme ({ panel, bg, panelHi, border, text, panelHi, text, accent, text });
        setColour (juce::TextButton::buttonColourId, panelHi);
        setColour (juce::TextButton::buttonOnColourId, accent.withAlpha (0.85f));
        setColour (juce::TextButton::textColourOffId, text);
        setColour (juce::TextButton::textColourOnId, juce::Colours::black);
        setColour (juce::ComboBox::backgroundColourId, panelHi);
        setColour (juce::ComboBox::outlineColourId, border);
        setColour (juce::ComboBox::arrowColourId, textDim);
        setColour (juce::PopupMenu::backgroundColourId, panel);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, accent.withAlpha (0.8f));
        setColour (juce::Slider::thumbColourId, accent);
        setColour (juce::Slider::trackColourId, accent.withAlpha (0.6f));
        setColour (juce::Slider::backgroundColourId, panelHi);
        setColour (juce::Slider::rotarySliderFillColourId, accent);
        setColour (juce::Slider::rotarySliderOutlineColourId, panelHi);
        setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        setColour (juce::Slider::textBoxBackgroundColourId, bg);
        setColour (juce::Label::textColourId, text);
        setColour (juce::ScrollBar::thumbColourId, barLine.brighter (0.05f));
    }

    void drawButtonBackground (juce::Graphics& g, juce::Button& b, const juce::Colour& base,
                               bool over, bool down) override
    {
        auto r = b.getLocalBounds().toFloat().reduced (0.5f);
        auto c = b.getToggleState() ? b.findColour (juce::TextButton::buttonOnColourId) : base;
        if (down) c = c.brighter (0.15f);
        else if (over) c = c.brighter (0.07f);
        g.setColour (c);
        g.fillRoundedRectangle (r, 4.0f);
        g.setColour (border);
        g.drawRoundedRectangle (r, 4.0f, 1.0f);
    }

    juce::Font getTextButtonFont (juce::TextButton&, int h) override
    {
        return juce::Font (juce::FontOptions (juce::jmin (13.0f, (float) h * 0.55f)));
    }

    void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                           float startAngle, float endAngle, juce::Slider& s) override
    {
        const auto bounds = juce::Rectangle<int> (x, y, w, h).toFloat().reduced (juce::jmin (w, h) < 40 ? 2.0f : 6.0f); // small toolbar knobs need the room
        const float radius = juce::jmin (bounds.getWidth(), bounds.getHeight()) * 0.5f;
        const auto c = bounds.getCentre();
        const bool hot = s.isMouseOverOrDragging() && s.isEnabled();

        if (hot)
        {
            // soft glow behind the hovered knob
            for (int i = 4; i >= 1; --i)
            {
                g.setColour (accent.withAlpha (0.05f * (float) i));
                g.fillEllipse (juce::Rectangle<float> (radius * 2.0f, radius * 2.0f).withCentre (c).expanded ((float) (5 - i) * 3.0f));
            }
        }
        g.setColour (panelHi);
        g.fillEllipse (juce::Rectangle<float> (radius * 1.5f, radius * 1.5f).withCentre (c));

        const float track = juce::jmax (3.0f, radius * 0.16f);
        const float arcR = radius - track * 0.5f;
        juce::Path trackPath;
        trackPath.addCentredArc (c.x, c.y, arcR, arcR, 0.0f, startAngle, endAngle, true);
        g.setColour (juce::Colour (0xff2e323b));
        g.strokePath (trackPath, juce::PathStrokeType (track, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        // value arc starts at the default/centre for bipolar ranges
        const bool bipolar = s.getMinimum() < 0.0 && s.getMaximum() > 0.0;
        const float from = bipolar ? startAngle + (float) s.valueToProportionOfLength (0.0) * (endAngle - startAngle) : startAngle;
        const float to = startAngle + pos * (endAngle - startAngle);
        juce::Path val;
        val.addCentredArc (c.x, c.y, arcR, arcR, 0.0f, juce::jmin (from, to), juce::jmax (from, to), true);
        g.setColour (hot ? accent.brighter (0.2f) : accent);
        g.strokePath (val, juce::PathStrokeType (track, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        const juce::Point<float> tip (c.x + std::sin (to) * radius * 0.6f, c.y - std::cos (to) * radius * 0.6f);
        g.setColour (text);
        g.drawLine ({ c, tip }, 2.5f);
    }
};
} // namespace nf::theme
