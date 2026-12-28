#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <vector>
using namespace juce;
constexpr int N = 2048, MIPS = 11;

// Tables à bande limitée : sinus, triangle, scie, carré
struct Tables {
    std::vector<float> d = std::vector<float> (4 * MIPS * N, 0.0f);
    Tables() {
        std::vector<float> s (N);
        for (int i = 0; i < N; ++i) s[(size_t) i] = std::sin (MathConstants<float>::twoPi * i / N);
        for (int w = 0; w < 4; ++w)
            for (int m = 0; m < MIPS; ++m)
                for (int h = 1; h <= (1024 >> m) && h < N / 2; ++h) {
                    float a = 0.0f;
                    if (w == 0) a = h == 1 ? 1.0f : 0.0f;
                    if (w == 1 && (h & 1)) a = 0.81f / (float) (h * h) * ((h & 2) ? -1.0f : 1.0f);
                    if (w == 2) a = 0.6f / h;
                    if (w == 3 && (h & 1)) a = 1.0f / h;
                    if (a != 0.0f)
                        for (int i = 0; i < N; ++i) d[(size_t) ((w * MIPS + m) * N + i)] += a * s[(size_t) ((h * i) & (N - 1))];
                }
    }
    // phase dans [0,1), pos dans [0,1] : morphing entre les 4 formes
    float read (float phase, float pos, int m) const {
        float x = jlimit (0.0f, 1.0f, pos) * 3.0f, p = phase * N;
        int w = jmin (2, (int) x), i = (int) p & (N - 1), j = (i + 1) & (N - 1);
        float f = p - std::floor (p), t = x - w;
        const float* a = &d[(size_t) ((w * MIPS + m) * N)];
        const float* b = a + MIPS * N;
        float va = a[i] + f * (a[j] - a[i]), vb = b[i] + f * (b[j] - b[i]);
        return va + t * (vb - va);
    }
};

static AudioProcessorValueTreeState::ParameterLayout layout() {
    AudioProcessorValueTreeState::ParameterLayout l;
    auto add = [&] (const char* id, const char* name, float lo, float hi, float def, float step, float centre = 0) {
        NormalisableRange<float> r (lo, hi, step);
        if (centre > 0) r.setSkewForCentre (centre);
        l.add (std::make_unique<AudioParameterFloat> (ParameterID { id, 1 }, name, r, def));
    };
    add ("aPos", "Position A", 0, 1, .66f, .01f);    add ("aOct", "Octave A", -2, 1, 0, 1);
    add ("aLvl", "Niveau A", 0, 1, .7f, .01f);       add ("detune", "Detune A", 0, 50, 8, .1f);
    add ("bPos", "Position B", 0, 1, 1, .01f);       add ("bSemi", "Demi-tons B", -24, 24, 0, 1);
    add ("bLvl", "Niveau B", 0, 1, .3f, .01f);       add ("sub", "Sub", 0, 1, .5f, .01f);
    add ("noise", "Bruit", 0, 1, 0, .01f);           add ("glide", "Glide", .001f, 1, .04f, .001f, .1f);
    add ("vol", "Volume", -36, 6, -9, .1f);          add ("cut", "Cutoff", 30, 18000, 350, 1, 600);
    add ("res", "Résonance", .707f, 6, 1.2f, .01f);  add ("env", "Env filtre", 0, 6, 3, .01f);
    add ("fdec", "Decay filtre", .01f, 2, .25f, .001f, .3f);
    add ("drive", "Drive", 1, 10, 2, .1f);           add ("att", "Attaque", .001f, 2, .003f, .001f, .1f);
    add ("dec", "Decay", .01f, 3, .3f, .001f, .4f);  add ("sus", "Sustain", 0, 1, .8f, .01f);
    add ("rel", "Release", .005f, 3, .08f, .001f, .3f);
    add ("lfoRate", "Vitesse", .05f, 20, 2, .01f, 3);
    add ("lfoCut", "LFO filtre", 0, 4, 0, .01f);     add ("lfoPos", "LFO table", 0, 1, 0, .01f);
    l.add (std::make_unique<AudioParameterChoice> (ParameterID { "sync", 1 }, "Sync LFO",
        StringArray { "Libre", "1/1", "1/2", "1/4", "1/8", "1/16", "1/8 triolet" }, 0));
    return l;
}

