#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
#include <juce_gui_basics/juce_gui_basics.h>

namespace
{
constexpr int N = 13;
const char* const ids[N] = {
    "HPF_FREQ", "GATE_THRESH", "DEESS_FREQ", "DEESS_AMT",
    "COMP_THRESH", "COMP_RATIO", "EQ_LOW", "EQ_MID", "EQ_HIGH",
    "REV_MIX", "OUT_GAIN", "DELAY_DIV", "DELAY_MIX"
};
const char* const names[N] = {
    "Low Cut", "Gate", "De-ess Hz", "De-ess",
    "Comp Thr", "Ratio", "Warmth", "Presence", "Air",
    "Reverb", "Output", "Delay Time", "Delay Mix"
};
const float lo[N]   = { 20,  -80, 4000, 0,  -40, 1,  -12, -12, -12, 0,  -12, 0, 0 };
const float hi[N]   = { 300,  0, 10000, 100,  0, 10,  12,  12,  12, 100, 12, 4, 0.5f };
const float step[N] = { 1,  0.5f,   50, 1, 0.5f, 0.1f, 0.1f, 0.1f, 0.1f, 1, 0.1f, 1, 0.01f };

const char* const presetNames[4] = { "POP", "RAP", "POD", "LO-FI" };
const float presets[4][N] = {
    {  95, -50, 6800, 55, -18, 4.0f, -1.0f, 2.0f,  4.0f, 18, 1.5f, 1, 0.16f },
    { 110, -44, 6200, 65, -22, 6.0f,  1.5f, 3.5f,  3.0f, 12, 2.5f, 2, 0.20f },
    {  75, -48, 5800, 45, -16, 3.5f,  3.0f, 1.0f,  1.0f,  0, 2.0f, 0, 0.00f },
    { 280, -55, 5000, 40, -24, 7.0f, -8.0f, 6.0f, -9.0f, 28, 1.0f, 3, 0.28f }
};

juce::AudioProcessorValueTreeState::ParameterLayout makeLayout()
{
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    for (int i = 0; i < N; ++i)
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            ids[i], names[i],
            juce::NormalisableRange<float> (lo[i], hi[i], step[i]),
            presets[0][i]));
    return layout;
}
}

