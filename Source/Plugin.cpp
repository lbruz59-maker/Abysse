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
    for (int j=0;j<2;++j) {
        auto prefix=String("mod")+String(j);
        l.add(std::make_unique<AudioParameterChoice>(ParameterID{prefix+"Dest",1},"Destination "+String(j+1),StringArray{"Off","Cutoff","Position A","Position B","Volume","Drive","Pitch","Resonance","Pan"},0));
        l.add(std::make_unique<AudioParameterFloat>(ParameterID{prefix+"Rate",1},"Rate "+String(j+1),NormalisableRange<float>(.05f,20.f,.01f),2.f));
        l.add(std::make_unique<AudioParameterFloat>(ParameterID{prefix+"Depth",1},"Depth "+String(j+1),NormalisableRange<float>(-1.f,1.f,.01f),.5f));
        for(int i=0;i<16;++i) l.add(std::make_unique<AudioParameterFloat>(ParameterID{prefix+"P"+String(i),1},"Point "+String(j+1)+"."+String(i+1),NormalisableRange<float>(0.f,1.f,.001f),.5f+.45f*std::sin(MathConstants<float>::twoPi*i/15.f)));
    }
    add("dist","Distortion",0,1,0,.01f); add("delay","Delay",0,1,0,.01f);
    add("feedback","Feedback",0,.85f,.3f,.01f); add("verb","Reverb",0,1,0,.01f);
    add("chorus","Chorus",0,1,0,.01f);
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
    float ph[5] {}, modPhase[2]{};
    AudioBuffer<float> delayBuf;
    int delayWrite=0;
    dsp::Chorus<float> chorusFx;
    Reverb reverbFx;
    int program=0;
    static StringArray presets(){return {"Init","Deep Sub","Acid 303","Reese","Dubstep Growl","Techno Pulse","FM Style","Dark Drone","Neuro Bass","House Pluck","Wide Bass","808 Drop","Liquid Bass","Industrial","Wobble","Analog Warm"};}
    void setParam(const String& id,float val){if(auto* q=apvts.getParameter(id)){q->beginChangeGesture();q->setValueNotifyingHost(q->convertTo0to1(val));q->endChangeGesture();}}
    float curve(int j,float phase) const {
        float x=jlimit(0.f,1.f,phase)*15.f; int i=jmin(14,(int)x);
        auto pre=String("mod")+String(j)+"P";
        float a=apvts.getRawParameterValue(pre+String(i))->load(), b=apvts.getRawParameterValue(pre+String(i+1))->load();
        return a+(b-a)*(x-i);
    }

    Abysse() : AudioProcessor (BusesProperties().withOutput ("Out", AudioChannelSet::stereo(), true)) {}
    float v (const char* id) const { return apvts.getRawParameterValue (id)->load(); }

    void prepareToPlay (double rate, int block) override {
        sr = rate; count = 0;
        delayBuf.setSize(2,(int)(sr*2)+1); delayBuf.clear(); delayWrite=0;
        chorusFx.prepare({sr,(uint32)block,2}); chorusFx.reset(); chorusFx.setRate(.35f); chorusFx.setDepth(.35f); chorusFx.setCentreDelay(12.f);
        reverbFx.setSampleRate(sr); reverbFx.reset();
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
        float points[2][16], rates[2], depths[2]; int dest[2];
        for(int j=0;j<2;++j){auto pre=String("mod")+String(j);rates[j]=apvts.getRawParameterValue(pre+"Rate")->load();depths[j]=apvts.getRawParameterValue(pre+"Depth")->load();dest[j]=(int)apvts.getRawParameterValue(pre+"Dest")->load();for(int i=0;i<16;++i)points[j][i]=apvts.getRawParameterValue(pre+"P"+String(i))->load();}
        auto it = midi.begin();
        for (int s = 0; s < buf.getNumSamples(); ++s) {
            while (it != midi.end() && (*it).samplePosition <= s) { handle ((*it).getMessage()); ++it; }
            float wob = std::sin (MathConstants<float>::twoPi * lfo);
            lfo += lfoHz / (float) sr; lfo -= std::floor (lfo);
            float mods[9]{};
            for(int j=0;j<2;++j){float z=modPhase[j]*15.f;int k=jmin(14,(int)z);mods[dest[j]]+=(2.f*(points[j][k]+(points[j][k+1]-points[j][k])*(z-k))-1.f)*depths[j];modPhase[j]+=rates[j]/(float)sr;modPhase[j]-=std::floor(modPhase[j]);}
            if (! amp.isActive()) continue;
            note += (target - note) * glide;
            float n = note + bend + 12.f*mods[6], pa = aPos + lp * .5f * wob + mods[2]*.5f, x = 0;
            const float spread[] { -1, 0, 1 };
            for (int u = 0; u < 3; ++u) x += osc (ph[u], n + oct + spread[u] * det, pa) * aL * .4f;
            x += osc (ph[3], n + semi, bPos + mods[3]*.5f) * bL;
            x += osc (ph[4], n - 12, 0) * subL;
            x += (rng.nextFloat() * 2 - 1) * nz * .4f;
            float e = fenv.getNextSample();
            float fc = jlimit (20.0f, (float) sr * .45f, cut * std::pow (2.0f, env * e + lc * wob + 4.f*mods[1]));
            f1.setCutoffFrequency (fc); f2.setCutoffFrequency (fc);
            f1.setResonance(jlimit(.707f,6.f,v("res")+mods[7]*2.f)); f2.setResonance(jlimit(.707f,6.f,v("res")+mods[7]*2.f));
            x = f2.processSample (0, f1.processSample (0, x));
            float dr=jlimit(1.f,15.f,drive+mods[5]*5.f+v("dist")*10.f); x=std::tanh(x*dr)/std::tanh(dr);
            x *= amp.getNextSample() * (.4f + .6f * vel) * gain;
            x*=jlimit(0.f,2.f,1.f+mods[4]); float pan=jlimit(-1.f,1.f,mods[8]); buf.setSample(0,s,x*std::sqrt(1.f-pan));buf.setSample(1,s,x*std::sqrt(1.f+pan));
        }
        chorusFx.setMix(v("chorus")*.65f); dsp::AudioBlock<float> block(buf); dsp::ProcessContextReplacing<float> ctx(block); chorusFx.process(ctx);
        int len=delayBuf.getNumSamples(); if(len>0){int dt=jlimit(1,len-1,(int)(sr*.375));float mix=v("delay"),fb=v("feedback");for(int i=0;i<buf.getNumSamples();++i){int rd=(delayWrite+len-dt)%len;for(int c=0;c<2;++c){float dry=buf.getSample(c,i),wet=delayBuf.getSample(c,rd);delayBuf.setSample(c,delayWrite,dry+wet*fb);buf.setSample(c,i,dry+wet*mix);}delayWrite=(delayWrite+1)%len;}}
        Reverb::Parameters rp;rp.roomSize=.65f;rp.damping=.5f;rp.wetLevel=v("verb")*.45f;rp.dryLevel=1.f;reverbFx.setParameters(rp);reverbFx.processStereo(buf.getWritePointer(0),buf.getWritePointer(1),buf.getNumSamples());
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Abysse"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 3; }
    int getNumPrograms() override { return presets().size(); }
    int getCurrentProgram() override { return program; }
    void setCurrentProgram (int i) override {
        program=jlimit(0,presets().size()-1,i);
        for(auto* q:getParameters()) q->setValueNotifyingHost(q->getDefaultValue());
        if(!program)return;
        const float cuts[]={350,85,650,450,900,300,1200,180,750,500,700,110,400,1600,500,260};
        setParam("cut",cuts[program]);setParam("aPos",program==1||program==11?0.f:.33f+.1f*(program%7));setParam("sub",program==1||program==11?.95f:.35f+.08f*(program%5));setParam("res",program==2?5.f:1.f+.25f*(program%6));setParam("detune",program==3||program==10?32.f:5.f+program);setParam("drive",1.f+program%5);setParam("bLvl",program==1?0.f:.25f);setParam("dec",program==9?.12f:.35f);setParam("sus",program==9?.15f:.8f);setParam("chorus",program==3||program==10?.65f:0.f);setParam("dist",program==4||program==8||program==13?.65f:0.f);setParam("verb",program==7?.35f:0.f);
        if(program==4||program==5||program==8||program==14){setParam("mod0Dest",1);setParam("mod0Depth",.8f);setParam("mod0Rate",program==14?4.f:2.f+program%4);}
    }
    const String getProgramName (int i) override { return presets()[i]; }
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

struct CurveEditor : Component {
    Abysse& p; int j;
    CurveEditor(Abysse& a,int n):p(a),j(n){}
    void paint(Graphics& g) override {g.fillAll(ink);g.setColour(panel);for(int i=1;i<8;++i)g.drawVerticalLine(getWidth()*i/8,0.f,(float)getHeight());for(int i=1;i<4;++i)g.drawHorizontalLine(getHeight()*i/4,0.f,(float)getWidth());Path path;for(int i=0;i<16;++i){float x=i*(getWidth()-1)/15.f,y=(1-p.curve(j,i/15.f))*(getHeight()-1);if(i==0)path.startNewSubPath(x,y);else path.lineTo(x,y);}g.setColour(aqua);g.strokePath(path,PathStrokeType(2.f));for(int i=0;i<16;++i)g.fillEllipse(i*(getWidth()-1)/15.f-2,(1-p.curve(j,i/15.f))*(getHeight()-1)-2,4,4);}
    void mouseDown(const MouseEvent& e) override {mouseDrag(e);}
    void mouseDrag(const MouseEvent& e) override {int i=jlimit(0,15,roundToInt(e.position.x*15/getWidth()));p.setParam(String("mod")+String(j)+"P"+String(i),jlimit(0.f,1.f,1.f-e.position.y/getHeight()));repaint();}
};
struct Editor : AudioProcessorEditor, Timer {
    Abysse& p;
    Look look;
    OwnedArray<Knob> knobs;
    ComboBox sync;
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> syncAtt;
    MidiKeyboardComponent kb;
    ComboBox preset, destinations[2];
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> destAtt[2];
    std::unique_ptr<CurveEditor> curves[2];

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
        addAndMakeVisible (kb); kb.setBounds (10, 740, 880, 66);
        kb.setLowestVisibleKey (24); kb.setKeyWidth (880.0f / 36);
        preset.addItemList(Abysse::presets(),1);preset.setSelectedId(p.getCurrentProgram()+1,dontSendNotification);preset.onChange=[this]{p.setCurrentProgram(preset.getSelectedId()-1);};addAndMakeVisible(preset);preset.setBounds(240,8,300,30);
        for(int j=0;j<2;++j){int x=20+j*440;auto pre=String("mod")+String(j);curves[j]=std::make_unique<CurveEditor>(p,j);addAndMakeVisible(*curves[j]);curves[j]->setBounds(x,510,280,100);destinations[j].addItemList(p.apvts.getParameter(pre+"Dest")->getAllValueStrings(),1);destAtt[j]=std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment>(p.apvts,pre+"Dest",destinations[j]);addAndMakeVisible(destinations[j]);destinations[j].setBounds(x,615,280,25);knob((pre+"Rate").toRawUTF8(),x+285,520,aqua);knob((pre+"Depth").toRawUTF8(),x+350,520,aqua);}
        const char* fx[]={"dist","chorus","delay","feedback","verb"};for(int i=0;i<5;++i)knob(fx[i],200+i*100,650,amber);
        setSize (900, 816);
        startTimerHz (30);
    }
    ~Editor() override { setLookAndFeel (nullptr); }
    void timerCallback() override { repaint(); for(auto& c:curves)if(c)c->repaint(); }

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
        box(g,{10,480,432,165},"LFO 1 - courbe editable");box(g,{450,480,440,165},"LFO 2 - courbe editable");box(g,{10,648,880,88},"FX");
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
