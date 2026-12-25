#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include <algorithm>
#include <cmath>
#include <vector>

struct Sample { juce::AudioBuffer<float> audio; double rate = 44100; float hz = 0, x = 0, y = 0; };
struct Library : juce::ReferenceCountedObject {
    using Ptr = juce::ReferenceCountedObjectPtr<Library>;
    std::vector<Sample> samples;
};

// YIN pitch estimate for one window; returns 0 if unpitched.
inline float yin (const float* s, double rate)
{
    const int W = 2048, lo = int (rate / 1000), hi = int (rate / 40);
    std::vector<float> d ((size_t) hi + 1, 1.0f);
    double sum = 0;
    for (int t = 1; t <= hi; ++t) {
        float e = 0;
        for (int i = 0; i < W; ++i) { float v = s[i] - s[i + t]; e += v * v; }
        sum += e;
        d[(size_t) t] = sum > 0 ? float (e * t / sum) : 1.0f;
    }
    for (int t = lo; t < hi; ++t)
        if (d[(size_t) t] < 0.15f) {
            while (t + 1 < hi && d[(size_t) t + 1] < d[(size_t) t]) ++t;
            float a = d[(size_t) t - 1], b = d[(size_t) t], c = d[(size_t) t + 1];
            float den = a - 2 * b + c;
            float shift = std::abs (den) > 1e-9f ? 0.5f * (a - c) / den : 0.0f;
            return float (rate / (t + shift));
        }
    return 0;
}

// Loads one file; rejects silence, noise, drums and other unpitched material.
inline bool analyse (juce::AudioFormatManager& fm, const juce::File& f, Sample& out)
{
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (f));
    if (r == nullptr || r->sampleRate <= 0) return false;
    const int n = (int) juce::jmin (r->lengthInSamples, (juce::int64) (r->sampleRate * 10));
    const int need = 2048 + int (r->sampleRate / 40) + 1;
    if (n < need) return false;
    out.rate = r->sampleRate;
    out.audio.setSize (juce::jmin (2, (int) r->numChannels), n);
    r->read (&out.audio, 0, n, 0, true, true);
    const float peak = out.audio.getMagnitude (0, n);
    if (peak < 0.001f) return false;
    out.audio.applyGain (1.0f / peak);

    const float* s = out.audio.getReadPointer (0);
    std::vector<float> pitches;
    for (int w = 0; w < 7; ++w)
        if (float hz = yin (s + (juce::int64) (n - need) * w / 7, out.rate); hz > 0)
            pitches.push_back (hz);
    if (pitches.size() < 3) return false;
    std::sort (pitches.begin(), pitches.end());
    out.hz = pitches[pitches.size() / 2];

    double diff = 0, energy = 1e-12, late = 0;
    for (int i = 1; i < n; ++i) {
        diff += juce::square (s[i] - s[i - 1]);
        energy += s[i] * s[i];
        if (i > n / 2) late += s[i] * s[i];
    }
    out.x = float (std::sqrt (diff / energy) * out.rate); // brightness
    out.y = float (late / energy);                        // sustain
    return true;
}

// Spread each axis evenly over 0..1 by rank.
inline void layout (Library& lib)
{
    for (auto member : { &Sample::x, &Sample::y }) {
        std::vector<Sample*> v;
        for (auto& s : lib.samples) v.push_back (&s);
        std::sort (v.begin(), v.end(), [member] (Sample* a, Sample* b) { return a->*member < b->*member; });
        for (size_t i = 0; i < v.size(); ++i) v[i]->*member = (i + 0.5f) / v.size();
    }
}

struct Params { float x, y, radius, size, density, position, spray, attack, release; int mode; };

