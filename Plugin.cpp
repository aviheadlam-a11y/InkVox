// InkVox: paint effects onto a vocal. VST3, built with JUCE 8.
#include <juce_audio_utils/juce_audio_utils.h>

enum Fx { Echo, Swell, Stutter, Tape, Demon, Angel, Phone, Reverse, Chop, numFx };
static const char* const fxNames[numFx] = { "Echo", "Swell", "Stutter", "Tape stop", "Demon", "Angel", "Phone", "Reverse", "Chop" };
static const juce::uint32 fxColours[numFx] = { 0xff4fc3f7, 0xffb39ddb, 0xffffd54f, 0xffff8a65, 0xffef5350, 0xfff8bbd0, 0xff81c784, 0xff4db6ac, 0xffdce775 };

struct Stroke { int fx; float a, b; };

static juce::File inkFile (const juce::String& prefix)
{
    return juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("InkVox")
        .getChildFile (prefix + juce::String (juce::Time::currentTimeMillis()) + ".wav");
}

static bool writeWav (const juce::AudioBuffer<float>& b, double rate, const juce::File& f)
{
    f.getParentDirectory().createDirectory();
    auto os = f.createOutputStream();
    if (os == nullptr) return false;
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::AudioFormatWriter> w (wav.createWriterFor (os.get(), rate, 2, 24, juce::StringPairArray(), 0));
    if (w == nullptr) return false;
    os.release();
    return w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
}

class InkVox : public juce::AudioProcessor
{
public:
    InkVox() : juce::AudioProcessor (BusesProperties()
        .withInput ("In", juce::AudioChannelSet::stereo(), true)
        .withOutput ("Out", juce::AudioChannelSet::stereo(), true)) {}

    juce::AudioBuffer<float> dry, wet, capture;
    std::vector<Stroke> strokes;
    juce::File source;
    juce::CriticalSection lock;
    double rate = 44100.0;
    std::atomic<double> bpm { 140.0 }, playPos { 0.0 };
    std::atomic<bool> playing { false }, recording { false };
    int captured = 0;