//==============================================================================
class LuckyProcessor : public juce::AudioProcessor
{
public:
    LuckyProcessor()
        : AudioProcessor (BusesProperties()
                              .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                              .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
          apvts (*this, nullptr, "STATE", makeLayout())
    {
        for (int i = 0; i < N; ++i)
            raw[i] = apvts.getRawParameterValue (ids[i]);
    }

    const juce::String getName() const override               { return "Lucky"; }
    bool acceptsMidi() const override                         { return false; }
    bool producesMidi() const override                        { return false; }
    double getTailLengthSeconds() const override              { return 6.0; }

    int getNumPrograms() override                             { return 4; }
    int getCurrentProgram() override                          { return currentProgram; }
    void setCurrentProgram (int index) override
    {
        if (index != currentProgram)
            applyPreset (index);
    }
    const juce::String getProgramName (int index) override
    {
        return presetNames[juce::jlimit (0, 3, index)];
    }
    void changeProgramName (int, const juce::String&) override {}

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override
    {
        const auto in  = layouts.getMainInputChannelSet();
        const auto out = layouts.getMainOutputChannelSet();
        const auto mono = juce::AudioChannelSet::mono();
        const auto st   = juce::AudioChannelSet::stereo();
        return (in == mono && (out == mono || out == st)) || (in == st && out == st);
    }

    void prepareToPlay (double sampleRate, int samplesPerBlock) override
    {
        sr = sampleRate;
        juce::dsp::ProcessSpec spec { sr, (juce::uint32) samplesPerBlock, 2 };

        for (auto* f : { &hpf, &lowShelf, &midPeak, &highShelf })
            f->prepare (spec);

        dLow.coefficients = juce::dsp::IIR::Coefficients<float>::makeLowPass (sr, 3600.0f);
        dLow.reset();

        gate.prepare (spec);
        gate.setRatio (4.0f);
        gate.setAttack (0.002f);
        gate.setRelease (0.12f);

        comp.prepare (spec);
        comp.setAttack (0.008f);
        comp.setRelease (0.085f);

        split.prepare (spec);

        for (auto* d : { &dl, &dr })
        {
            d->prepare (spec);
            d->setMaximumDelayInSamples ((int) (sr * 2.0) + 1);
            d->reset();
        }

        conv.loadImpulseResponse (makeIR(), sr,
                                  juce::dsp::Convolution::Stereo::yes,
                                  juce::dsp::Convolution::Trim::no,
                                  juce::dsp::Convolution::Normalise::no);
        conv.prepare (spec);

        wet.setSize (2, samplesPerBlock);
        verb.setSize (2, samplesPerBlock);

        env = 0.0f;
        delaySamples.reset (sr, 0.08);
        delaySamples.setCurrentAndTargetValue ((float) (sr * 0.375));
        outGain.reset (sr, 0.02);
    }

    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;

        const int n    = buffer.getNumSamples();
        const int ins  = getTotalNumInputChannels();
        const int outs = getTotalNumOutputChannels();

        float p[N];
        for (int i = 0; i < N; ++i)
            p[i] = raw[i]->load();

        wet.setSize (2, n, false, false, true);
        verb.setSize (2, n, false, false, true);

        for (int c = 0; c < 2; ++c)
            wet.copyFrom (c, 0, buffer, juce::jmin (c, ins - 1), 0, n);

        using Coeffs = juce::dsp::IIR::ArrayCoefficients<float>;
        auto dbToGain = [] (float db) { return juce::Decibels::decibelsToGain (db); };

        *hpf.state       = Coeffs::makeHighPass   (sr, p[0]);
        *lowShelf.state  = Coeffs::makeLowShelf   (sr, 200.0f, 0.707f, dbToGain (p[6]));
        *midPeak.state   = Coeffs::makePeakFilter (sr, 3000.0f, 1.2f,  dbToGain (p[7]));
        *highShelf.state = Coeffs::makeHighShelf  (sr, 10000.0f, 0.707f, dbToGain (p[8]));

        gate.setThreshold (p[1]);
        comp.setThreshold (p[4]);
        comp.setRatio (p[5]);
        split.setCutoffFrequency (p[2]);

        juce::dsp::AudioBlock<float> block (wet);
        juce::dsp::ProcessContextReplacing<float> ctx (block);

        hpf.process (ctx);
        gate.process (ctx);

        const float amt = p[3] / 100.0f;
        const float rel = std::exp (-1.0f / (0.06f * (float) sr));

        for (int i = 0; i < n; ++i)
        {
            float lows[2], highs[2];
            for (int c = 0; c < 2; ++c)
                split.processSample (c, wet.getSample (c, i), lows[c], highs[c]);

            env = juce::jmax (std::abs (highs[0]), std::abs (highs[1]), env * rel);
            const float over = juce::jmax (0.0f, juce::Decibels::gainToDecibels (env) + 30.0f);
            const float red  = dbToGain (-juce::jmin (12.0f, over) * amt);

            for (int c = 0; c < 2; ++c)
                wet.setSample (c, i, lows[c] + highs[c] * red);
        }

        comp.process (ctx);
        wet.applyGain (dbToGain (-p[4] * (1.0f - 1.0f / p[5]) * 0.5f));

        lowShelf.process (ctx);
        midPeak.process (ctx);
        highShelf.process (ctx);

        double bpm = 120.0;
        if (auto* ph = getPlayHead())
        {
            juce::AudioPlayHead::CurrentPositionInfo pos;
            if (ph->getCurrentPosition (pos) && pos.bpm > 0.0)
                bpm = pos.bpm;
        }

        const float mults[5] = { 1.0f, 0.75f, 0.5f, 1.0f / 3.0f, 0.25f };
        const int divIndex = juce::jlimit (0, 4, juce::roundToInt (p[11]));
        delaySamples.setTargetValue ((float) (juce::jmin (2.0, 60.0 / bpm * (double) mults[divIndex]) * sr));

        const float norm = 1.0f / std::tanh (1.45f);
        const float mix  = p[12];

        for (int i = 0; i < n; ++i)
        {
            float x[2];
            for (int c = 0; c < 2; ++c)
                x[c] = std::tanh (juce::jlimit (-1.0f, 1.0f, wet.getSample (c, i)) * 1.45f) * norm;

            const float d = delaySamples.getNextValue();
            const float l = dl.popSample (0, d);
            const float r = dr.popSample (0, d);

            dr.pushSample (0, dLow.processSample (l) * 0.32f);
            dl.pushSample (0, 0.5f * (x[0] + x[1]) + r * 0.32f);

            wet.setSample (0, i, x[0] * (1.0f - mix * 0.4f) + l * mix);
            wet.setSample (1, i, x[1] * (1.0f - mix * 0.4f) + r * mix);
        }

        const float rv = p[9] / 100.0f;
        for (int c = 0; c < 2; ++c)
            verb.copyFrom (c, 0, wet, c, 0, n);

        juce::dsp::AudioBlock<float> vb (verb);
        conv.process (juce::dsp::ProcessContextReplacing<float> (vb));

        for (int c = 0; c < 2; ++c)
        {
            wet.applyGain (c, 0, n, 1.0f - rv * 0.45f);
            wet.addFrom (c, 0, verb, c, 0, n, rv);
        }

        outGain.setTargetValue (dbToGain (p[10]));
        outGain.applyGain (wet, n);

        if (outs == 1)
        {
            buffer.copyFrom (0, 0, wet, 0, 0, n);
            buffer.addFrom  (0, 0, wet, 1, 0, n);
            buffer.applyGain (0.5f);
        }
        else
        {
            for (int c = 0; c < 2; ++c)
                buffer.copyFrom (c, 0, wet, c, 0, n);
        }
    }

    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    void getStateInformation (juce::MemoryBlock& destData) override
    {
        if (auto xml = apvts.copyState().createXml())
            copyXmlToBinary (*xml, destData);
    }

