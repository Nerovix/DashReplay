#pragma once

#include <Geode/Geode.hpp>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dashreplay {

struct RenderConfig {
    uint32_t width = 3024;
    uint32_t height = 1890;
    uint16_t fps = 120;
    int64_t bitrate = 65'000'000;
    std::string codec = "hevc_videotoolbox";
    std::filesystem::path outputPath;
};

struct RenderResult {
    bool success = false;
    bool cancelled = false;
    std::filesystem::path outputPath;
    std::string errorMessage;
    double elapsedSeconds = 0.0;
    uint64_t framesRendered = 0;
    uint32_t desyncCorrections = 0;
    float maxDriftPx = 0.0f;
};

class OfflineRenderer {
public:
    static OfflineRenderer& get();

    bool isRendering() const { return m_active.load(std::memory_order_acquire); }
    bool isBusy() const { return m_active.load(std::memory_order_acquire) || m_workerBusy.load(std::memory_order_acquire); }

    bool start(RenderConfig const& config, std::function<void(RenderResult)> onFinished);
    void captureFrame(PlayLayer* playLayer, float renderTimeSeconds);
    void stop(bool cancelled = false, uint32_t desyncCorrections = 0, float maxDriftPx = 0.0f);

    bool isInFboVisit() const { return m_inFboVisit; }
    bool canBlitToScreen() const { return m_active.load(std::memory_order_acquire) && m_fbo != 0 && m_hasRenderedFrame; }
    bool blitLastFrameToScreen();

    uint64_t framesCaptured() const { return m_framesCaptured.load(std::memory_order_relaxed); }

    static bool checkOutputDirWritable(std::filesystem::path const& dir, std::string& outError);

private:
    OfflineRenderer() = default;
    ~OfflineRenderer();
    bool createFBO(uint32_t w, uint32_t h);
    void destroyFBO();
    void submitCapturedFrame();
    void flushPendingPBO();
    void setBetterVisualsDisabled(bool disabled);
    void workerLoop(RenderConfig config, std::function<void(RenderResult)> onFinished);

    std::atomic<bool> m_active{false};
    std::atomic<bool> m_workerBusy{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<uint64_t> m_framesCaptured{0};

    // Managed joinable worker thread (no detached UAF or overlapping export races)
    std::thread m_workerThread;

    // Double-buffered frame handoff + main-thread-to-worker audio/stats handoff
    std::mutex m_frameMutex;
    std::condition_variable m_frameCV;
    bool m_encodeBusy = false;
    bool m_cancelled = false;
    bool m_audioHandoffReady = false;
    std::vector<float> m_audioHandoff;
    int m_audioSampleRate = 48000;
    int m_audioChannels = 2;
    uint32_t m_finalCorrections = 0;
    float m_finalMaxDriftPx = 0.0f;
    std::vector<uint8_t> m_captureBuffer;
    std::vector<uint8_t> m_encodeBuffer;

    // Better Visuals temporary pause state
    bool m_bvWasEnabled = false;
    bool m_bvToggledByUs = false;

    // OpenGL FBO & double-buffered PBO resources (main thread only)
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    GLuint m_fbo = 0;
    GLuint m_texture = 0;
    GLuint m_depthStencilRBO = 0;
    GLuint m_pbos[2] = {0, 0};
    bool m_pboEnabled = false;
    bool m_pboPrimed = false;
    int m_pboWriteIdx = 0;
    bool m_inFboVisit = false;
    bool m_hasRenderedFrame = false;
    GLint m_oldFBO = 0;
    GLint m_oldRBO = 0;
};

} // namespace dashreplay
