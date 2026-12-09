#pragma once

#include <Geode/Geode.hpp>
#include <atomic>
#include <mutex>
#include <vector>

namespace dashreplay {

class DSPRecorder {
public:
    static DSPRecorder& get();

    void start();
    void stop();
    void tryUnpause(float renderTimeSeconds);
    std::vector<float> takeData();

private:
    DSPRecorder() = default;
    void ensureInit();

    bool m_initialized = false;
    std::atomic<bool> m_recording{false};
    FMOD::DSP* m_dsp = nullptr;
    FMOD::ChannelGroup* m_masterGroup = nullptr;
    std::mutex m_mutex;
    std::vector<float> m_samples;
};

} // namespace dashreplay