    void setStateInformation (const void* data, int sizeInBytes) override
    {
        if (auto xml = getXmlFromBinary (data, sizeInBytes))
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
    }

    void applyPreset (int index)
    {
        if (index < 0 || index > 3)
            return;
        currentProgram = index;
        for (int i = 0; i < N; ++i)
        {
            if (auto* param = apvts.getParameter (ids[i]))
            {
                param->beginChangeGesture();
                param->setValueNotifyingHost (param->convertTo0to1 (presets[index][i]));
                param->endChangeGesture();
            }
        }
    }

    juce::AudioProcessorValueTreeState apvts;

private:
    juce::AudioBuffer<float> makeIR() const
    {
        const int len = (int) (sr * 1.6);
        juce::AudioBuffer<float> ir (2, len);
        juce::Random rng (422);
        double power = 0.0;

        for (int c = 0; c < 2; ++c)
        {
            float lp = 0.0f;
            for (int i = 0; i < len; ++i)
            {
                lp += 0.45f * (rng.nextFloat() * 2.0f - 1.0f - lp);
                const float v = lp * std::pow (1.0f - (float) i / (float) len, 2.6f);
                ir.setSample (c, i, v);
                power += (double) v * (double) v;
            }
        }
        ir.applyGain ((float) (0.00125 / std::sqrt (power / (2.0 * len)) * 44100.0 / sr));
        return ir;
    }

    using Filter = juce::dsp::ProcessorDuplicator<juce::dsp::IIR::Filter<float>,
                                                  juce::dsp::IIR::Coefficients<float>>;

    std::atomic<float>* raw[N] {};
    double sr = 44100.0;
    int currentProgram = 0;
    float env = 0.0f;

    Filter hpf, lowShelf, midPeak, highShelf;
    juce::dsp::IIR::Filter<float> dLow;
    juce::dsp::NoiseGate<float> gate;
    juce::dsp::Compressor<float> comp;
    juce::dsp::LinkwitzRileyFilter<float> split;
    juce::dsp::DelayLine<float> dl, dr;
    juce::dsp::Convolution conv;
    juce::AudioBuffer<float> wet, verb;
    juce::SmoothedValue<float> delaySamples, outGain;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LuckyProcessor)
};

