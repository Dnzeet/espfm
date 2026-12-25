#pragma once

#include <Arduino.h>
#include <math.h>
#include "config.h"

struct BiquadState {
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f;
    float a1 = 0.0f, a2 = 0.0f;
    float z1L = 0.0f, z2L = 0.0f;
    float z1R = 0.0f, z2R = 0.0f;

    inline void reset() {
        z1L = z2L = 0.0f;
        z1R = z2R = 0.0f;
    }

    inline void processStereo(float& l, float& r) {
        float outL = b0 * l + z1L;
        z1L = b1 * l - a1 * outL + z2L;
        z2L = b2 * l - a2 * outL;
        l = outL;

        float outR = b0 * r + z1R;
        z1R = b1 * r - a1 * outR + z2R;
        z2R = b2 * r - a2 * outR;
        r = outR;
    }
};

struct EqPreset {
    const char* name;
    int8_t gains[EQ_BANDS];
};

static const float EQ_FREQS[EQ_BANDS] = { 60.0f, 230.0f, 910.0f, 3600.0f, 12000.0f };
static const char* EQ_LABELS[EQ_BANDS] = { "60", "230", "910", "3.6k", "12k" };

static const EqPreset EQ_PRESETS[] = {
    { "FLAT",   {  0,  0,  0,  0,  0 } },
    { "BASS",   {  8,  5,  0, -1,  0 } },
    { "VOCAL",  { -2,  0,  6,  5,  1 } },
    { "ROCK",   {  6,  2, -2,  3,  6 } },
    { "TREBLE", { -2, -1,  1,  5,  8 } },
    { "WARM",   {  5,  4,  1, -1, -2 } },
    { "CUSTOM", {  0,  0,  0,  0,  0 } }
};
static const uint8_t EQ_PRESET_COUNT = sizeof(EQ_PRESETS) / sizeof(EQ_PRESETS[0]);
static const uint8_t EQ_PRESET_CUSTOM = EQ_PRESET_COUNT - 1;

class Equalizer5Band {
public:
    Equalizer5Band() {
        for (int i = 0; i < EQ_BANDS; i++) _gains[i] = 0;
        recompute(44100.0f);
    }

    void setSampleRate(float sr) {
        if (sr < 8000.0f) sr = 44100.0f;
        if (fabsf(sr - _sampleRate) > 1.0f) {
            _sampleRate = sr;
            recompute(sr);
        }
    }

    void setBandGain(uint8_t band, int8_t gainDb) {
        if (band >= EQ_BANDS) return;
        if (gainDb < EQ_MIN_DB) gainDb = EQ_MIN_DB;
        if (gainDb > EQ_MAX_DB) gainDb = EQ_MAX_DB;
        _gains[band] = gainDb;
        _presetIndex = EQ_PRESET_CUSTOM;
        computeBand(band, _sampleRate);
    }

    int8_t getBandGain(uint8_t band) const {
        if (band >= EQ_BANDS) return 0;
        return _gains[band];
    }

    void setAllGains(const int8_t gains[EQ_BANDS], uint8_t presetIdx) {
        for (int i = 0; i < EQ_BANDS; i++) {
            int8_t g = gains[i];
            if (g < EQ_MIN_DB) g = EQ_MIN_DB;
            if (g > EQ_MAX_DB) g = EQ_MAX_DB;
            _gains[i] = g;
        }
        _presetIndex = presetIdx;
        recompute(_sampleRate);
    }

    void applyPreset(uint8_t idx) {
        if (idx >= EQ_PRESET_COUNT) idx = 0;
        _presetIndex = idx;
        for (int i = 0; i < EQ_BANDS; i++) {
            _gains[i] = EQ_PRESETS[idx].gains[i];
        }
        recompute(_sampleRate);
    }

    uint8_t getPresetIndex() const { return _presetIndex; }

    const char* getPresetName() const {
        if (_presetIndex < EQ_PRESET_COUNT) return EQ_PRESETS[_presetIndex].name;
        return "CUSTOM";
    }

    void resetStates() {
        for (int i = 0; i < EQ_BANDS; i++) _bands[i].reset();
    }

