#include <juce_audio_utils/juce_audio_utils.h>
using namespace juce;

static const char* fxNames[] = { "Reverse Reverb", "Reverse", "Stutter", "Delay Throw" };
static const Colour fxColours[] = { Colour(0xff9b5cff), Colour(0xffff4d6d), Colour(0xffffc233), Colour(0xff2ed3b7) };
struct Mark { int start, end, type; };

class Proc : public AudioProcessor {
public:
    AudioProcessorValueTreeState params;
    std::vector<float> rec, fx;
    std::vector<Mark> marks;
    SpinLock lock;
    std::atomic<int> length { 0 }, playPos { 0 };
    std::atomic<bool> capturing { false };
    double sr = 44100.0;
    std::atomic<double> bpm { 120.0 };

    Proc() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo())
                                             .withOutput("Out", AudioChannelSet::stereo())),
             params(*this, nullptr, "p", layout()) {}

    static AudioProcessorValueTreeState::ParameterLayout layout() {
        auto f = [](const char* id, const char* name, float lo, float hi, float def) {
            return std::make_unique<AudioParameterFloat>(ParameterID { id, 1 }, name, lo, hi, def); };
        return { f("mix", "Cantidad", 0, 1, 0.6f), f("fb", "Feedback", 0.1f, 0.85f, 0.5f),
                 f("size", "Espacio", 0, 1, 0.7f), f("sens", "Umbral dB", -60, -15, -38),
                 std::make_unique<AudioParameterChoice>(ParameterID { "div", 1 }, "Ritmo",
                     StringArray { "1/4", "1/8", "1/8T", "1/16" }, 1) };
    }
    float val(const char* id) { return params.getRawParameterValue(id)->load(); }

    void prepareToPlay(double rate, int) override { sr = rate; rec.resize((size_t) (rate * 300), 0.0f); }
    void releaseResources() override {}

    void processBlock(AudioBuffer<float>& buf, MidiBuffer&) override {
        ScopedNoDenormals nd;
        auto* head = getPlayHead();
        if (head == nullptr) return;
        auto pos = head->getPosition();
        if (! pos) return;
        if (auto b = pos->getBpm()) bpm = *b;
        auto t = pos->getTimeInSamples();
        if (! pos->getIsPlaying() || ! t || *t < 0) return;
        const int start = (int) *t, n = buf.getNumSamples(), chans = buf.getNumChannels();
        playPos = start;
        if (capturing) {
            for (int i = 0; i < n && start + i < (int) rec.size(); ++i)
                rec[(size_t) (start + i)] = buf.getSample(0, i);
            length = jmax(length.load(), jmin(start + n, (int) rec.size()));
            return;
        }
        const SpinLock::ScopedTryLockType sl(lock);
        if (! sl.isLocked()) return;
        const float mix = val("mix");
        for (int i = 0; i < n && start + i < (int) fx.size(); ++i)
            for (int c = 0; c < chans; ++c)
                buf.addSample(c, i, fx[(size_t) (start + i)] * mix);
    }

    // Genera la pista de efectos a partir de las marcas (hilo de interfaz)
    void render() {
        const int len = length;
        std::vector<float> out((size_t) len, 0.0f);
        const int step = (int) (sr * 60.0 / bpm * std::array<double, 4> { 1.0, 0.5, 1.0 / 3.0, 0.25 }[(size_t) val("div")]);
        const float fb = val("fb");
        auto src = [&](int i) { return i >= 0 && i < len ? rec[(size_t) i] : 0.0f; };
        for (auto& m : marks) {
            const int n = jmin(m.end, len) - m.start;
            if (n < 64 || step < 64) continue;
            std::vector<float> w((size_t) n, 0.0f);
            if (m.type == 0) {
                const int g = jmin(n, (int) (sr * 0.3));
                for (int i = 0; i < g; ++i) w[(size_t) i] = src(m.end + g - 1 - i);
                Reverb rv; rv.setSampleRate(sr);
                Reverb::Parameters p; p.roomSize = val("size"); p.wetLevel = 0.8f; p.dryLevel = 0.0f;
                rv.setParameters(p); rv.processMono(w.data(), n);
                std::reverse(w.begin(), w.end());
            } else if (m.type == 1) {
                const int g = jmin(n, (int) (sr * 0.7));
                for (int i = 0; i < g; ++i) w[(size_t) (n - g + i)] = src(m.end + g - 1 - i) * ((float) i / g);
            } else if (m.type == 2) {
                for (int i = 0; i < n; ++i) {
                    const int k = (n - 1 - i) % step, j = step - 1 - k;
                    const float env = jmin(1.0f, jmin(j, k) / 128.0f);
                    w[(size_t) i] = src(m.end + j) * env * (0.25f + 0.75f * i / n);
                }
            } else {
                float gain = fb;
                for (int at = 0; at < n; at += step, gain *= fb)
                    for (int i = 0; i < step && at + i < n; ++i)
                        w[(size_t) (at + i)] = src(m.start - step + i) * gain * jmin(1.0f, jmin(i, step - i) / 128.0f);
            }
            for (int i = 0; i < n; ++i)
                out[(size_t) (m.start + i)] += w[(size_t) i] * jmin(1.0f, jmin(i, n - 1 - i) / 128.0f);
        }
        const SpinLock::ScopedLockType sl(lock);
        fx.swap(out);
    }

    void autoMark() {
        const int hop = (int) (sr * 0.01), len = length, beat = (int) (sr * 60.0 / bpm);
        const float thr = Decibels::decibelsToGain(val("sens"));
        int lastVoice = 0, count = 0;
        marks.clear();
        for (int i = 0; i + hop <= len; i += hop) {
            float e = 0; for (int j = 0; j < hop; ++j) e += rec[(size_t) (i + j)] * rec[(size_t) (i + j)];
            if (std::sqrt(e / hop) < thr) continue;
            const int gap = i - lastVoice;
            if (gap > (int) (sr * 0.35)) {
                marks.push_back({ i - jmin(gap, beat * 2), i, count++ % 3 });
                if (lastVoice > 0 && gap >= beat * 4) marks.push_back({ lastVoice, lastVoice + beat * 2, 3 });
            }
            lastVoice = i + hop;
        }
        render();
    }

    void getStateInformation(MemoryBlock& d) override {
        MemoryOutputStream s(d, false);
        auto xml = params.copyState().createXml();
        s.writeString(xml->toString());
        s.writeInt((int) marks.size());
        for (auto& m : marks) { s.writeInt(m.start); s.writeInt(m.end); s.writeInt(m.type); }
        s.writeInt(length);
        s.write(rec.data(), (size_t) length.load() * sizeof(float));
    }
    void setStateInformation(const void* data, int size) override {
        MemoryInputStream s(data, (size_t) size, false);
        if (auto xml = parseXML(s.readString())) params.replaceState(ValueTree::fromXml(*xml));
        marks.clear();
        for (int i = s.readInt(); i > 0 && ! s.isExhausted(); --i) {
            const int a = s.readInt(), b = s.readInt(), t = s.readInt();
            marks.push_back({ a, b, jlimit(0, 3, t) });
        }
        const int len = jmax(0, s.readInt());
        if ((size_t) len > rec.size()) rec.resize((size_t) len);
        s.read(rec.data(), len * (int) sizeof(float));
        length = len;
        render();
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "HuecoFX"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
};