//==============================================================================
class LuckyLookAndFeel : public juce::LookAndFeel_V4
{
public:
    LuckyLookAndFeel()
    {
        setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xfffacc15));
        setColour (juce::Slider::rotarySliderOutlineColourId, juce::Colour (0xff334155));
        setColour (juce::Slider::thumbColourId, juce::Colour (0xfffef08a));
        setColour (juce::TextButton::buttonColourId, juce::Colour (0xff94a3b8));
        setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xfff59e0b));
        setColour (juce::TextButton::textColourOffId, juce::Colour (0xff0f172a));
        setColour (juce::TextButton::textColourOnId, juce::Colour (0xff0f172a));
        setColour (juce::ComboBox::backgroundColourId, juce::Colour (0xffcbd5e1));
        setColour (juce::ComboBox::textColourId, juce::Colour (0xff0f172a));
        setColour (juce::ComboBox::outlineColourId, juce::Colour (0xff94a3b8));
    }

    void drawRotarySlider (juce::Graphics& g, int x, int y, int width, int height,
                           float sliderPos, float rotaryStartAngle, float rotaryEndAngle,
                           juce::Slider& slider) override
    {
        auto bounds = juce::Rectangle<float> ((float) x, (float) y, (float) width, (float) height).reduced (4.0f);
        auto radius = juce::jmin (bounds.getWidth(), bounds.getHeight()) / 2.0f;
        auto centre = bounds.getCentre();
        auto angle = rotaryStartAngle + sliderPos * (rotaryEndAngle - rotaryStartAngle);

        // silver disk
        juce::ColourGradient grad (juce::Colour (0xfff8fafc), centre.x - radius, centre.y - radius,
                                   juce::Colour (0xff94a3b8), centre.x + radius, centre.y + radius, false);
        g.setGradientFill (grad);
        g.fillEllipse (centre.x - radius, centre.y - radius, radius * 2.0f, radius * 2.0f);
        g.setColour (juce::Colour (0xff64748b));
        g.drawEllipse (centre.x - radius, centre.y - radius, radius * 2.0f, radius * 2.0f, 1.2f);

        // arc
        juce::Path arc;
        arc.addCentredArc (centre.x, centre.y, radius * 0.78f, radius * 0.78f, 0.0f,
                           rotaryStartAngle, angle, true);
        g.setColour (juce::Colour (0xfffacc15));
        g.strokePath (arc, juce::PathStrokeType (3.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        // centre cap
        auto capR = radius * 0.28f;
        g.setColour (juce::Colour (0xff0f172a));
        g.fillEllipse (centre.x - capR, centre.y - capR, capR * 2.0f, capR * 2.0f);

        // pointer
        juce::Path pointer;
        auto ptrLen = radius * 0.55f;
        pointer.addRectangle (-1.2f, -ptrLen, 2.4f, ptrLen * 0.55f);
        g.setColour (juce::Colour (0xfffef08a));
        g.fillPath (pointer, juce::AffineTransform::rotation (angle).translated (centre.x, centre.y));
    }
};

//==============================================================================
class LuckyEditor : public juce::AudioProcessorEditor
{
public:
    explicit LuckyEditor (LuckyProcessor& p)
        : AudioProcessorEditor (p), proc (p)
    {
        setLookAndFeel (&laf);

        for (int i = 0; i < 11; ++i)
        {
            auto* s = knobs[i] = new juce::Slider (juce::Slider::RotaryHorizontalVerticalDrag,
                                                   juce::Slider::TextBoxBelow);
            s->setName (names[i]);
            s->setTextBoxStyle (juce::Slider::TextBoxBelow, false, 64, 14);
            s->setColour (juce::Slider::textBoxTextColourId, juce::Colours::white);
            s->setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
            addAndMakeVisible (s);
            attachments[i] = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (
                proc.apvts, ids[i], *s);

            auto* l = labels[i] = new juce::Label ({}, names[i]);
            l->setJustificationType (juce::Justification::centred);
            l->setColour (juce::Label::textColourId, juce::Colour (0xfffef3c7));
            l->setFont (juce::Font (10.0f, juce::Font::bold));
            addAndMakeVisible (l);
        }

        // delay mix as 12th knob area - index 12 in params, use separate
        delayMix.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
        delayMix.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 64, 14);
        delayMix.setColour (juce::Slider::textBoxTextColourId, juce::Colours::white);
        delayMix.setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        addAndMakeVisible (delayMix);
        delayMixAtt = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (
            proc.apvts, "DELAY_MIX", delayMix);
        delayMixLabel.setText ("Delay Mix", juce::dontSendNotification);
        delayMixLabel.setJustificationType (juce::Justification::centred);
        delayMixLabel.setColour (juce::Label::textColourId, juce::Colour (0xfffef3c7));
        delayMixLabel.setFont (juce::Font (10.0f, juce::Font::bold));
        addAndMakeVisible (delayMixLabel);

        delayBox.addItemList ({ "1/4", "1/8D", "1/8", "1/8T", "1/16" }, 1);
        delayBox.setSelectedItemIndex (1, juce::dontSendNotification);
        addAndMakeVisible (delayBox);
        delayBox.onChange = [this]
        {
            if (auto* param = proc.apvts.getParameter ("DELAY_DIV"))
            {
                const float v = (float) delayBox.getSelectedItemIndex();
                param->beginChangeGesture();
                param->setValueNotifyingHost (param->convertTo0to1 (v));
                param->endChangeGesture();
            }
        };

        for (int i = 0; i < 4; ++i)
        {
            auto* b = presetBtns[i] = new juce::TextButton (presetNames[i]);
            b->setClickingTogglesState (true);
            b->setRadioGroupId (1);
            addAndMakeVisible (b);
            b->onClick = [this, i]
            {
                proc.applyPreset (i);
            };
        }
        presetBtns[0]->setToggleState (true, juce::dontSendNotification);

        title.setText ("LUCKY", juce::dontSendNotification);
        title.setJustificationType (juce::Justification::centred);
        title.setColour (juce::Label::textColourId, juce::Colour (0xfffbbf24));
        title.setFont (juce::Font (32.0f, juce::Font::bold));
        addAndMakeVisible (title);

        subtitle.setText ("VOCAL CHAIN  ·  LUCKY PRESETS", juce::dontSendNotification);
        subtitle.setJustificationType (juce::Justification::centred);
        subtitle.setColour (juce::Label::textColourId, juce::Colour (0xfffde047));
        subtitle.setFont (juce::Font (12.0f, juce::Font::bold));
        addAndMakeVisible (subtitle);

        setSize (520, 480);
    }

    ~LuckyEditor() override
    {
        setLookAndFeel (nullptr);
        for (auto* s : knobs) delete s;
        for (auto* l : labels) delete l;
        for (auto* b : presetBtns) delete b;
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff0b0f17));
        auto r = getLocalBounds().toFloat().reduced (8.0f);
        juce::ColourGradient bg (juce::Colour (0xff0284c7), r.getCentreX(), r.getY(),
                                 juce::Colour (0xff0c1738), r.getCentreX(), r.getBottom(), false);
        g.setGradientFill (bg);
        g.fillRoundedRectangle (r, 8.0f);
        g.setColour (juce::Colour (0xffeab308));
        g.drawRoundedRectangle (r, 8.0f, 2.0f);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (16);
        title.setBounds (r.removeFromTop (36));
        subtitle.setBounds (r.removeFromTop (20));
        r.removeFromTop (8);

        auto presetRow = r.removeFromTop (36);
        auto delayArea = presetRow.removeFromLeft (90);
        delayBox.setBounds (delayArea.reduced (2));
        for (int i = 0; i < 4; ++i)
            presetBtns[i]->setBounds (presetRow.removeFromLeft (presetRow.getWidth() / (4 - i)).reduced (3, 2));

        r.removeFromTop (10);

        // 2 rows of 5 knobs + output + delay mix
        const int cols = 5;
        auto grid = r.removeFromTop (280);
        int cellW = grid.getWidth() / cols;
        int cellH = grid.getHeight() / 2;

        for (int i = 0; i < 10; ++i)
        {
            int row = i / cols, col = i % cols;
            auto cell = juce::Rectangle<int> (grid.getX() + col * cellW, grid.getY() + row * cellH, cellW, cellH);
            labels[i]->setBounds (cell.removeFromBottom (16));
            knobs[i]->setBounds (cell.reduced (4));
        }

        auto bottom = r;
        int half = bottom.getWidth() / 2;
        auto left = bottom.removeFromLeft (half);
        labels[10]->setBounds (left.removeFromBottom (16)); // Output
        knobs[10]->setBounds (left.reduced (8));
        delayMixLabel.setBounds (bottom.removeFromBottom (16));
        delayMix.setBounds (bottom.reduced (8));
    }

private:
    LuckyProcessor& proc;
    LuckyLookAndFeel laf;

    juce::Label title, subtitle;
    juce::Slider* knobs[11] {};
    juce::Label* labels[11] {};
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachments[11];

    juce::Slider delayMix;
    juce::Label delayMixLabel;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> delayMixAtt;

    juce::ComboBox delayBox;
    juce::TextButton* presetBtns[4] {};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LuckyEditor)
};

juce::AudioProcessorEditor* LuckyProcessor::createEditor()
{
    return new LuckyEditor (*this);
}

//==============================================================================
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new LuckyProcessor();
}
