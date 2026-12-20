#pragma once
#include "PluginProcessor.h"
#include "ui/Inspector.h"
#include "ui/LiveView.h"
#include "ui/NoteEditor.h"
#include "ui/NotePicker.h"
#include "ui/Theme.h"
#include "ui/Widgets.h"
#include "ui/FlBridge.h"
#include "ui/Tutorial.h"

// Where the Support button sends people. Change this one line to point at Ko-fi, Gumroad, Patreon, etc.
inline constexpr const char* noteForgeSupportUrl = "https://ko-fi.com/bighandfoot";

class NoteForgeEditor : public juce::AudioProcessorEditor, public juce::FileDragAndDropTarget, private juce::Timer
{
public:
    explicit NoteForgeEditor (NoteForgeProcessor&);
    ~NoteForgeEditor() override;

    void paint (juce::Graphics&) override;
    void paintOverChildren (juce::Graphics&) override;
    void resized() override;
    bool keyPressed (const juce::KeyPress&) override;
    bool keyStateChanged (bool isKeyDown) override;

    // drag & drop audio files (from FL's browser or Explorer) to edit them without recording
    bool isInterestedInFileDrag (const juce::StringArray& files) override;
    void fileDragEnter (const juce::StringArray&, int, int) override { dragHover = true; repaint(); }
    void fileDragExit (const juce::StringArray&) override { dragHover = false; repaint(); }
    void filesDropped (const juce::StringArray& files, int, int) override;

private:
    void timerCallback() override;
    void updateMode();
    void updateToolButtons();
    void syncScale();
    void showCorrectPitch();
    void showQuantize();
    void showMagnetMenu();
    void updateMagnetButton();
    void onTransfer();
    void importFile (const juce::File& f);

    NoteForgeProcessor& proc;
    // the saved colour scheme, loaded before any part of the editor is made (they read the colours as they start)
    bool schemeLoaded = [] { nf::theme::applyScheme (nf::theme::savedScheme()); return true; }();
    nf::theme::LookAndFeel lnf;
    nf::EditorState state;
    nf::NoteEditor noteEditor;
    nf::Inspector inspector;
    nf::LiveView liveView;
    nf::NotePicker notePicker;
    juce::TooltipWindow tooltips { this, 2000 };

    juce::TextButton transferButton { "TRANSFER" }, editModeButton { "EDIT" }, liveModeButton { "LIVE" };
    nf::TransportButton toStartButton { nf::TransportButton::Kind::toStart }, playButton { nf::TransportButton::Kind::playStop };
    juce::OwnedArray<juce::TextButton> toolButtons;
    juce::TextButton undoButton { "Undo" }, redoButton { "Redo" }, fitButton { "Fit" },
                     spectrumButton { "Spectrum" },
                     correctButton { "Correct Pitch..." }, quantizeButton { "Quantize Time..." },
                     detectKeyButton { "Detect Key" }, clearButton { "Clear" };
    nf::MagnetButton magnetButton;
    juce::ComboBox snapBox, keyBox, scaleBox;
    juce::Label snapLabel, keyLabel, status;

    // note detection algorithm: melodic (one voice) or polyphonic (chords)
    juce::ComboBox algorithmBox;
    juce::TextButton assignButton { "Assign" }; // note assignment mode (polyphonic takes)
    void chooseAlgorithm (int id); // 1 melodic, 2 polyphonic, 3 polyphonic for dense chords
    int algorithmId() const;
    void updatePolyControls();

    // reference tuning (A4 = 440 Hz by default), shown in Hz or cents
    nf::ParamSlider tuningKnob { juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::TextBoxRight };
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> tuningAttach;
    bool tuningInHz() const;
    bool tuningShownInHz = true; // what the knob's text currently uses (a loaded project may change the preference)
    void setupTuningKnob();

    juce::TextButton importButton { "Import..." }, placeButton { "Place at playhead" }, linkButton { "FL link" };
    juce::TextButton supportButton;   // opens the page where people can support NoteForge

    // guided tour: opens by itself the first time NoteForge is used on this computer, then with ? or F1
    juce::TextButton helpButton { "?" };
    std::unique_ptr<nf::TutorialOverlay> tutorial;
    void showTutorial();
    std::vector<nf::TutorialOverlay::Step> tutorialSteps();

    // clicking the NoteForge logo: colour scheme, tour, support
    juce::Rectangle<int> logoArea;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void showLogoMenu();
    void setColourScheme (int index);
    nf::FlBridge bridge;
    void showLinkHelp();
    std::unique_ptr<juce::FileChooser> chooser;
    bool dragHover = false;
    juce::ScopedMessageBox messageBox;
    int blink = 0;
    bool spaceHeld = false;      // so holding Space does not start and stop over and over
    juce::uint32 lastSpaceMs = 0;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NoteForgeEditor)
};
