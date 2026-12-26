#include <juce_audio_utils/juce_audio_utils.h>
using namespace juce;

static const char* fxNames[] = { "Reverse Reverb", "Reverse", "Stutter", "Delay Throw", "Tape Stop", "Reverb Throw", "Telefono", "Demon", "Doubler" };
static const Colour fxColours[] = { Colour(0xff9b5cff), Colour(0xffff4d6d), Colour(0xffffc233), Colour(0xff2ed3b7), Colour(0xff4d9dff), Colour(0xffff8a3d), Colour(0xff8bd450), Colour(0xffff6ad5), Colour(0xff5ce1ff) };
struct Mark { int start, end, type; };

class Proc : public AudioProcessor {
public:
    AudioProcessorValueTreeState params;
    std::vector<float> rec, fx, wet, keep;
    std::atomic<int> first { 0 };
    float gateGain = 1.0f, env = 0.0f;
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
        AudioProcessorValueTreeState::ParameterLayout l { f("mix", "Cantidad", 0, 1, 0.6f), f("fb", "Feedback", 0.1f, 0.85f, 0.5f),
                 f("size", "Espacio", 0, 1, 0.7f), f("sens", "Umbral dB", -60, -15, -38),
                 std::make_unique<AudioParameterChoice>(ParameterID { "div", 1 }, "Ritmo",
                     StringArray { "1/4", "1/8", "1/8T", "1/16", "1/32" }, 1),
                 std::make_unique<AudioParameterChoice>(ParameterID { "tmode", 1 }, "Cinta", StringArray { "Tape Stop", "Tape Start", "Halftime" }, 0),
                 std::make_unique<AudioParameterBool>(ParameterID { "dry", 1 }, "Seco", false),
                 std::make_unique<AudioParameterBool>(ParameterID { "gate", 1 }, "Gate", false) };
        for (int i = 0; i < 9; ++i)
            l.add(std::make_unique<AudioParameterFloat>(ParameterID { "m" + String(i), 1 }, fxNames[i], 0.0f, 1.0f, 1.0f));
        return l;
    }
    float val(StringRef id) { return params.getRawParameterValue(id)->load(); }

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
            first = jmin(first.load(), start);
            for (int i = 0; i < n && start + i < (int) rec.size(); ++i)
                rec[(size_t) (start + i)] = buf.getSample(0, i);
            length = jmax(length.load(), jmin(start + n, (int) rec.size()));
            return;
        }
        if (val("dry") > 0.5f) return;
        if (val("gate") > 0.5f) {
            const float thr = Decibels::decibelsToGain(val("sens"));
            const float rel = std::exp(-1.0f / (float) (sr * 0.12)), att = 1.0f - std::exp(-1.0f / (float) (sr * 0.003));
            for (int i = 0; i < n; ++i) {
                env = jmax(std::abs(buf.getSample(0, i)), env * rel);
                gateGain += att * ((env > thr ? 1.0f : 0.02f) - gateGain);
                for (int c = 0; c < chans; ++c) buf.setSample(c, i, buf.getSample(c, i) * gateGain);
            }
        }
        const SpinLock::ScopedTryLockType sl(lock);
        if (! sl.isLocked()) return;
        const float mix = val("mix");
        for (int i = 0; i < n && start + i < (int) fx.size(); ++i) {
            const auto k = (size_t) (start + i);
            for (int c = 0; c < chans; ++c)
                buf.setSample(c, i, buf.getSample(c, i) * keep[k] + wet[k] + fx[k] * mix);
        }
    }

    int beatLen() const { return (int) (sr * 60.0 / bpm); }

    // Genera la pista de efectos a partir de las marcas (hilo de interfaz)
    void render() {
        const int len = length, total = len > 0 ? len + beatLen() * 4 : 0;
        std::vector<float> out((size_t) total, 0.0f), rp((size_t) total, 0.0f), kp((size_t) total, 1.0f);
        const int step = (int) (sr * 60.0 / bpm * std::array<double, 5> { 1.0, 0.5, 1.0 / 3.0, 0.25, 0.125 }[(size_t) val("div")]);
        const float fb = val("fb");
        auto src = [&](int i) { return i >= 0 && i < len ? rec[(size_t) i] : 0.0f; };
        for (auto& m : marks) {
            const int n = jmin(m.end, total) - m.start;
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
            } else if (m.type == 4) {
                const int mode = (int) val("tmode");
                for (int i = 0; i < n; ++i) {
                    const double u = (double) i / n;
                    const double at = m.start + n * (mode == 0 ? u - u * u * 0.5 : mode == 1 ? 0.5 + u * u * 0.5 : u * 0.5);
                    const int k = (int) at; const float f = (float) (at - k);
                    const double g = mode == 0 ? (1 - u) * 5 : mode == 1 ? u * 5 : 1.0;
                    w[(size_t) i] = (src(k) * (1 - f) + src(k + 1) * f) * (float) jmin(1.0, g);
                }
            } else if (m.type == 7) {
                const int L = (int) (sr * 0.05);
                for (int i = 0; i < n; ++i)
                    for (int o : { 0, L / 2 }) {
                        const int ph = (i + o) % L;
                        const float win = 0.5f - 0.5f * std::cos(MathConstants<float>::twoPi * ph / L);
                        w[(size_t) i] += src(m.start + i - ph + (int) (ph * 0.7f)) * win * 1.2f;
                    }
            } else if (m.type == 8) {
                for (int i = 0; i < n; ++i) {
                    const double wob = 0.003 * std::sin(MathConstants<double>::twoPi * 0.7 * i / sr);
                    w[(size_t) i] = 0.6f * (src(m.start + i - (int) (sr * (0.017 + wob))) + src(m.start + i - (int) (sr * (0.031 - wob))));
                }
            } else if (m.type == 5) {
                const int g = jmin(m.start, (int) (sr * 0.4));
                std::vector<float> t((size_t) (g + n), 0.0f);
                for (int i = 0; i < g; ++i) t[(size_t) i] = src(m.start - g + i);
                Reverb rv; rv.setSampleRate(sr);
                Reverb::Parameters p; p.roomSize = val("size"); p.wetLevel = 0.8f; p.dryLevel = 0.0f;
                rv.setParameters(p); rv.processMono(t.data(), g + n);
                std::copy(t.begin() + g, t.end(), w.begin());
            } else if (m.type == 6) {
                IIRFilter hp, lp;
                hp.setCoefficients(IIRCoefficients::makeHighPass(sr, 500.0));
                lp.setCoefficients(IIRCoefficients::makeLowPass(sr, 2800.0));
                for (int i = 0; i < n; ++i) w[(size_t) i] = lp.processSingleSampleRaw(hp.processSingleSampleRaw(src(m.start + i))) * 1.5f;
            } else {
                float gain = fb;
                for (int at = 0; at < n; at += step, gain *= fb)
                    for (int i = 0; i < step && at + i < n; ++i)
                        w[(size_t) (at + i)] = src(m.start - step + i) * gain * jmin(1.0f, jmin(i, step - i) / 128.0f);
            }
            for (int i = 0; i < n; ++i)
{
                const float fade = jmin(1.0f, jmin(i, n - 1 - i) / 128.0f) * val("m" + String(m.type));
                const auto k = (size_t) (m.start + i);
                if (m.type == 4 || m.type == 6 || m.type == 7) { kp[k] = jmin(kp[k], 1.0f - fade); rp[k] += w[(size_t) i] * fade; }
                else out[k] += w[(size_t) i] * fade;
            }
        }
        const SpinLock::ScopedLockType sl(lock);
        fx.swap(out); wet.swap(rp); keep.swap(kp);
    }

    void autoMark() {
        const int hop = (int) (sr * 0.01), len = length, beat = beatLen();
        std::vector<float> e;
        for (int i = first; i + hop <= len; i += hop) {
            float sum = 0; for (int j = 0; j < hop; ++j) sum += rec[(size_t) (i + j)] * rec[(size_t) (i + j)];
            e.push_back(std::sqrt(sum / hop));
        }
        if (e.empty()) return;
        auto sorted = e; std::sort(sorted.begin(), sorted.end());
        const float open = jmax(Decibels::decibelsToGain(val("sens")), sorted[sorted.size() / 10] * 2.5f);
        std::vector<std::pair<int, int>> voice;
        bool on = false; int from = 0;
        for (int k = 0; k <= (int) e.size(); ++k) {
            const float v = k < (int) e.size() ? e[(size_t) k] : 0.0f;
            const int at = first + k * hop;
            if (! on && v > open) { on = true; from = at; }
            else if (on && v < open * 0.5f) {
                on = false;
                if (! voice.empty() && from - voice.back().second < (int) (sr * 0.18)) voice.back().second = at;
                else if (at - from > (int) (sr * 0.08)) voice.push_back({ from, at });
            }
        }
        marks.clear();
        for (size_t i = 0; i < voice.size(); ++i) {
            const int a = voice[i].first, prev = i > 0 ? voice[i - 1].second : jmax(0, first - beat * 2);
            const int gap = a - prev;
            if (gap >= beat / 2)
                marks.push_back({ jmax(prev, a - beat * (gap >= beat * 2 ? 2 : 1)), a, gap >= beat * 2 ? 0 : gap >= beat ? 1 : 2 });
            const int end = voice[i].second;
            if (i + 1 == voice.size())
                marks.push_back({ jmax(a, end - beat), end, 4 });
            else if (voice[i + 1].first - end >= beat * 4)
                marks.push_back({ end, end + beat * 2, i % 2 == 0 ? 3 : 5 });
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
        s.writeInt(first);
    }
    void setStateInformation(const void* data, int size) override {
        MemoryInputStream s(data, (size_t) size, false);
        if (auto xml = parseXML(s.readString())) params.replaceState(ValueTree::fromXml(*xml));
        marks.clear();
        for (int i = s.readInt(); i > 0 && ! s.isExhausted(); --i) {
            const int a = s.readInt(), b = s.readInt(), t = s.readInt();
            marks.push_back({ a, b, jlimit(0, 8, t) });
        }
        const int len = jmax(0, s.readInt());
        if ((size_t) len > rec.size()) rec.resize((size_t) len);
        s.read(rec.data(), len * (int) sizeof(float));
        length = len;
        first = jlimit(0, len, s.readInt());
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

struct Look : LookAndFeel_V4 {
    Look() {
        setColour(Slider::textBoxTextColourId, Colour(0xffc9c7d6));
        setColour(Slider::textBoxOutlineColourId, Colours::transparentBlack);
    }
    void drawRotarySlider(Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider& s) override {
        auto area = Rectangle<int>(x, y, w, h).toFloat();
        const float r = jmin(area.getWidth(), area.getHeight()) * 0.5f - 5.0f;
        const auto c = area.getCentre();
        const float angle = a0 + pos * (a1 - a0);
        const auto accent = s.findColour(Slider::rotarySliderFillColourId);
        auto arc = [&](float to, Colour col, float width) {
            Path p; p.addCentredArc(c.x, c.y, r, r, 0, a0, to, true);
            g.setColour(col); g.strokePath(p, PathStrokeType(width, PathStrokeType::curved, PathStrokeType::rounded)); };
        arc(a1, Colour(0xff0e0e13), 4.0f);
        arc(angle, accent.withAlpha(0.25f), 9.0f);
        arc(angle, accent, 3.0f);
        auto body = Rectangle<float>(r * 1.6f, r * 1.6f).withCentre(c);
        g.setColour(Colours::black.withAlpha(0.45f)); g.fillEllipse(body.translated(0, 4.0f));
        g.setGradientFill(ColourGradient(Colour(0xff494954), c.x, body.getY(), Colour(0xff1c1c23), c.x, body.getBottom(), false));
        g.fillEllipse(body);
        g.setColour(Colours::white.withAlpha(0.12f)); g.drawEllipse(body.reduced(1.0f), 1.0f);
        g.setColour(Colours::white);
        g.drawLine(Line<float>(c.getPointOnCircumference(r * 0.3f, angle), c.getPointOnCircumference(r * 0.7f, angle)), 2.5f);
    }
    void drawButtonBackground(Graphics& g, Button& b, const Colour&, bool over, bool) override {
        auto r = b.getLocalBounds().toFloat().reduced(1.0f);
        const bool on = b.getToggleState();
        auto col = b.findColour(on ? TextButton::buttonOnColourId : TextButton::buttonColourId);
        g.setColour(col.withMultipliedBrightness(over ? 1.2f : 1.0f));
        g.fillRoundedRectangle(r, r.getHeight() * 0.5f);
        g.setColour(Colours::white.withAlpha(on ? 0.6f : 0.12f));
        g.drawRoundedRectangle(r, r.getHeight() * 0.5f, 1.0f);
    }
};

struct DragButton : TextButton {
    std::function<void()> onDrag;
    bool busy = false;
    void mouseDrag(const MouseEvent& e) override { if (! busy && e.getDistanceFromDragStart() > 8 && onDrag) { busy = true; onDrag(); } }
    void mouseUp(const MouseEvent& e) override { busy = false; TextButton::mouseUp(e); }
};

class Editor : public AudioProcessorEditor, private Timer {
    Proc& p;
    Look look;
    TextButton btn[8], fxBtn[9], dryBtn { "Oir seco" };
    DragButton dragBtn;
    Slider mixSl[9];
    ComboBox tape;
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> mixAtt[9];
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> dryAtt;
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> tapeAtt;
    Rectangle<int> mini { 256, 66, 800, 34 };
    Slider knobs[5];
    Label labels[5];
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> att[5];
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> gateAtt;
    std::unique_ptr<FileChooser> chooser;
    std::vector<std::vector<Mark>> history;
    Rectangle<int> wave { 256, 140, 800, 300 };
    double viewStart = 0, viewLen = 441000;
    int selected = 0, sel = -1, drag = 0, anchor = 0;
    Mark orig {};

    float toX(int s) const { return (float) (wave.getX() + wave.getWidth() * (s - viewStart) / viewLen); }
    int rawSample(int x) const { return jmax(0, (int) (viewStart + viewLen * (x - wave.getX()) / wave.getWidth())); }
    int toSample(int x) const {
        const int s = rawSample(x);
        if (! btn[4].getToggleState()) return s;
        const double grid = p.beatLen() / 4.0;
        return (int) (std::round(s / grid) * grid);
    }
    void push() { history.push_back(p.marks); if (history.size() > 50) history.erase(history.begin()); }
    void commit() { p.render(); repaint(); }
    void fit() {
        const int bar = p.beatLen() * 4, a = jmax(0, p.first.load() - bar);
        viewStart = a; viewLen = jmax(bar * 2, p.length + bar - a);
    }
    void removeSelected() {
        if (sel < 0 || sel >= (int) p.marks.size()) return;
        push(); p.marks.erase(p.marks.begin() + sel); sel = -1; commit();
    }

public:
    ~Editor() override { setLookAndFeel(nullptr); }
    Editor(Proc& proc) : AudioProcessorEditor(proc), p(proc) {
        setLookAndFeel(&look);
        const char* texts[] = { "Capturar", "Auto", "Deshacer", "Borrar", "Iman", "Gate", "Ver todo", "Exportar" };
        for (int i = 0; i < 8; ++i) {
            btn[i].setButtonText(texts[i]);
            btn[i].setColour(TextButton::buttonColourId, Colour(0xff2b2b35));
            btn[i].setColour(TextButton::buttonOnColourId, i == 0 ? Colours::red : fxColours[0]);
            addAndMakeVisible(btn[i]);
        }
        btn[0].setClickingTogglesState(true); btn[4].setClickingTogglesState(true); btn[5].setClickingTogglesState(true);
        btn[0].setToggleState(p.capturing, dontSendNotification);
        btn[4].setToggleState(true, dontSendNotification);
        gateAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(p.params, "gate", btn[5]);
        btn[0].onClick = [this] {
            const bool on = btn[0].getToggleState();
            if (on) { std::fill(p.rec.begin(), p.rec.end(), 0.0f); p.length = 0; p.first = (int) p.rec.size(); p.marks.clear(); history.clear(); sel = -1; p.render(); }
            p.capturing = on;
            if (! on) { p.first = jmin(p.first.load(), p.length.load()); p.render(); fit(); }
        };
        btn[1].onClick = [this] { if (p.capturing) return; push(); p.autoMark(); sel = -1; };
        btn[2].onClick = [this] { if (history.empty()) return; p.marks = history.back(); history.pop_back(); sel = -1; commit(); };
        btn[3].onClick = [this] { if (sel >= 0) removeSelected(); else { push(); p.marks.clear(); commit(); } };
        btn[6].onClick = [this] { fit(); };
        btn[7].onClick = [this] {
            chooser = std::make_unique<FileChooser>("Guardar pista de FX", File(), "*.wav");
            chooser->launchAsync(FileBrowserComponent::saveMode | FileBrowserComponent::warnAboutOverwriting, [this](const FileChooser& fc) {
                auto file = fc.getResult();
                if (file == File() || p.fx.empty()) return;
                writeWav(file);
            });
        };
        dragBtn.setButtonText("Arrastrar al DAW");
        dragBtn.onDrag = [this] {
            auto file = File::getSpecialLocation(File::tempDirectory).getChildFile("HuecoFX_" + String(Time::currentTimeMillis()) + ".wav");
            if (writeWav(file)) DragAndDropContainer::performExternalDragDropOfFiles({ file.getFullPathName() }, false, this);
        };
        addAndMakeVisible(dragBtn);
        dryBtn.setClickingTogglesState(true);
        dryBtn.setColour(TextButton::buttonOnColourId, fxColours[2].darker());
        addAndMakeVisible(dryBtn);
        dryAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(p.params, "dry", dryBtn);
        tape.addItemList({ "Tape Stop", "Tape Start", "Halftime" }, 1);
        addAndMakeVisible(tape);
        tapeAtt = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment>(p.params, "tmode", tape);
        tape.onChange = [this] { p.render(); };
        for (int i = 0; i < 9; ++i) {
            mixSl[i].setSliderStyle(Slider::LinearBar);
            mixSl[i].setColour(Slider::trackColourId, fxColours[i].withAlpha(0.45f));
            addAndMakeVisible(mixSl[i]);
            mixAtt[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(p.params, "m" + String(i), mixSl[i]);
            mixSl[i].textFromValueFunction = [](double v) { return String(roundToInt(v * 100)) + " %"; };
            mixSl[i].updateText();
            mixSl[i].onDragEnd = [this] { p.render(); };
        }
        for (int i = 0; i < 9; ++i) {
            fxBtn[i].setButtonText(fxNames[i]);
            fxBtn[i].setColour(TextButton::buttonColourId, fxColours[i].withAlpha(0.25f));
            fxBtn[i].setColour(TextButton::buttonOnColourId, fxColours[i]);
            fxBtn[i].onClick = [this, i] {
                selected = i;
                for (int k = 0; k < 9; ++k) fxBtn[k].setToggleState(k == i, dontSendNotification);
                if (sel >= 0 && sel < (int) p.marks.size()) { push(); p.marks[(size_t) sel].type = i; commit(); }
            };
            addAndMakeVisible(fxBtn[i]);
        }
        fxBtn[0].setToggleState(true, dontSendNotification);
        const char* ids[] = { "mix", "fb", "size", "sens", "div" };
        const char* names[] = { "Cantidad", "Feedback", "Espacio", "Umbral", "Ritmo" };
        for (int i = 0; i < 5; ++i) {
            knobs[i].setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
            knobs[i].setTextBoxStyle(Slider::TextBoxBelow, false, 60, 18);
            knobs[i].setColour(Slider::rotarySliderFillColourId, fxColours[i == 3 ? 3 : 0]);
            labels[i].setText(names[i], dontSendNotification);
            labels[i].setJustificationType(Justification::centred);
            addAndMakeVisible(knobs[i]); addAndMakeVisible(labels[i]);
            att[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(p.params, ids[i], knobs[i]);
            knobs[i].onDragEnd = [this] { p.render(); };
            if (i < 4) {
                knobs[i].textFromValueFunction = [i](double v) {
                    return i == 3 ? String(roundToInt(v)) + " dB" : String(roundToInt(v * 100)) + " %"; };
                knobs[i].updateText();
            }
        }
        setWantsKeyboardFocus(true);
        setSize(1080, 620);
        if (p.length > 0) fit();
        startTimerHz(30);
    }
    void timerCallback() override { repaint(); }

    bool writeWav(const File& file) {
        if (p.fx.empty()) return false;
        file.deleteFile();
        auto stream = file.createOutputStream();
        if (stream == nullptr) return false;
        std::unique_ptr<AudioFormatWriter> w(WavAudioFormat().createWriterFor(stream.get(), p.sr, 1, 24, {}, 0));
        if (w == nullptr) return false;
        stream.release();
        AudioBuffer<float> b(1, (int) p.fx.size());
        b.copyFrom(0, 0, p.fx.data(), b.getNumSamples());
        b.applyGain(p.val("mix"));
        b.addFrom(0, 0, p.wet.data(), b.getNumSamples());
        return w->writeFromAudioSampleBuffer(b, 0, b.getNumSamples());
    }
    void scrub(int x) {
        viewStart = jlimit(0.0, (double) p.length, (double) (x - mini.getX()) / mini.getWidth() * p.length - viewLen * 0.5);
        repaint();
    }

    void resized() override {
        for (int i = 0; i < 8; ++i) btn[i].setBounds(150 + i * 84, 16, 80, 28);
        dryBtn.setBounds(826, 16, 90, 28); dragBtn.setBounds(922, 16, 146, 28);
        for (int i = 0; i < 9; ++i) { fxBtn[i].setBounds(20, 68 + i * 44, 130, 36); mixSl[i].setBounds(156, 72 + i * 44, 68, 28); }
        const int kx[] = { 900, 580, 430, 280, 730 };
        for (int i = 0; i < 5; ++i) { knobs[i].setBounds(kx[i], 476, 100, 108); labels[i].setBounds(kx[i], 586, 100, 18); }
        tape.setBounds(30, 520, 180, 30);
    }

    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff141a2a));
        g.setColour(Colours::white); g.setFont(FontOptions(28.0f, Font::bold));
        g.drawText("huecoFX", 16, 14, 130, 32, Justification::centredLeft);
        g.setColour(Colour(0xff1e273d));
        g.fillRoundedRectangle(12.0f, 60.0f, 220.0f, 404.0f, 12.0f);
        g.fillRoundedRectangle(12.0f, 472.0f, 1056.0f, 138.0f, 12.0f);
        g.setColour(Colour(0xff0b0f1a));
        g.fillRoundedRectangle(244.0f, 60.0f, 824.0f, 404.0f, 12.0f);
        g.setFont(FontOptions(13.0f));
        g.setColour(Colours::white.withAlpha(0.6f));
        g.drawText("Modo de cinta", tape.getBounds().translated(0, -26), Justification::centredLeft);
        g.drawText(p.capturing ? "CAPTURANDO..." : "Rueda: zoom | Mayus+rueda: mover | Supr: borrar", 256, 444, 600, 18, Justification::centredLeft);
        g.drawText(String(p.bpm.load(), 1) + " BPM", 956, 444, 100, 18, Justification::centredRight);
        const int len = p.length, beat = p.beatLen();
        if (len == 0) { g.drawText("Pulsa Capturar y reproduce la parte de la voz que quieras", wave, Justification::centred); return; }

        for (int x = 0; x < mini.getWidth(); x += 3) {
            const int a = (int) ((int64) x * len / mini.getWidth()), b = jmin(len, (int) ((int64) (x + 3) * len / mini.getWidth()));
            float peak = 0;
            for (int i = a; i < b; i += 32) peak = jmax(peak, std::abs(p.rec[(size_t) i]));
            const float h = jmin(1.0f, peak) * 16.0f + 0.5f;
            g.fillRect((float) (mini.getX() + x), mini.getCentreY() - h, 2.0f, h * 2);
        }
        g.setColour(Colours::white);
        g.drawRoundedRectangle((float) (mini.getX() + mini.getWidth() * viewStart / len), (float) mini.getY(),
                               (float) jmin((double) mini.getWidth(), mini.getWidth() * viewLen / len), (float) mini.getHeight(), 4.0f, 1.5f);

        Graphics::ScopedSaveState save(g);
        g.reduceClipRegion(wave.withTop(108));
        for (int b = (int) (viewStart / beat); b * (double) beat < viewStart + viewLen; ++b) {
            const float x = toX(b * beat);
            g.setColour(Colours::white.withAlpha(b % 4 == 0 ? 0.3f : 0.08f));
            g.drawVerticalLine((int) x, 110.0f, (float) wave.getBottom());
            if (b % 4 == 0) g.drawText(String(b / 4 + 1), (int) x + 3, 112, 40, 14, Justification::centredLeft);
        }
        const float thr = Decibels::decibelsToGain(p.val("sens"));
        const bool gate = p.val("gate") > 0.5f;
        for (int x = 0; x < wave.getWidth(); x += 3) {
            const int a = rawSample(wave.getX() + x), b = jmin(len, rawSample(wave.getX() + x + 3));
            float peak = 0;
            for (int i = a; i < b; i += jmax(1, (b - a) / 64)) peak = jmax(peak, std::abs(p.rec[(size_t) i]));
            const float h = jmax(1.0f, jmin(1.0f, peak) * 145.0f);
            Colour col(0xff8fa3c8);
            for (const auto& m : p.marks) if (a >= m.start && a < m.end) col = fxColours[m.type];
            g.setColour(gate && peak < thr ? col.withAlpha(0.2f) : col);
            g.fillRoundedRectangle((float) (wave.getX() + x), wave.getCentreY() - h, 2.0f, h * 2, 1.0f);
        }
        for (int i = 0; i < (int) p.marks.size(); ++i) {
            const auto& m = p.marks[(size_t) i];
            auto r = Rectangle<float>::leftTopRightBottom(toX(m.start), (float) wave.getY(), toX(m.end), (float) wave.getBottom());
            g.setColour(fxColours[m.type].withAlpha(i == sel ? 0.35f : 0.13f)); g.fillRoundedRectangle(r, 6.0f);
            g.setColour(i == sel ? Colours::white : fxColours[m.type]); g.drawRoundedRectangle(r, 6.0f, 1.5f);
            g.drawText(fxNames[m.type], r.reduced(4.0f).withHeight(14.0f), Justification::centredLeft);
        }
        g.setColour(Colours::white); g.drawVerticalLine((int) toX(p.playPos), 110.0f, (float) wave.getBottom());
    }

    void mouseWheelMove(const MouseEvent& e, const MouseWheelDetails& w) override {
        if (p.length == 0) return;
        if (e.mods.isShiftDown() || std::abs(w.deltaX) > std::abs(w.deltaY))
            viewStart -= (w.deltaX + w.deltaY) * viewLen * 0.4;
        else {
            const double at = rawSample(e.x), factor = w.deltaY > 0 ? 0.8 : 1.25;
            const double newLen = jlimit(p.sr * 0.25, p.length + p.beatLen() * 8.0, viewLen * factor);
            viewStart = at - (at - viewStart) * newLen / viewLen; viewLen = newLen;
        }
        viewStart = jlimit(0.0, (double) p.length, viewStart);
        repaint();
    }
    void mouseDown(const MouseEvent& e) override {
        grabKeyboardFocus(); drag = 0;
        if (mini.contains(e.getPosition()) && p.length > 0) { drag = 5; scrub(e.x); return; }
        if (! wave.contains(e.getPosition()) || p.capturing || p.length == 0) return;
        const int s = rawSample(e.x);
        sel = -1;
        for (int i = (int) p.marks.size(); --i >= 0;)
            if (s >= p.marks[(size_t) i].start && s <= p.marks[(size_t) i].end) { sel = i; break; }
        if (e.mods.isRightButtonDown()) { removeSelected(); return; }
        push();
        if (sel < 0) {
            anchor = toSample(e.x); p.marks.push_back({ anchor, anchor, selected });
            sel = (int) p.marks.size() - 1; drag = 1;
        } else {
            orig = p.marks[(size_t) sel]; anchor = s;
            drag = std::abs(e.x - toX(orig.start)) < 8 ? 2 : std::abs(e.x - toX(orig.end)) < 8 ? 3 : 4;
        }
    }
    void mouseDrag(const MouseEvent& e) override {
        if (drag == 5) { scrub(e.x); return; }
        if (drag == 0 || sel < 0) return;
        auto& m = p.marks[(size_t) sel];
        const int s = toSample(e.x);
        if (drag == 1) { m.start = jmin(anchor, s); m.end = jmax(anchor, s); }
        else if (drag == 2) m.start = jmin(s, m.end - 64);
        else if (drag == 3) m.end = jmax(s, m.start + 64);
        else {
            const int start = jmax(0, toSample(wave.getX() + (int) (e.getDistanceFromDragStartX() + toX(orig.start) - wave.getX())));
            m.start = start; m.end = start + orig.end - orig.start;
        }
    }
    void mouseUp(const MouseEvent&) override {
        if (drag == 0 || drag == 5) { drag = 0; return; }
        drag = 0;
        if (sel >= 0 && p.marks[(size_t) sel].end - p.marks[(size_t) sel].start < 64) { p.marks.erase(p.marks.begin() + sel); sel = -1; }
        commit();
    }
    bool keyPressed(const KeyPress& k) override {
        if (k != KeyPress::deleteKey && k != KeyPress::backspaceKey) return false;
        removeSelected(); return true;
    }
};

AudioProcessorEditor* Proc::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Proc(); }
