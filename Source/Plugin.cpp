#include "Engine.h"
using namespace juce;

static const char* knobIds[] = { "x", "y", "radius", "size", "density", "position", "spray", "attack", "release", "reverb", "gain" };

static AudioProcessorValueTreeState::ParameterLayout createLayout()
{
    AudioProcessorValueTreeState::ParameterLayout l;
    auto add = [&] (const char* id, float lo, float hi, float def) {
        l.add (std::make_unique<AudioParameterFloat> (ParameterID { id, 1 }, id, NormalisableRange<float> (lo, hi), def));
    };
    add ("x", 0, 1, 0.5f); add ("y", 0, 1, 0.5f); add ("radius", 0.02f, 0.75f, 0.2f);
    add ("size", 10, 500, 120); add ("density", 1, 12, 4); add ("position", 0, 1, 0.1f);
    add ("spray", 0, 1, 0.2f); add ("attack", 0.005f, 4, 0.02f); add ("release", 0.01f, 8, 0.6f);
    add ("reverb", 0, 1, 0.2f); add ("gain", 0, 2, 1);
    l.add (std::make_unique<AudioParameterChoice> (ParameterID { "mode", 1 }, "mode", StringArray { "Blend", "Keys", "Chop" }, 0));
    return l;
}

class Atlas : public AudioProcessor, private Thread {
public:
    AudioProcessorValueTreeState state { *this, nullptr, "STATE", createLayout() };
    MidiKeyboardState keys;

    Atlas() : AudioProcessor (BusesProperties().withOutput ("Output", AudioChannelSet::stereo(), true)), Thread ("loader") {}
    ~Atlas() override { stopThread (10000); }

    void load (const File& dir) {
        stopThread (10000);
        { const ScopedLock sl (info); folder = dir; status = "Analysing..."; }
        startThread();
    }
    Library::Ptr library() { const SpinLock::ScopedLockType sl (swap); return current; }
    String getStatus() { const ScopedLock sl (info); return status; }

    void prepareToPlay (double sr, int) override { engine.prepare (sr); reverb.setSampleRate (sr); reverb.reset(); }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& l) const override { return l.getMainOutputChannelSet() == AudioChannelSet::stereo(); }

    void processBlock (AudioBuffer<float>& buffer, MidiBuffer& midi) override
    {
        ScopedNoDenormals nd;
        buffer.clear();
        const int n = buffer.getNumSamples();
        keys.processNextMidiBuffer (midi, 0, n, true);
        {
            const SpinLock::ScopedTryLockType sl (swap);
            if (sl.isLocked() && active != current) { active = current; engine.reset(); }
        }
        auto get = [this] (const char* id) { return state.getRawParameterValue (id)->load(); };
        const Params p { get ("x"), get ("y"), get ("radius"), get ("size"), get ("density"),
                         get ("position"), get ("spray"), get ("attack"), get ("release"), (int) get ("mode") };
        if (active != nullptr) engine.updatePool (*active, p);
        int done = 0;
        auto renderTo = [&] (int end) {
            if (active != nullptr && end > done) engine.render (*active, p, buffer, done, end - done);
            done = jmax (done, end);
        };
        for (const auto m : midi) { renderTo (m.samplePosition); engine.midi (m.getMessage()); }
        renderTo (n);
        Reverb::Parameters rp;
        rp.roomSize = 0.7f; rp.wetLevel = get ("reverb") * 0.5f; rp.dryLevel = 0.7f;
        reverb.setParameters (rp);
        reverb.processStereo (buffer.getWritePointer (0), buffer.getWritePointer (1), n);
        buffer.applyGain (get ("gain"));
    }

    void getStateInformation (MemoryBlock& data) override {
        auto tree = state.copyState();
        { const ScopedLock sl (info); tree.setProperty ("folder", folder.getFullPathName(), nullptr); }
        if (auto xml = tree.createXml()) copyXmlToBinary (*xml, data);
    }
    void setStateInformation (const void* data, int size) override {
        if (auto xml = getXmlFromBinary (data, size)) {
            state.replaceState (ValueTree::fromXml (*xml));
            const String path = state.state["folder"].toString();
            if (File::isAbsolutePath (path) && File (path).isDirectory()) load (File (path));
        }
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Grain Atlas"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 10; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

private:
    void run() override
    {
        File dir; { const ScopedLock sl (info); dir = folder; }
        AudioFormatManager fm; fm.registerBasicFormats();
        Library::Ptr lib = new Library();
        int seen = 0;
        for (auto& entry : RangedDirectoryIterator (dir, true, "*.wav;*.aif;*.aiff;*.flac;*.ogg;*.mp3")) {
            if (threadShouldExit()) return;
            if (lib->samples.size() >= 1000) break; // keeps memory bounded
            Sample s;
            if (analyse (fm, entry.getFile(), s)) lib->samples.push_back (std::move (s));
            const ScopedLock sl (info);
            status = String (++seen) + " files scanned, " + String (lib->samples.size()) + " mapped";
        }
        layout (*lib);
        // Keep old libraries alive here so the audio thread never frees one.
        for (int i = retained.size(); --i >= 0;)
            if (retained.getObjectPointer (i)->getReferenceCount() == 1) retained.remove (i);
        retained.add (lib);
        const SpinLock::ScopedLockType sl (swap);
        current = lib;
    }
    CriticalSection info; SpinLock swap;
    File folder; String status { "Drop a sample folder here" };
    ReferenceCountedArray<Library> retained;
    Library::Ptr current, active;
    Engine engine; Reverb reverb;
};

