#pragma once

#include <M5Unified.h>
#include <AudioOutput.h>
#include "config.h"
#include "eq.h"

// Custom ESP8266Audio output bridge for M5Unified Speaker (Cardputer-Adv ES8311)
// Includes real-time 5-band biquad EQ and lightweight visualizer energy metering.
class AudioOutputM5SpeakerEQ : public AudioOutput {
public:
    AudioOutputM5SpeakerEQ(m5::Speaker_Class* m5sound, uint8_t virtual_sound_channel = 0)
        : _m5sound(m5sound), _virtual_ch(virtual_sound_channel) {
        hertz = 44100;
        bps = 16;
        channels = 2;
        memset(_vizLevels, 0, sizeof(_vizLevels));
    }

    virtual ~AudioOutputM5SpeakerEQ() override {
        stop();
    }

    virtual bool begin() override {
        _tri_index = 0;
        _tri_buffer_index = 0;
        _eq.resetStates();
        _eq.setSampleRate((float)hertz);
        return true;
    }

    virtual bool SetRate(int hz) override {
        hertz = hz;
        _eq.setSampleRate((float)hz);
        return true;
    }

    virtual bool ConsumeSample(int16_t sample[2]) override {
        if (!_m5sound) return false;

        int16_t l = sample[LEFTCHANNEL];
        int16_t r = sample[RIGHTCHANNEL];

        // Apply 5-band EQ
        _eq.processStereoSample(l, r);

        // Feed visualizer energy accumulator (cheap band approximation from signal + delta)
        int32_t mono = ((int32_t)l + (int32_t)r) >> 1;
        int32_t absVal = abs(mono);
        int32_t diff = abs(mono - _prevMono);
        _prevMono = mono;

        // Simple 4-region energy envelope mapped across VIZ_BARS
        _envLow  = (_envLow * 31 + absVal) >> 5;
        _envMid  = (_envMid * 15 + diff) >> 4;
        _sampleCount++;
        if (_sampleCount >= 256) {
            _sampleCount = 0;
            updateVizSnapshot();
        }

        // Triple buffer output to M5Speaker
        _tri_buf[_tri_index][_tri_buffer_index++] = l;
        _tri_buf[_tri_index][_tri_buffer_index++] = r;

        if (_tri_buffer_index >= TRI_BUF_SIZE) {
            flush();
        }
        return true;
    }

    virtual bool stop() override {
        flush();
        if (_m5sound) {
            _m5sound->stop(_virtual_ch);
        }
        memset(_vizLevels, 0, sizeof(_vizLevels));
        _envLow = 0;
        _envMid = 0;
        return true;
    }

    void flush() {
        if (_tri_buffer_index == 0 || !_m5sound) return;
        _m5sound->playRaw(_tri_buf[_tri_index], _tri_buffer_index, hertz, true, 1, _virtual_ch);
        _tri_index = (_tri_index + 1) % 3;
        _tri_buffer_index = 0;
    }

    Equalizer5Band& eq() { return _eq; }

    void getVizLevels(uint8_t out[VIZ_BARS]) const {
        for (int i = 0; i < VIZ_BARS; i++) {
            out[i] = _vizLevels[i];
        }
    }

private:
    static constexpr size_t TRI_BUF_SIZE = 640; // 320 stereo samples per chunk

    m5::Speaker_Class* _m5sound = nullptr;
    uint8_t _virtual_ch = 0;
    Equalizer5Band _eq;

    int16_t _tri_buf[3][TRI_BUF_SIZE];
    uint8_t _tri_index = 0;
    size_t _tri_buffer_index = 0;

    // Lightweight real-time spectrum/VU estimator
    int32_t _prevMono = 0;
    int32_t _envLow = 0;
    int32_t _envMid = 0;
    uint16_t _sampleCount = 0;
    uint32_t _phase = 0;
    uint8_t _vizLevels[VIZ_BARS];

    void updateVizSnapshot() {
        _phase++;
        float base = (float)_envLow / 11000.0f;
        float crisp = (float)_envMid / 9000.0f;
        if (base > 1.0f) base = 1.0f;
        if (crisp > 1.0f) crisp = 1.0f;

        for (int i = 0; i < VIZ_BARS; i++) {
            float pos = (float)i / (float)(VIZ_BARS - 1);
            // Blend low/mid energy across frequency axis + EQ visual bias
            float mix = base * (1.0f - pos * 0.65f) + crisp * (0.35f + pos * 0.65f);
            float eqBias = 1.0f + (_eq.getBandGain((i * EQ_BANDS) / VIZ_BARS) * 0.03f);
            float ripple = 0.72f + 0.28f * sinf((float)_phase * 0.6f + (float)i * 0.9f);
            float v = mix * eqBias * ripple * 100.0f;
            if (v > 100.0f) v = 100.0f;
            if (v < 0.0f) v = 0.0f;
            uint8_t target = (uint8_t)v;
            // Smooth attack/decay
            if (target > _vizLevels[i]) {
                _vizLevels[i] = (uint8_t)((_vizLevels[i] + target * 2) / 3);
            } else {
                _vizLevels[i] = (uint8_t)((_vizLevels[i] * 3 + target) / 4);
            }
        }
    }
};