    void prepareToPlay (double sr, int) override
    {
        const juce::ScopedLock sl (lock);
        recording = false;
        capture.setSize (2, (int) (sr * 120.0));
    }
    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        return l.getMainInputChannelSet() == juce::AudioChannelSet::stereo()
            && l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }

    void processBlock (juce::AudioBuffer<float>& buf, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
                if (auto t = pos->getBpm()) bpm = *t;

        const juce::ScopedTryLock sl (lock);
        if (! sl.isLocked()) return;
        const int n = buf.getNumSamples();

        if (recording)
        {
            const int todo = juce::jmin (n, capture.getNumSamples() - captured);
            for (int c = 0; c < 2; ++c)
                capture.copyFrom (c, captured, buf, juce::jmin (c, buf.getNumChannels() - 1), 0, todo);
            captured += todo;
        }
        else if (playing)
        {
            const int len = wet.getNumSamples();
            const double step = rate / getSampleRate();
            for (int i = 0; i < n; ++i)
            {
                const double pos = playPos;
                const int p = (int) pos;
                const float f = (float) (pos - p);
                for (int c = 0; c < buf.getNumChannels(); ++c)
                    buf.setSample (c, i, p + 1 < len ? wet.getSample (c & 1, p) * (1.0f - f) + wet.getSample (c & 1, p + 1) * f : 0.0f);
                playPos = pos + step;
            }
            if (playPos >= len) playing = false;
        }
    }

    bool load (const juce::File& file)
    {
        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> r (formats.createReaderFor (file));
        if (r == nullptr || r->lengthInSamples < 1) return false;
        const int n = (int) juce::jmin (r->lengthInSamples, (juce::int64) (r->sampleRate * 300.0));
        juce::AudioBuffer<float> b (2, n);
        r->read (&b, 0, n, 0, true, true);
        setSource (b, r->sampleRate, file);
        return true;
    }

    void setSource (const juce::AudioBuffer<float>& b, double newRate, const juce::File& file)
    {
        playing = false;
        {
            const juce::ScopedLock sl (lock);
            dry.makeCopyOf (b);
            rate = newRate;
        }
        source = file;
        strokes.clear();
        render();
    }

    void startCapture()
    {
        const juce::ScopedLock sl (lock);
        playing = false;
        captured = 0;
        recording = capture.getNumSamples() > 0;
    }

    void stopCapture()
    {
        juce::AudioBuffer<float> take;
        {
            const juce::ScopedLock sl (lock);
            recording = false;
            if (captured == 0) return;
            take.setSize (2, captured);
            for (int c = 0; c < 2; ++c) take.copyFrom (c, 0, capture, c, 0, captured);
        }
        const auto file = inkFile ("take_");
        writeWav (take, getSampleRate(), file);
        setSource (take, getSampleRate(), file);
    }

    void render()
    {
        juce::AudioBuffer<float> out;
        out.makeCopyOf (dry);
        const int len = out.getNumSamples();
        for (auto& s : strokes)
        {
            const int start = (int) (s.a * len), n = (int) (s.b * len) - start;
            if (n > 64) apply (out, s.fx, start, n);
        }
        const float peak = out.getMagnitude (0, len);
        if (peak > 0.98f) out.applyGain (0.98f / peak);
        const juce::ScopedLock sl (lock);
        wet = std::move (out);
    }

    void apply (juce::AudioBuffer<float>& out, int fx, int start, int n)
    {
        juce::AudioBuffer<float> in (2, n), w;
        for (int c = 0; c < 2; ++c) in.copyFrom (c, 0, out, c, start, n);
        const int beat = juce::jmax (256, (int) (rate * 60.0 / bpm.load()));
        const int step = beat / 4, len = out.getNumSamples();

        if (fx == Echo)
        {
            float gain = 0.6f;
            for (int k = 1; k <= 5; ++k, gain *= 0.6f)
            {
                const int at = start + k * beat / 2;
                if (at < len)
                    for (int c = 0; c < 2; ++c) out.addFrom (c, at, in, c, 0, juce::jmin (n, len - at), gain);
            }
            return;
        }
        if (fx == Swell) // reverse reverb leading into the painted word
        {
            const int tail = beat * 2;
            juce::AudioBuffer<float> r (2, n + tail);
            r.clear();
            for (int c = 0; c < 2; ++c) r.copyFrom (c, 0, in, c, 0, n);
            r.reverse (0, n);
            juce::Reverb verb;
            verb.setSampleRate (rate);
            verb.setParameters ({ 0.85f, 0.3f, 0.4f, 0.0f, 1.0f, 0.0f });
            verb.processStereo (r.getWritePointer (0), r.getWritePointer (1), n + tail);
            r.reverse (0, n + tail);
            const int from = juce::jmax (0, start - tail), skip = from - (start - tail);
            for (int c = 0; c < 2; ++c) out.addFrom (c, from, r, c, skip, tail - skip);
            return;
        }

        w.makeCopyOf (in);
        for (int c = 0; c < 2; ++c)
        {
            const float* x = in.getReadPointer (c);
            float* y = w.getWritePointer (c);
            auto at = [x, n] (double p)
            {
                const int i = juce::jlimit (0, n - 2, (int) p);
                const float f = (float) juce::jlimit (0.0, 1.0, p - i);
                return x[i] + f * (x[i + 1] - x[i]);
            };

            if (fx == Reverse) std::reverse (y, y + n);
            else if (fx == Phone)
            {
                juce::IIRFilter hp, lp;
                hp.setCoefficients (juce::IIRCoefficients::makeHighPass (rate, 500.0));
                lp.setCoefficients (juce::IIRCoefficients::makeLowPass (rate, 3000.0));
                hp.processSamples (y, n);
                lp.processSamples (y, n);
                for (int i = 0; i < n; ++i) y[i] = 0.5f * std::tanh (3.0f * y[i]);
            }
            else
            {
                double read = 0.0;
                const int grain = (int) (rate * 0.05);
                for (int i = 0; i < n; ++i)
                {
                    const float t = (float) i / (float) n;
                    const float edge = juce::jmin (1.0f, (float) juce::jmin (i % step, step - i % step) / 64.0f);
                    if (fx == Stutter) y[i] = x[i % juce::jmin (step, n)] * edge;
                    else if (fx == Chop) y[i] = (i / step) % 2 != 0 ? 0.0f : x[i] * edge;
                    else if (fx == Tape) { y[i] = at (read) * (1.0f - t * t * t); read += 1.0 - t; }
                    else // Demon and Angel: two overlapping grains shift the pitch
                    {
                        const double ratio = fx == Demon ? 0.7 : 2.0;
                        float sum = 0.0f;
                        for (int g = 0; g < 2; ++g)
                        {
                            const int ph = (i + g * grain / 2) % grain;
                            const float win = std::sin (juce::MathConstants<float>::pi * (float) ph / (float) grain);
                            sum += win * win * at (i - ph + ph * ratio);
                        }
                        y[i] = fx == Demon ? std::tanh (1.6f * sum) : 0.6f * sum + 0.5f * x[i];
                    }
                }
            }
        }

        const int fade = juce::jmin (256, n / 2); // short crossfade so edges don't click
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < n; ++i)
            {
                const float g = juce::jmin (1.0f, (float) juce::jmin (i, n - 1 - i) / (float) fade);
                out.setSample (c, start + i, in.getSample (c, i) * (1.0f - g) + w.getSample (c, i) * g);
            }
    }

    void getStateInformation (juce::MemoryBlock& m) override
    {
        juce::MemoryOutputStream s (m, false);
        s.writeString (source.getFullPathName());
        s.writeInt ((int) strokes.size());
        for (auto& k : strokes) { s.writeInt (k.fx); s.writeFloat (k.a); s.writeFloat (k.b); }
    }

    void setStateInformation (const void* data, int size) override
    {
        juce::MemoryInputStream s (data, (size_t) size, false);
        const auto path = s.readString();
        std::vector<Stroke> saved;
        for (int n = s.readInt(); --n >= 0;)
        {
            const int fx = s.readInt();
            const float a = s.readFloat(), b = s.readFloat();
            saved.push_back ({ juce::jlimit (0, numFx - 1, fx), a, b });
        }
        if (path.isNotEmpty() && load (juce::File (path))) { strokes = saved; render(); }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "InkVox"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
};