struct Abysse : AudioProcessor {
    AudioProcessorValueTreeState apvts { *this, nullptr, "state", layout() };
    MidiKeyboardState keys;
    Tables tables;
    ADSR amp, fenv;
    dsp::StateVariableTPTFilter<float> f1, f2;
    Random rng;
    std::array<int, 128> held {};
    int count = 0;
    double sr = 44100;
    float note = 36, target = 36, vel = 1, bend = 0, lfo = 0;
    float ph[5] {};

    Abysse() : AudioProcessor (BusesProperties().withOutput ("Out", AudioChannelSet::stereo(), true)) {}
    float v (const char* id) const { return apvts.getRawParameterValue (id)->load(); }

    void prepareToPlay (double rate, int block) override {
        sr = rate; count = 0;
        amp.setSampleRate (sr); fenv.setSampleRate (sr); amp.reset(); fenv.reset();
        for (auto* f : { &f1, &f2 }) { f->prepare ({ sr, (uint32) block, 1 }); f->reset(); }
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& b) const override { return b.getMainOutputChannelSet() == AudioChannelSet::stereo(); }

    void release (int n) {
        int k = 0;
        for (int i = 0; i < count; ++i) if (held[(size_t) i] != n) held[(size_t) k++] = held[(size_t) i];
        count = k;
    }
    void handle (const MidiMessage& m) {
        if (m.isNoteOn()) {
            release (m.getNoteNumber());
            bool legato = count > 0;
            held[(size_t) count++] = m.getNoteNumber();
            target = (float) m.getNoteNumber();
            if (! legato) {
                if (! amp.isActive()) note = target;
                vel = m.getFloatVelocity(); amp.noteOn(); fenv.noteOn();
            }
        } else if (m.isNoteOff()) {
            release (m.getNoteNumber());
            if (count > 0) target = (float) held[(size_t) count - 1];
            else { amp.noteOff(); fenv.noteOff(); }
        } else if (m.isAllNotesOff() || m.isAllSoundOff()) {
            count = 0; amp.noteOff(); fenv.noteOff();
        } else if (m.isPitchWheel()) bend = (m.getPitchWheelValue() - 8192) / 4096.0f;
    }

    void processBlock (AudioBuffer<float>& buf, MidiBuffer& midi) override {
        ScopedNoDenormals noDenormals;
        buf.clear();
        keys.processNextMidiBuffer (midi, 0, buf.getNumSamples(), true);
        amp.setParameters ({ v ("att"), v ("dec"), v ("sus"), v ("rel") });
        fenv.setParameters ({ .002f, v ("fdec"), 0.0f, v ("fdec") });
        double bpm = 120;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition()) bpm = pos->getBpm().orFallback (120.0);
        const float beats[] { 0, 4, 2, 1, .5f, .25f, 1.0f / 3 };
        int sync = (int) v ("sync");
        float lfoHz = sync == 0 ? v ("lfoRate") : (float) (bpm / 60.0) / beats[sync];
        float aPos = v ("aPos"), bPos = v ("bPos"), oct = v ("aOct") * 12, semi = v ("bSemi"), det = v ("detune") / 100;
        float aL = v ("aLvl"), bL = v ("bLvl"), subL = v ("sub"), nz = v ("noise"), cut = v ("cut"), env = v ("env");
        float lc = v ("lfoCut"), lp = v ("lfoPos"), drive = v ("drive"), gain = Decibels::decibelsToGain (v ("vol"));
        float glide = 1.0f - std::exp (-1.0f / (v ("glide") * (float) sr));
        f1.setResonance (v ("res")); f2.setResonance (v ("res"));

        auto osc = [&] (float& p, float n, float pos) {
            float hz = 440.0f * std::pow (2.0f, (n - 69) / 12), inc = jmin (.49f, hz / (float) sr);
            int m = 0;
            while (m < MIPS - 1 && (1024 >> m) * inc > .5f) ++m;
            float out = tables.read (p, pos, m);
            p += inc; p -= std::floor (p);
            return out;
        };
        auto it = midi.begin();
        for (int s = 0; s < buf.getNumSamples(); ++s) {
            while (it != midi.end() && (*it).samplePosition <= s) { handle ((*it).getMessage()); ++it; }
            float wob = std::sin (MathConstants<float>::twoPi * lfo);
            lfo += lfoHz / (float) sr; lfo -= std::floor (lfo);
            if (! amp.isActive()) continue;
            note += (target - note) * glide;
            float n = note + bend, pa = aPos + lp * .5f * wob, x = 0;
            const float spread[] { -1, 0, 1 };
            for (int u = 0; u < 3; ++u) x += osc (ph[u], n + oct + spread[u] * det, pa) * aL * .4f;
            x += osc (ph[3], n + semi, bPos) * bL;
            x += osc (ph[4], n - 12, 0) * subL;
            x += (rng.nextFloat() * 2 - 1) * nz * .4f;
            float e = fenv.getNextSample();
            float fc = jlimit (20.0f, (float) sr * .45f, cut * std::pow (2.0f, env * e + lc * wob));
            f1.setCutoffFrequency (fc); f2.setCutoffFrequency (fc);
            x = f2.processSample (0, f1.processSample (0, x));
            x = std::tanh (x * drive) / std::tanh (drive);
            x *= amp.getNextSample() * (.4f + .6f * vel) * gain;
            buf.setSample (0, s, x); buf.setSample (1, s, x);
        }
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Abysse"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 3; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}
    void getStateInformation (MemoryBlock& m) override { if (auto x = apvts.copyState().createXml()) copyXmlToBinary (*x, m); }
    void setStateInformation (const void* d, int size) override {
        if (auto x = getXmlFromBinary (d, size)) apvts.replaceState (ValueTree::fromXml (*x));
    }
};