class MapView : public Component {
    Atlas& a;
    float get (const char* id) { return a.state.getRawParameterValue (id)->load(); }
    void set (const char* id, float v) { auto* p = a.state.getParameter (id); p->setValueNotifyingHost (p->convertTo0to1 (v)); }
public:
    explicit MapView (Atlas& p) : a (p) {}
    void paint (Graphics& g) override {
        g.fillAll (Colour (0xff101820));
        const float w = (float) getWidth(), h = (float) getHeight();
        if (auto lib = a.library())
            for (auto& s : lib->samples) {
                const bool in = std::hypot (s.x - get ("x"), s.y - get ("y")) <= get ("radius");
                g.setColour (Colour::fromHSV (0.55f - 0.45f * s.x, 0.7f, in ? 1.0f : 0.45f, 1.0f));
                g.fillEllipse (s.x * w - 3, s.y * h - 3, 6, 6);
            }
        const float r = get ("radius");
        g.setColour (Colours::white.withAlpha (0.7f));
        g.drawEllipse ((get ("x") - r) * w, (get ("y") - r) * h, 2 * r * w, 2 * r * h, 1.5f);
        g.drawText (a.getStatus(), getLocalBounds().reduced (8), Justification::topLeft);
    }
    void mouseDown (const MouseEvent& e) override {
        for (auto id : { "x", "y" }) a.state.getParameter (id)->beginChangeGesture();
        mouseDrag (e);
    }
    void mouseDrag (const MouseEvent& e) override {
        set ("x", jlimit (0.0f, 1.0f, e.position.x / getWidth()));
        set ("y", jlimit (0.0f, 1.0f, e.position.y / getHeight()));
    }
    void mouseUp (const MouseEvent&) override { for (auto id : { "x", "y" }) a.state.getParameter (id)->endChangeGesture(); }
};

class Editor : public AudioProcessorEditor, public FileDragAndDropTarget, private Timer {
    Atlas& a;
    MapView map;
    MidiKeyboardComponent keyboard;
    TextButton open { "Load folder" };
    ComboBox mode;
    Slider knobs[11]; Label names[11];
    OwnedArray<AudioProcessorValueTreeState::SliderAttachment> links;
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> modeLink;
    std::unique_ptr<FileChooser> chooser;
    void timerCallback() override { map.repaint(); }
public:
    explicit Editor (Atlas& p) : AudioProcessorEditor (p), a (p), map (p),
        keyboard (p.keys, MidiKeyboardComponent::horizontalKeyboard)
    {
        for (Component* c : std::initializer_list<Component*> { &map, &keyboard, &open, &mode }) addAndMakeVisible (c);
        mode.addItemList ({ "Blend", "Keys", "Chop" }, 1);
        modeLink = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment> (a.state, "mode", mode);
        for (int i = 0; i < 11; ++i) {
            knobs[i].setSliderStyle (Slider::RotaryVerticalDrag);
            knobs[i].setTextBoxStyle (Slider::TextBoxBelow, false, 60, 16);
            names[i].setText (knobIds[i], dontSendNotification);
            names[i].setJustificationType (Justification::centred);
            addAndMakeVisible (knobs[i]); addAndMakeVisible (names[i]);
            links.add (new AudioProcessorValueTreeState::SliderAttachment (a.state, knobIds[i], knobs[i]));
        }
        open.onClick = [this] {
            chooser = std::make_unique<FileChooser> ("Choose a sample folder");
            chooser->launchAsync (FileBrowserComponent::openMode | FileBrowserComponent::canSelectDirectories,
                [this] (const FileChooser& fc) { if (fc.getResult().isDirectory()) a.load (fc.getResult()); });
        };
        setSize (820, 560);
        startTimerHz (20);
    }
    void paint (Graphics& g) override { g.fillAll (Colour (0xff1d2a33)); }
    void resized() override {
        auto r = getLocalBounds().reduced (10);
        keyboard.setBounds (r.removeFromBottom (70));
        auto side = r.removeFromRight (300);
        auto top = side.removeFromTop (30);
        open.setBounds (top.removeFromLeft (145)); mode.setBounds (top.withTrimmedLeft (10));
        for (int i = 0; i < 11; ++i) {
            Rectangle<int> cell (side.getX() + (i % 3) * 100, side.getY() + 6 + (i / 3) * 110, 100, 105);
            names[i].setBounds (cell.removeFromTop (18)); knobs[i].setBounds (cell);
        }
        map.setBounds (r.withTrimmedRight (10));
    }
    bool isInterestedInFileDrag (const StringArray& f) override { return File (f[0]).isDirectory(); }
    void filesDropped (const StringArray& f, int, int) override { a.load (File (f[0])); }
};

AudioProcessorEditor* Atlas::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Atlas(); }