struct DragButton : juce::TextButton
{
    DragButton() : juce::TextButton ("Drag to FL") {}
    std::function<juce::File()> makeFile;
    bool started = false;
    void mouseDown (const juce::MouseEvent&) override { started = false; }
    void mouseDrag (const juce::MouseEvent&) override
    {
        if (started) return;
        started = true;
        const auto file = makeFile();
        if (file.existsAsFile())
            juce::DragAndDropContainer::performExternalDragDropOfFiles (juce::StringArray (file.getFullPathName()), false, this);
    }
};

class Editor : public juce::AudioProcessorEditor, public juce::FileDragAndDropTarget, private juce::Timer
{
public:
    explicit Editor (InkVox& owner) : juce::AudioProcessorEditor (owner), p (owner)
    {
        for (auto* b : { &loadB, &recB, &playB, &undoB, &clearB }) addAndMakeVisible (b);
        addAndMakeVisible (drag);
        for (int i = 0; i < numFx; ++i)
        {
            auto& b = brush[i];
            b.setButtonText (fxNames[i]);
            b.setClickingTogglesState (true);
            b.setRadioGroupId (1);
            b.setColour (juce::TextButton::buttonColourId, juce::Colour (fxColours[i]).darker (1.4f));
            b.setColour (juce::TextButton::buttonOnColourId, juce::Colour (fxColours[i]));
            b.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
            b.onClick = [this, i] { current = i; };
            addAndMakeVisible (b);
        }
        brush[0].setToggleState (true, juce::dontSendNotification);

        loadB.onClick = [this]
        {
            chooser = std::make_unique<juce::FileChooser> ("Load a vocal", juce::File(), "*.wav;*.mp3;*.flac;*.aif;*.aiff;*.ogg");
            chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                  [this] (const juce::FileChooser& c) { p.load (c.getResult()); });
        };
        recB.onClick = [this] { if (p.recording) p.stopCapture(); else p.startCapture(); };
        playB.onClick = [this]
        {
            if (p.playing) p.playing = false;
            else if (! p.recording) { p.playPos = 0.0; p.playing = true; }
        };
        undoB.onClick = [this] { if (! p.strokes.empty()) { p.strokes.pop_back(); p.render(); } };
        clearB.onClick = [this] { p.strokes.clear(); p.render(); };
        drag.makeFile = [this]
        {
            const auto file = inkFile ("InkVox_");
            return p.wet.getNumSamples() > 0 && writeWav (p.wet, p.rate, file) ? file : juce::File();
        };
        setSize (900, 420);
        startTimerHz (30);
    }

    bool isInterestedInFileDrag (const juce::StringArray&) override { return true; }
    void filesDropped (const juce::StringArray& files, int, int) override { if (files.size() > 0) p.load (juce::File (files[0])); }

    void resized() override
    {
        int x = 10;
        for (auto* b : { &loadB, &recB, &playB, &undoB, &clearB }) { b->setBounds (x, 10, 100, 32); x += 106; }
        drag.setBounds (getWidth() - 180, 10, 170, 32);
        const int w = (getWidth() - 20) / numFx;
        for (int i = 0; i < numFx; ++i) brush[i].setBounds (10 + i * w, 52, w - 4, 34);
        wave = { 10, 96, getWidth() - 20, getHeight() - 106 };
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff121a2a));
        g.setColour (juce::Colour (0xff1d2840));
        g.fillRect (wave);
        const int len = p.wet.getNumSamples();
        if (len == 0)
        {
            g.setColour (juce::Colour (0xfff1ead8));
            g.drawText ("Drop a vocal here, press Load, or press Capture and play your vocal in FL", wave, juce::Justification::centred);
            return;
        }
        auto xOf = [this] (float f) { return wave.getX() + f * wave.getWidth(); };
        auto block = [&] (float a, float b, int fx)
        {
            const juce::Rectangle<float> r (xOf (a), (float) wave.getY(), xOf (b) - xOf (a), (float) wave.getHeight());
            g.setColour (juce::Colour (fxColours[fx]).withAlpha (0.35f));
            g.fillRect (r);
            g.setColour (juce::Colours::white);
            g.drawText (fxNames[fx], r, juce::Justification::centredTop);
        };
        for (auto& s : p.strokes) block (s.a, s.b, s.fx);
        if (from >= 0.0f) block (juce::jmin (from, to), juce::jmax (from, to), current);

        g.setColour (juce::Colour (0xfff1ead8));
        const float mid = (float) wave.getCentreY(), half = wave.getHeight() * 0.45f;
        for (int x = 0; x < wave.getWidth(); ++x)
        {
            const int s0 = (int) ((juce::int64) x * len / wave.getWidth());
            const int s1 = (int) ((juce::int64) (x + 1) * len / wave.getWidth());
            const auto range = p.wet.findMinMax (0, s0, juce::jmax (1, s1 - s0));
            g.drawVerticalLine (wave.getX() + x, mid - range.getEnd() * half, mid - range.getStart() * half + 1.0f);
        }
        if (p.playing)
        {
            g.setColour (juce::Colour (0xffffa23a));
            g.fillRect (xOf ((float) (p.playPos.load() / len)), (float) wave.getY(), 2.0f, (float) wave.getHeight());
        }
    }

    void mouseDown (const juce::MouseEvent& e) override
    {
        if (! wave.contains (e.getPosition()) || p.wet.getNumSamples() == 0) return;
        const float f = frac (e.x);
        if (e.mods.isRightButtonDown()) // right-click erases
        {
            p.strokes.erase (std::remove_if (p.strokes.begin(), p.strokes.end(),
                                             [f] (const Stroke& s) { return f >= s.a && f <= s.b; }), p.strokes.end());
            p.render();
        }
        else from = to = f;
    }
    void mouseDrag (const juce::MouseEvent& e) override { if (from >= 0.0f) to = frac (e.x); }
    void mouseUp (const juce::MouseEvent&) override
    {
        if (from >= 0.0f && std::abs (to - from) > 0.003f)
        {
            p.strokes.push_back ({ current, juce::jmin (from, to), juce::jmax (from, to) });
            p.render();
        }
        from = -1.0f;
    }

private:
    float frac (int x) const { return juce::jlimit (0.0f, 1.0f, (float) (x - wave.getX()) / (float) wave.getWidth()); }
    void timerCallback() override
    {
        playB.setButtonText (p.playing ? "Stop" : "Play");
        recB.setButtonText (p.recording ? "Stop capture" : "Capture");
        repaint();
    }

    InkVox& p;
    juce::TextButton loadB { "Load" }, recB { "Capture" }, playB { "Play" }, undoB { "Undo" }, clearB { "Clear" };
    juce::TextButton brush[numFx];
    DragButton drag;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::Rectangle<int> wave;
    int current = 0;
    float from = -1.0f, to = -1.0f;
};

juce::AudioProcessorEditor* InkVox::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new InkVox(); }
