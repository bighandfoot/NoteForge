#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <vector>

namespace nf
{
// A guided tour drawn over the whole editor: it dims everything except the part being explained, and shows a
// card with a short explanation and the shortcuts that go with it. Esc or the close button ends it at any step.
class TutorialOverlay : public juce::Component, private juce::Timer
{
public:
    struct Shortcut
    {
        juce::String keys, action;
    };
    struct Step
    {
        juce::String title, body;
        std::vector<Shortcut> shortcuts;
        // What to highlight, in the overlay's coordinates (empty = nothing: the card sits in the middle).
        std::function<juce::Rectangle<int>()> target;
    };

    TutorialOverlay();
    ~TutorialOverlay() override;

    void setSteps (std::vector<Step> s);
    void start();                              // shows the first step
    std::function<void()> onClose;             // called once the tour is closed (finished or skipped)

    // Has this computer already been shown the tour? (Stored with NoteForge's settings, not in the project.)
    static bool hasBeenSeen();
    static void markSeen();

    void paint (juce::Graphics&) override;
    void resized() override;
    bool keyPressed (const juce::KeyPress&) override;
    void mouseDown (const juce::MouseEvent&) override {} // clicks outside the card do nothing

private:
    void timerCallback() override;
    void go (int index);
    void close();
    void layoutCard();
    juce::Rectangle<int> targetRect() const;
    int cardHeightFor (int width) const;

    std::vector<Step> steps;
    int current = 0;
    juce::Rectangle<float> shownHole;   // animated towards the current target
    juce::Rectangle<int> card;
    float pulse = 0.0f;

    juce::TextButton backButton { "Back" }, nextButton { "Next" }, closeButton;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (TutorialOverlay)
};
} // namespace nf
