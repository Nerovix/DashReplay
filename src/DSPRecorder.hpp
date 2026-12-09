#pragma once

#include <Geode/Geode.hpp>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace dashreplay {

class DSPRecorder {
public:
    static DSPRecorder& get();

    // Pause FMOD master group and attach DSP BEFORE PlayLayer::resetLevel() starts music,
    // so sample 0 aligns 1:1 with video frame 0 (eliminating the ~400ms initial audio jump).
    void prepareAndPauseBeforeMusic();
    void start();
    void stop();

    // Main-thread-only lock-step audio sync: never calls FMOD API from inside the DSP mixer thread!
    void ensurePaused();
    void syncToRenderTime(float renderTimeSeconds);
    std::vector<float> takeData();

private:
    DSPRecorder() = default;
    void ensureInit();

    bool m_initialized = false;
    bool m_dspAttached = false;
    std::atomic<bool> m_recording{false};
    FMOD::DSP* m_dsp = nullptr;
    FMOD::ChannelGroup* m_masterGroup = nullptr;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<float> m_samples;
};

} // namespace dashreplay
