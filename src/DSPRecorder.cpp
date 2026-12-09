#include "DSPRecorder.hpp"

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
        {
            std::lock_guard lock(self.m_mutex);
            if (inbuf) {
                self.m_samples.insert(self.m_samples.end(), inbuf, inbuf + totalFloats);
            }
        }
        // Mute live speaker output during offline export so you don't hear stuttering audio,
        // while still recording 100% full-volume clean PCM into the exported video!
        if (outbuf) {
            std::memset(outbuf, 0, totalFloats * sizeof(float));
        }
        if (self.m_masterGroup) {
            self.m_masterGroup->setPaused(true);
        }
        return FMOD_OK;
    };

    if (engine->m_system->createDSP(&desc, &m_dsp) == FMOD_OK) {
        engine->m_system->getMasterChannelGroup(&m_masterGroup);
        m_initialized = true;
    }
}

void DSPRecorder::start() {
    ensureInit();
    if (!m_initialized || !m_masterGroup || !m_dsp) return;
    if (m_recording.load()) return;

    {
        std::lock_guard lock(m_mutex);
        m_samples.clear();
        m_samples.reserve(48000 * 2 * 120);
    }
    m_masterGroup->addDSP(0, m_dsp);
    m_recording.store(true, std::memory_order_release);
}

void DSPRecorder::stop() {
    if (!m_recording.load()) return;
    m_recording.store(false, std::memory_order_release);
    if (m_masterGroup && m_dsp) {
        m_masterGroup->removeDSP(m_dsp);
        m_masterGroup->setPaused(false);
    }
}

void DSPRecorder::tryUnpause(float renderTimeSeconds) {
    if (!m_recording.load() || !m_masterGroup) return;
    auto* engine = FMODAudioEngine::get();
    if (!engine || !engine->m_system) return;

    int sampleRate = 48000;
    int channels = 2;
    engine->m_system->getSoftwareFormat(&sampleRate, nullptr, &channels);
    if (sampleRate <= 0 || channels <= 0) return;

    size_t sampleCount = 0;
    {
        std::lock_guard lock(m_mutex);
        sampleCount = m_samples.size();
    }

    float audioTime = static_cast<float>(sampleCount) / (static_cast<float>(sampleRate) * static_cast<float>(channels));
    if (renderTimeSeconds >= audioTime) {
        m_masterGroup->setPaused(false);
    }
}

std::vector<float> DSPRecorder::takeData() {
    std::lock_guard lock(m_mutex);
    std::vector<float> out;
    out.swap(m_samples);
    return out;
}

} // namespace dashreplay
