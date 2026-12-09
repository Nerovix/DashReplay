#include "DSPRecorder.hpp"

#include <chrono>
#include <cmath>
#include <cstring>

using namespace geode::prelude;

namespace dashreplay {

namespace {
// Set once on the main thread before createDSP() so the FMOD mixer thread
// never calls DSPRecorder::get() or ensureInit().
DSPRecorder* g_dspRecorderInstance = nullptr;

inline float sanitizeSample(float v) {
    return std::isfinite(v) ? v : 0.0f;
}
} // namespace

DSPRecorder& DSPRecorder::get() {
    static DSPRecorder instance;
    instance.ensureInit();
    return instance;
}

void DSPRecorder::refreshAudioFormat() {
    auto* engine = FMODAudioEngine::get();
    if (!engine || !engine->m_system) return;
    int sr = 0;
    FMOD_SPEAKERMODE mode = FMOD_SPEAKERMODE_STEREO;
    int rawSpeakers = 0;
    if (engine->m_system->getSoftwareFormat(&sr, &mode, &rawSpeakers) == FMOD_OK && sr > 0) {
        m_sampleRate = sr;
    }
}

void DSPRecorder::ensureInit() {
    if (m_initialized) return;
    auto* engine = FMODAudioEngine::get();
    if (!engine || !engine->m_system) return;

    g_dspRecorderInstance = this;
    refreshAudioFormat();

    FMOD_DSP_DESCRIPTION desc = {};
    std::strncpy(desc.name, "DashReplay DSP", sizeof(desc.name) - 1);
    desc.numinputbuffers = 1;
    desc.numoutputbuffers = 1;
    // Keep invoking desc.read with zeroed buffers during silent gaps / end-delay while recording
    desc.shouldiprocess = [](FMOD_DSP_STATE*, FMOD_BOOL, unsigned int, FMOD_CHANNELMASK, int, FMOD_SPEAKERMODE) -> FMOD_RESULT {
        auto* self = g_dspRecorderInstance;
        return (self && self->m_recording.load(std::memory_order_acquire)) ? FMOD_OK : FMOD_ERR_DSP_SILENCE;
    };
    desc.read = [](FMOD_DSP_STATE*, float* inbuf, float* outbuf, unsigned int length, int inchannels, int* outchannels) -> FMOD_RESULT {
        auto* self = g_dspRecorderInstance;
        int outCh = (outchannels && *outchannels > 0) ? *outchannels : inchannels;
        int inCh = (inchannels > 0) ? inchannels : outCh;

        if (!self || !self->m_recording.load(std::memory_order_acquire)) {
            if (outbuf && inbuf && inCh > 0 && outCh > 0) {
                if (inCh == outCh) {
                    std::memcpy(outbuf, inbuf, static_cast<size_t>(length) * outCh * sizeof(float));
                } else {
                    std::memset(outbuf, 0, static_cast<size_t>(length) * outCh * sizeof(float));
                    int copyCh = std::min(inCh, outCh);
                    for (unsigned int i = 0; i < length; ++i) {
                        for (int c = 0; c < copyCh; ++c) {
                            outbuf[i * outCh + c] = inbuf[i * inCh + c];
                        }
                    }
                }
            }
            return FMOD_OK;
        }

        // 100% FMOD-thread-safe: NEVER call FMOD API from inside the mixer thread!
        // Always normalize captured audio to stereo (2ch) using inchannels (never OOB on inbuf).
        {
            std::lock_guard lock(self->m_mutex);
            if (self->m_recording.load(std::memory_order_relaxed)) {
                size_t base = self->m_samples.size();
                self->m_samples.resize(base + static_cast<size_t>(length) * 2, 0.0f);
                float* dst = self->m_samples.data() + base;
                if (inbuf && inCh > 0) {
                    if (inCh == 1) {
                        for (unsigned int i = 0; i < length; ++i) {
                            float s = sanitizeSample(inbuf[i]);
                            dst[i * 2] = s;
                            dst[i * 2 + 1] = s;
                        }
                    } else if (inCh == 2) {
                        for (unsigned int i = 0; i < length; ++i) {
                            dst[i * 2] = sanitizeSample(inbuf[i * 2]);
                            dst[i * 2 + 1] = sanitizeSample(inbuf[i * 2 + 1]);
                        }
                    } else {
                        // Multi-channel device (e.g. 5.1/7.1/BlackHole): capture front L/R cleanly
                        for (unsigned int i = 0; i < length; ++i) {
                            dst[i * 2] = sanitizeSample(inbuf[i * inCh]);
                            dst[i * 2 + 1] = sanitizeSample(inbuf[i * inCh + 1]);
                        }
                    }
                }
            }
        }
        if (outbuf && outCh > 0) {
            std::memset(outbuf, 0, static_cast<size_t>(length) * outCh * sizeof(float));
        }
        self->m_cv.notify_one();
        return FMOD_OK;
    };

    if (engine->m_system->createDSP(&desc, &m_dsp) == FMOD_OK) {
        engine->m_system->getMasterChannelGroup(&m_masterGroup);
        m_initialized = true;
    }
}

void DSPRecorder::prepareAndPauseBeforeMusic() {
    ensureInit();
    if (!m_initialized || !m_masterGroup || !m_dsp) return;

    refreshAudioFormat();

    // Pause FMOD master group FIRST on the main thread so zero music samples advance
    // during PlayLayer::resetLevel(), FBO allocation, FFmpeg startup, or fade transition!
    m_masterGroup->setPaused(true);
    if (auto* engine = FMODAudioEngine::get(); engine && engine->m_system) {
        engine->m_system->update();
    }

    {
        std::lock_guard lock(m_mutex);
        m_samples.clear();
        // Reserve 3 minutes of stereo PCM up front to avoid reallocations on the audio thread
        m_samples.reserve(static_cast<size_t>(m_sampleRate) * 2 * 180);
    }

    if (!m_dspAttached) {
        m_masterGroup->addDSP(0, m_dsp);
        m_dspAttached = true;
    }
    m_recording.store(true, std::memory_order_release);
}

void DSPRecorder::start() {
    ensureInit();
    if (!m_initialized || !m_masterGroup || !m_dsp) return;
    if (m_recording.load(std::memory_order_acquire)) {
        m_masterGroup->setPaused(true);
        return;
    }
    prepareAndPauseBeforeMusic();
}

void DSPRecorder::stop() {
    // Main-thread-only!
    if (!m_recording.load(std::memory_order_acquire) && !m_dspAttached) return;
    {
        std::lock_guard lock(m_mutex);
        m_recording.store(false, std::memory_order_release);
    }
    m_cv.notify_all();
    if (m_masterGroup && m_dsp) {
        if (m_dspAttached) {
            m_masterGroup->removeDSP(m_dsp);
            m_dspAttached = false;
        }
        m_masterGroup->setPaused(false);
        if (auto* engine = FMODAudioEngine::get(); engine && engine->m_system) {
            engine->m_system->update();
        }
    }
}

void DSPRecorder::ensurePaused() {
    if (!m_recording.load(std::memory_order_acquire) || !m_masterGroup) return;
    m_masterGroup->setPaused(true);
    if (auto* engine = FMODAudioEngine::get(); engine && engine->m_system) {
        engine->m_system->update();
    }
}

void DSPRecorder::syncToRenderTime(float renderTimeSeconds) {
    if (!m_recording.load(std::memory_order_acquire) || !m_masterGroup) return;
    auto* engine = FMODAudioEngine::get();
    if (!engine || !engine->m_system) return;
    if (m_sampleRate <= 0) return;

    size_t targetFrames = static_cast<size_t>(std::max(0.0, static_cast<double>(renderTimeSeconds) * m_sampleRate));
    size_t targetFloats = targetFrames * 2;

    {
        std::lock_guard lock(m_mutex);
        if (m_samples.size() >= targetFloats) {
            return;
        }
    }

    // Release m_mutex BEFORE calling FMOD APIs to avoid lock-order inversion with the mixer thread.
    m_masterGroup->setPaused(false);
    engine->m_system->update();

    {
        std::unique_lock lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::milliseconds(80), [&] {
            return !m_recording.load(std::memory_order_acquire) || m_samples.size() >= targetFloats;
        });
        // If FMOD produced no callbacks (silent/idle moment), pad with exact silence so
        // audio timeline never shifts early or truncates the video under -shortest.
        if (m_recording.load(std::memory_order_acquire) && m_samples.size() < targetFloats) {
            m_samples.resize(targetFloats, 0.0f);
        }
    }

    m_masterGroup->setPaused(true);
    engine->m_system->update();
}

std::vector<float> DSPRecorder::takeData() {
    std::lock_guard lock(m_mutex);
    std::vector<float> out;
    out.swap(m_samples);
    return out;
}

} // namespace dashreplay