const Colour ink (0xff10202b), panel (0xff1a3040), text (0xffdce9ee), amber (0xffffb257), aqua (0xff5fd4c4);

struct Look : LookAndFeel_V4 {
    Look() {
        setColour (Slider::textBoxTextColourId, text);
        setColour (Slider::textBoxOutlineColourId, Colours::transparentBlack);
        setColour (ComboBox::backgroundColourId, ink);
        setColour (PopupMenu::backgroundColourId, panel);
    }
    void drawRotarySlider (Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider& s) override {
        auto c = Rectangle<int> (x, y, w, h).toFloat().getCentre();
        float r = jmin (w, h) * .5f - 3, a = a0 + pos * (a1 - a0);
        Path back, val;
        back.addCentredArc (c.x, c.y, r, r, 0, a0, a1, true);
        val.addCentredArc (c.x, c.y, r, r, 0, a0, a, true);
        g.setColour (ink); g.strokePath (back, PathStrokeType (4));
        g.setColour (s.findColour (Slider::rotarySliderFillColourId)); g.strokePath (val, PathStrokeType (4));
        g.setColour (text); g.drawLine ({ c, c.getPointOnCircumference (r - 5, a) }, 2.5f);
    }
};

struct Knob : Component {
    Slider s { Slider::RotaryHorizontalVerticalDrag, Slider::TextBoxBelow };
    Label name;
    AudioProcessorValueTreeState::SliderAttachment att;
    Knob (Abysse& p, const char* id, Colour c) : att (p.apvts, id, s) {
        s.setColour (Slider::rotarySliderFillColourId, c);
        s.setTextBoxStyle (Slider::TextBoxBelow, false, 60, 14);
        name.setText (p.apvts.getParameter (id)->getName (20), dontSendNotification);
        name.setJustificationType (Justification::centred);
        name.setColour (Label::textColourId, text);
        name.setFont (FontOptions (12.0f));
        addAndMakeVisible (s); addAndMakeVisible (name);
    }
    void resized() override { auto r = getLocalBounds(); name.setBounds (r.removeFromTop (14)); s.setBounds (r); }
};

struct Editor : AudioProcessorEditor, Timer {
    Abysse& p;
    Look look;
    OwnedArray<Knob> knobs;
    ComboBox sync;
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> syncAtt;
    MidiKeyboardComponent kb;

    void knob (const char* id, int x, int y, Colour c) {
        auto* k = knobs.add (new Knob (p, id, c));
        addAndMakeVisible (k); k->setBounds (x, y, 64, 80);
    }
    Editor (Abysse& a) : AudioProcessorEditor (a), p (a), kb (a.keys, MidiKeyboardComponent::horizontalKeyboard) {
        setLookAndFeel (&look);
        const char* ids[] { "aPos", "aOct", "aLvl", "detune", "bPos", "bSemi", "bLvl" };
        for (int i = 0; i < 4; ++i) knob (ids[i], 30 + i * 76, 176, amber);
        for (int i = 0; i < 3; ++i) knob (ids[4 + i], 408 + i * 76, 176, aqua);
        knob ("sub", 712, 80, text); knob ("noise", 800, 80, text);
        knob ("glide", 712, 176, text); knob ("vol", 800, 176, text);
        const char* fl[] { "cut", "res", "env", "fdec", "drive" };
        for (int i = 0; i < 5; ++i) knob (fl[i], 15 + i * 64, 386, amber);
        const char* en[] { "att", "dec", "sus", "rel" };
        for (int i = 0; i < 4; ++i) knob (en[i], 370 + i * 76, 386, aqua);
        knob ("lfoRate", 695, 300, text); knob ("lfoCut", 759, 300, text); knob ("lfoPos", 823, 300, text);
        sync.addItemList (p.apvts.getParameter ("sync")->getAllValueStrings(), 1);
        syncAtt = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment> (p.apvts, "sync", sync);
        addAndMakeVisible (sync); sync.setBounds (730, 400, 120, 26);
        addAndMakeVisible (kb); kb.setBounds (10, 484, 880, 66);
        kb.setLowestVisibleKey (24); kb.setKeyWidth (880.0f / 36);
        setSize (900, 560);
        startTimerHz (30);
    }
    ~Editor() override { setLookAndFeel (nullptr); }
    void timerCallback() override { repaint(); }

