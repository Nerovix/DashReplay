#include "DSPRecorder.hpp"

#include <chrono>
#include <cstring>

using namespace geode::prelude;

namespace dashreplay {

DSPRecorder& DSPRecorder::get() {
    static DSPRecorder instance;
    instance.ensureInit();
    return instance;
}

void DSPRecorder::ensureInit() {
    if (m_initialized) return;
    auto* engine = FMODAudioEngine::get();
    if (!engine || !engine->m_system) return;

    FMOD_DSP_DESCRIPTION desc = {};
    std::strncpy(desc.name, "DashReplay DSP", sizeof(desc.name) - 1);
    desc.numinputbuffers = 1;
    desc.numoutputbuffers = 1;
    desc.read = [](FMOD_DSP_STATE*, float* inbuf, float* outbuf, unsigned int length, int, int* outchannels) -> FMOD_RESULT {
        auto& self = DSPRecorder::get();
        int channels = outchannels ? *outchannels : 2;
        size_t totalFloats = static_cast<size_t>(length) * channels;
        if (!self.m_recording.load(std::memory_order_acquire)) {
            if (outbuf && inbuf) {
                std::memcpy(outbuf, inbuf, totalFloats * sizeof(float));
            }
            return FMOD_OK;
        }
        // 100% FMOD-thread-safe: NEVER call FMOD API (like setPaused) from inside the mixer thread!
        // Only copy captured PCM samples, mute live speaker outbuf, and wake the main thread.
        {
            std::lock_guard lock(self.m_mutex);
            if (inbuf) {
                self.m_samples.insert(self.m_samples.end(), inbuf, inbuf + totalFloats);
            }
        }
        if (outbuf) {
            std::memset(outbuf, 0, totalFloats * sizeof(float));
        }
        self.m_cv.notify_one();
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

    // Pause FMOD master group FIRST on the main thread so zero music samples advance
    // during PlayLayer::resetLevel(), FBO allocation, FFmpeg startup, or fade transition!
    m_masterGroup->setPaused(true);
    if (auto* engine = FMODAudioEngine::get(); engine && engine->m_system) {
        engine->m_system->update();
    }

    {
        std::lock_guard lock(m_mutex);
        m_samples.clear();
        m_samples.reserve(48000 * 2 * 120);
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
        // Already pre-armed before resetLevel(); just guarantee master group stays paused until frame 1
        m_masterGroup->setPaused(true);
        return;
    }
    prepareAndPauseBeforeMusic();
}

void DSPRecorder::stop() {
    if (!m_recording.load(std::memory_order_acquire) && !m_dspAttached) return;
    m_recording.store(false, std::memory_order_release);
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
}

void DSPRecorder::syncToRenderTime(float renderTimeSeconds) {
    if (!m_recording.load(std::memory_order_acquire) || !m_masterGroup) return;
    auto* engine = FMODAudioEngine::get();
    if (!engine || !engine->m_system) return;

    int sampleRate = 48000;
    int channels = 2;
    engine->m_system->getSoftwareFormat(&sampleRate, nullptr, &channels);
    if (sampleRate <= 0 || channels <= 0) return;

    size_t targetFloats = static_cast<size_t>(
        static_cast<double>(renderTimeSeconds) * static_cast<double>(sampleRate) * static_cast<double>(channels)
    );

    {
        std::lock_guard lock(m_mutex);
        if (m_samples.size() >= targetFloats) {
            // Audio already caught up to or ahead of this video frame -> keep master paused!
            return;
        }
    }

    // Release m_mutex BEFORE calling FMOD APIs to avoid any lock-order inversion with the mixer thread.
    m_masterGroup->setPaused(false);
    engine->m_system->update();

    {
        std::unique_lock lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::milliseconds(80), [&] {
            return !m_recording.load(std::memory_order_acquire) || m_samples.size() >= targetFloats;
        });
    }

    m_masterGroup->setPaused(true);
}

std::vector<float> DSPRecorder::takeData() {
    std::lock_guard lock(m_mutex);
    std::vector<float> out;
    out.swap(m_samples);
    return out;
}

} // namespace dashreplay