    inline void processStereoSample(int16_t& left, int16_t& right) {
        float l = (float)left / 32768.0f;
        float r = (float)right / 32768.0f;

        // Subtle global headroom to prevent harsh clipping when boosting bands
        l *= _preamp;
        r *= _preamp;

        for (int i = 0; i < EQ_BANDS; i++) {
            _bands[i].processStereo(l, r);
        }

        // Soft limiter
        if (l > 0.99f) l = 0.99f;
        else if (l < -0.99f) l = -0.99f;
        if (r > 0.99f) r = 0.99f;
        else if (r < -0.99f) r = -0.99f;

        left  = (int16_t)(l * 32767.0f);
        right = (int16_t)(r * 32767.0f);
    }

private:
    BiquadState _bands[EQ_BANDS];
    int8_t _gains[EQ_BANDS];
    uint8_t _presetIndex = 0;
    float _sampleRate = 44100.0f;
    float _preamp = 1.0f;

    void updatePreamp() {
        int8_t maxBoost = 0;
        for (int i = 0; i < EQ_BANDS; i++) {
            if (_gains[i] > maxBoost) maxBoost = _gains[i];
        }
        // Attenuate slightly proportional to max boost for clean ES8311 output
        float attenDb = -(float)maxBoost * 0.45f;
        _preamp = powf(10.0f, attenDb / 20.0f);
    }

    void recompute(float sr) {
        updatePreamp();
        for (int i = 0; i < EQ_BANDS; i++) {
            computeBand(i, sr);
        }
    }

    void computeBand(int idx, float sr) {
        updatePreamp();
        float gainDb = (float)_gains[idx];
        float freq = EQ_FREQS[idx];
        if (freq >= sr * 0.45f) freq = sr * 0.45f;

        if (fabsf(gainDb) < 0.1f) {
            _bands[idx].b0 = 1.0f;
            _bands[idx].b1 = 0.0f;
            _bands[idx].b2 = 0.0f;
            _bands[idx].a1 = 0.0f;
            _bands[idx].a2 = 0.0f;
            return;
        }

        const float A = powf(10.0f, gainDb / 40.0f);
        const float w0 = 2.0f * (float)M_PI * freq / sr;
        const float cosw = cosf(w0);
        const float sinw = sinf(w0);

        float b0, b1, b2, a0, a1, a2;

        if (idx == 0) {
            // Low-shelf filter for 60Hz
            const float S = 1.0f;
            const float alpha = sinw / 2.0f * sqrtf((A + 1.0f / A) * (1.0f / S - 1.0f) + 2.0f);
            const float sq = 2.0f * sqrtf(A) * alpha;
            b0 =    A * ((A + 1.0f) - (A - 1.0f) * cosw + sq);
            b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cosw);
            b2 =    A * ((A + 1.0f) - (A - 1.0f) * cosw - sq);
            a0 =        (A + 1.0f) + (A - 1.0f) * cosw + sq;
            a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cosw);
            a2 =        (A + 1.0f) + (A - 1.0f) * cosw - sq;
        } else if (idx == EQ_BANDS - 1) {
            // High-shelf filter for 12kHz
            const float S = 1.0f;
            const float alpha = sinw / 2.0f * sqrtf((A + 1.0f / A) * (1.0f / S - 1.0f) + 2.0f);
            const float sq = 2.0f * sqrtf(A) * alpha;
            b0 =    A * ((A + 1.0f) + (A - 1.0f) * cosw + sq);
            b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cosw);
            b2 =    A * ((A + 1.0f) + (A - 1.0f) * cosw - sq);
            a0 =        (A + 1.0f) - (A - 1.0f) * cosw + sq;
            a1 =  2.0f * ((A - 1.0f) - (A + 1.0f) * cosw);
            a2 =        (A + 1.0f) - (A - 1.0f) * cosw - sq;
        } else {
            // Peaking EQ filter for mid bands
            const float Q = 1.2f;
            const float alpha = sinw / (2.0f * Q);
            b0 = 1.0f + alpha * A;
            b1 = -2.0f * cosw;
            b2 = 1.0f - alpha * A;
            a0 = 1.0f + alpha / A;
            a1 = -2.0f * cosw;
            a2 = 1.0f - alpha / A;
        }

        _bands[idx].b0 = b0 / a0;
        _bands[idx].b1 = b1 / a0;
        _bands[idx].b2 = b2 / a0;
        _bands[idx].a1 = a1 / a0;
        _bands[idx].a2 = a2 / a0;
    }
};