class Editor : public AudioProcessorEditor, private Timer {
    Proc& p;
    TextButton capture { "1. Capturar" }, automatic { "2. Auto" }, clear { "Borrar todo" }, exportBtn { "Exportar WAV" };
    TextButton fxBtn[4];
    Slider knobs[5];
    Label labels[5];
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> att[5];
    std::unique_ptr<FileChooser> chooser;
    Rectangle<int> wave { 20, 100, 760, 200 };
    int selected = 0, dragFrom = -1;

    int toSample(int x) const { return (int) ((double) jlimit(0, wave.getWidth(), x - wave.getX()) / wave.getWidth() * p.length); }
    float toX(int s) const { return wave.getX() + (float) wave.getWidth() * s / jmax(1, p.length.load()); }

public:
    Editor(Proc& proc) : AudioProcessorEditor(proc), p(proc) {
        for (auto* b : { &capture, &automatic, &clear, &exportBtn }) addAndMakeVisible(b);
        capture.setClickingTogglesState(true);
        capture.setToggleState(p.capturing, dontSendNotification);
        capture.setColour(TextButton::buttonOnColourId, Colours::red);
        capture.onClick = [this] {
            const bool on = capture.getToggleState();
            if (on) { std::fill(p.rec.begin(), p.rec.end(), 0.0f); p.length = 0; p.marks.clear(); p.render(); }
            p.capturing = on;
        };
        automatic.onClick = [this] { if (! p.capturing) p.autoMark(); repaint(); };
        clear.onClick = [this] { p.marks.clear(); p.render(); repaint(); };
        exportBtn.onClick = [this] {
            chooser = std::make_unique<FileChooser>("Guardar pista de FX", File(), "*.wav");
            chooser->launchAsync(FileBrowserComponent::saveMode | FileBrowserComponent::warnAboutOverwriting, [this](const FileChooser& fc) {
                auto file = fc.getResult();
                if (file == File() || p.fx.empty()) return;
                file.deleteFile();
                auto stream = file.createOutputStream();
                if (stream == nullptr) return;
                std::unique_ptr<AudioFormatWriter> w(WavAudioFormat().createWriterFor(stream.get(), p.sr, 1, 24, {}, 0));
                if (w == nullptr) return;
                stream.release();
                AudioBuffer<float> b(1, (int) p.fx.size());
                b.copyFrom(0, 0, p.fx.data(), b.getNumSamples());
                b.applyGain(p.val("mix"));
                w->writeFromAudioSampleBuffer(b, 0, b.getNumSamples());
            });
        };
        for (int i = 0; i < 4; ++i) {
            fxBtn[i].setButtonText(fxNames[i]);
            fxBtn[i].setClickingTogglesState(true);
            fxBtn[i].setRadioGroupId(1);
            fxBtn[i].setColour(TextButton::buttonColourId, fxColours[i].withAlpha(0.25f));
            fxBtn[i].setColour(TextButton::buttonOnColourId, fxColours[i]);
            fxBtn[i].onClick = [this, i] { selected = i; };
            addAndMakeVisible(fxBtn[i]);
        }
        fxBtn[0].setToggleState(true, dontSendNotification);
        const char* ids[] = { "mix", "fb", "size", "sens", "div" };
        const char* names[] = { "Cantidad", "Feedback", "Espacio", "Umbral", "Ritmo" };
        for (int i = 0; i < 5; ++i) {
            knobs[i].setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
            knobs[i].setTextBoxStyle(Slider::TextBoxBelow, false, 60, 18);
            labels[i].setText(names[i], dontSendNotification);
            labels[i].setJustificationType(Justification::centred);
            addAndMakeVisible(knobs[i]); addAndMakeVisible(labels[i]);
            att[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(p.params, ids[i], knobs[i]);
            knobs[i].onDragEnd = [this] { p.render(); };
        }
        setSize(800, 440);
        startTimerHz(30);
    }
    void timerCallback() override { repaint(); }

    void resized() override {
        int x = 20;
        for (auto* b : { &capture, &automatic, &clear, &exportBtn }) { b->setBounds(x, 14, 130, 30); x += 140; }
        for (int i = 0; i < 4; ++i) fxBtn[i].setBounds(20 + i * 192, 58, 184, 30);
        for (int i = 0; i < 5; ++i) { labels[i].setBounds(40 + i * 150, 312, 120, 20); knobs[i].setBounds(40 + i * 150, 332, 120, 94); }
    }

    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff16161d));
        g.setColour(Colour(0xff22222d)); g.fillRoundedRectangle(wave.toFloat(), 8.0f);
        g.setColour(Colours::white.withAlpha(0.7f));
        const int len = p.length;
        if (len == 0) g.drawText("Pulsa Capturar y reproduce la voz en tu DAW", wave, Justification::centred);
        for (int x = 0; len > 0 && x < wave.getWidth(); ++x) {
            const int a = (int) ((int64) x * len / wave.getWidth()), b = (int) ((int64) (x + 1) * len / wave.getWidth());
            float peak = 0;
            for (int i = a; i < b; i += 8) peak = jmax(peak, std::abs(p.rec[(size_t) i]));
            const float h = jmin(1.0f, peak) * 95.0f;
            g.drawVerticalLine(wave.getX() + x, wave.getCentreY() - h, wave.getCentreY() + h + 1);
        }
        for (auto& m : p.marks) {
            g.setColour(fxColours[m.type].withAlpha(0.45f));
            g.fillRect(Rectangle<float>::leftTopRightBottom(toX(m.start), (float) wave.getY(), toX(m.end), (float) wave.getBottom()));
        }
        if (len > 0) { g.setColour(Colours::white); g.drawVerticalLine((int) toX(jmin(p.playPos.load(), len)), (float) wave.getY(), (float) wave.getBottom()); }
    }

    // Lapiz: arrastrar pinta, clic derecho borra
    void mouseDown(const MouseEvent& e) override {
        dragFrom = -1;
        if (! wave.contains(e.getPosition()) || p.capturing || p.length == 0) return;
        const int s = toSample(e.x);
        if (e.mods.isRightButtonDown()) {
            p.marks.erase(std::remove_if(p.marks.begin(), p.marks.end(), [s](const Mark& m) { return s >= m.start && s < m.end; }), p.marks.end());
            p.render();
        } else { dragFrom = s; p.marks.push_back({ s, s, selected }); }
    }
    void mouseDrag(const MouseEvent& e) override {
        if (dragFrom < 0 || p.marks.empty()) return;
        const int s = toSample(e.x);
        p.marks.back().start = jmin(dragFrom, s); p.marks.back().end = jmax(dragFrom, s);
    }
    void mouseUp(const MouseEvent&) override { if (dragFrom >= 0) p.render(); dragFrom = -1; }
};

AudioProcessorEditor* Proc::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Proc(); }