    void box (Graphics& g, Rectangle<int> r, const String& title) {
        g.setColour (panel); g.fillRoundedRectangle (r.toFloat(), 8);
        g.setColour (text); g.setFont (FontOptions (15.0f, Font::bold));
        g.drawText (title, r.reduced (10, 6), Justification::topLeft);
    }
    // Pile de formes d'onde en profondeur, la position courante est surlignée
    void table (Graphics& g, Rectangle<float> r, float pos, Colour c) {
        g.setColour (ink); g.fillRoundedRectangle (r, 5);
        auto draw = [&] (float t, Colour col, float thick) {
            Path path;
            float x0 = r.getX() + 12 + t * 50, y0 = r.getBottom() - 26 - t * 46;
            for (int i = 0; i <= 160; ++i) {
                float y = y0 - p.tables.read ((i % 160) / 160.0f, t, 3) * 20;
                if (i == 0) path.startNewSubPath (x0, y);
                else path.lineTo (x0 + i * (r.getWidth() - 74) / 160, y);
            }
            g.setColour (col); g.strokePath (path, PathStrokeType (thick));
        };
        for (int i = 12; i >= 0; --i) draw (i / 12.0f, c.withAlpha (.18f), 1);
        draw (pos, c, 2.2f);
    }
    void paint (Graphics& g) override {
        g.fillAll (ink);
        g.setColour (amber); g.setFont (FontOptions (24.0f, Font::bold));
        g.drawText ("Abysse", 14, 6, 200, 34, Justification::centredLeft);
        box (g, { 10, 46, 368, 218 }, "Oscillateur A");
        box (g, { 386, 46, 296, 218 }, "Oscillateur B");
        box (g, { 690, 46, 200, 218 }, "Sub et sortie");
        box (g, { 10, 272, 336, 204 }, "Filtre 24 dB");
        box (g, { 354, 272, 328, 204 }, "Enveloppe");
        box (g, { 690, 272, 200, 204 }, "LFO");
        table (g, { 20, 72, 348, 100 }, p.v ("aPos"), amber);
        table (g, { 396, 72, 276, 100 }, p.v ("bPos"), aqua);

        Rectangle<float> f (20, 298, 316, 82), e (364, 298, 308, 82);
        g.setColour (ink); g.fillRoundedRectangle (f, 5); g.fillRoundedRectangle (e, 5);
        Path curve;
        for (int i = 0; i <= (int) f.getWidth(); ++i) {
            float hz = 20 * std::pow (1000.0f, i / f.getWidth()), r = hz / p.v ("cut"), q = p.v ("res");
            float db = -20 * std::log10 ((1 - r * r) * (1 - r * r) + r * r / (q * q) + 1e-9f);
            float y = jlimit (f.getY() + 2, f.getBottom() - 2, f.getCentreY() - db);
            if (i == 0) curve.startNewSubPath (f.getX(), y); else curve.lineTo (f.getX() + i, y);
        }
        g.setColour (amber); g.strokePath (curve, PathStrokeType (2));

        float a = p.v ("att"), d = p.v ("dec"), s = p.v ("sus"), rl = p.v ("rel");
        float k = (e.getWidth() - 16) / (a + d + rl + .5f), bottom = e.getBottom() - 6, top = e.getY() + 6;
        float ys = bottom - s * (bottom - top), x = e.getX() + 8;
        Path adsr;
        adsr.startNewSubPath (x, bottom);
        adsr.lineTo (x += a * k, top); adsr.lineTo (x += d * k, ys);
        adsr.lineTo (x += .5f * k, ys); adsr.lineTo (x + rl * k, bottom);
        g.setColour (aqua); g.strokePath (adsr, PathStrokeType (2));
    }
};
AudioProcessorEditor* Abysse::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Abysse(); }