class Engine {
    struct Grain { int sample = -1; double pos = 0, step = 1; int age = 0, length = 0; };
    struct Voice {
        int note = -1, anchor = -1, slice = 0; bool held = false, sustained = false;
        float velocity = 0, scan = 0; double wait = 0;
        juce::ADSR env; Grain grains[24];
    };
    Voice voices[12];
    std::vector<int> pool;
    juce::Random rng;
    double rate = 44100;
    bool pedal = false;
public:
    void prepare (double sr) { rate = sr; pool.reserve (4096); reset(); }
    void reset() {
        for (auto& v : voices) { v.note = -1; v.env.setSampleRate (rate); v.env.reset(); for (auto& g : v.grains) g.sample = -1; }
    }
    void midi (const juce::MidiMessage& m)
    {
        if (m.isNoteOn()) {
            Voice* v = &voices[0];
            for (auto& c : voices) if (! c.env.isActive()) { v = &c; break; }
            v->note = m.getNoteNumber(); v->velocity = m.getFloatVelocity();
            v->held = true; v->sustained = false; v->anchor = -1; v->wait = 0; v->scan = 0; v->slice = 0;
            for (auto& g : v->grains) g.sample = -1;
            v->env.reset(); v->env.noteOn();
        } else if (m.isNoteOff()) {
            for (auto& v : voices) if (v.note == m.getNoteNumber() && v.held) {
                v.held = false;
                if (pedal) v.sustained = true; else v.env.noteOff();
            }
        } else if (m.isSustainPedalOn()) pedal = true;
        else if (m.isSustainPedalOff()) {
            pedal = false;
            for (auto& v : voices) if (v.sustained) { v.sustained = false; v.env.noteOff(); }
        } else if (m.isAllNotesOff() || m.isAllSoundOff()) { pedal = false; reset(); }
    }
    void updatePool (const Library& lib, const Params& p)
    {
        pool.clear();
        for (int i = 0; i < (int) lib.samples.size() && pool.size() < 4096; ++i) {
            auto& s = lib.samples[(size_t) i];
            if (std::hypot (s.x - p.x, s.y - p.y) <= p.radius) pool.push_back (i);
        }
    }
    void render (const Library& lib, const Params& p, juce::AudioBuffer<float>& out, int start, int num)
    {
        auto* L = out.getWritePointer (0); auto* R = out.getWritePointer (1);
        const int length = juce::jmax (32, int (p.size * 0.001 * rate));
        const float norm = 0.3f / std::sqrt (juce::jmax (1.0f, p.density * 0.5f));
        for (auto& v : voices) {
            if (! v.env.isActive()) continue;
            v.env.setParameters ({ p.attack, 0.1f, 1.0f, p.release });
            const double target = juce::MidiMessage::getMidiNoteInHertz (v.note);
            for (int i = start; i < start + num; ++i) {
                if (--v.wait <= 0 && ! pool.empty()) {
                    v.wait = length / p.density * (p.mode == 2 ? 1.0f : 0.8f + 0.4f * rng.nextFloat());
                    for (auto& g : v.grains) if (g.sample < 0) {
                        // 0 Blend: any sample per grain. 1 Keys / 2 Chop: one sample per note.
                        if (p.mode == 0 || std::find (pool.begin(), pool.end(), v.anchor) == pool.end())
                            v.anchor = pool[(size_t) rng.nextInt ((int) pool.size())];
                        auto& s = lib.samples[(size_t) v.anchor];
                        float at = p.position + p.spray * (rng.nextFloat() - 0.5f);
                        if (p.mode == 1) at = p.position + v.scan + p.spray * 0.1f * rng.nextFloat();
                        if (p.mode == 2) at = p.position + (v.slice++ % 8) / 8.0f;
                        at -= std::floor (at);
                        g = { v.anchor, at * (s.audio.getNumSamples() - 1.0), target / s.hz * s.rate / rate, 0, length };
                        break;
                    }
                }
                v.scan += float (0.1 / rate);
                const float amp = v.env.getNextSample() * v.velocity * norm;
                for (auto& g : v.grains) {
                    if (g.sample < 0) continue;
                    auto& a = lib.samples[(size_t) g.sample].audio;
                    const int k = (int) g.pos;
                    if (g.age >= g.length || k + 1 >= a.getNumSamples()) { g.sample = -1; continue; }
                    const float frac = float (g.pos - k);
                    const float w = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * g.age / g.length);
                    auto read = [&] (int ch) { auto* d = a.getReadPointer (ch); return d[k] + frac * (d[k + 1] - d[k]); };
                    L[i] += read (0) * w * amp;
                    R[i] += read (a.getNumChannels() - 1) * w * amp;
                    g.pos += g.step; ++g.age;
                }
                if (! v.env.isActive()) break;
            }
        }
    }
};
