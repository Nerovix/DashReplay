#pragma once

#include <Geode/Geode.hpp>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace dashreplay {

struct RenderConfig {
    uint32_t width = 2560;
    uint32_t height = 1440;
    uint16_t fps = 60;
    int64_t bitrate = 35'000'000;
    std::string codec = "hevc_videotoolbox";
    std::filesystem::path outputPath;
};

struct RenderResult {
    bool success = false;
    std::filesystem::path outputPath;
    std::string errorMessage;
    double elapsedSeconds = 0.0;
    uint64_t framesRendered = 0;
};

class OfflineRenderer {
public:
    static OfflineRenderer& get();

    bool isRendering() const { return m_active.load(std::memory_order_acquire); }

    bool start(RenderConfig const& config, std::function<void(RenderResult)> onFinished);
    void captureFrame(PlayLayer* playLayer, float renderTimeSeconds);
    void stop();

    uint64_t framesCaptured() const { return m_framesCaptured.load(std::memory_order_relaxed); }

private:
    OfflineRenderer() = default;
    void createFBO(uint32_t w, uint32_t h);
    void destroyFBO();
    void setBetterVisualsDisabled(bool disabled);
    void workerLoop(RenderConfig config, std::function<void(RenderResult)> onFinished);

    std::atomic<bool> m_active{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<uint64_t> m_framesCaptured{0};

    // Double-buffered frame handoff so OpenGL renders frame N+1 while FFmpeg encodes frame N
    std::mutex m_frameMutex;
    std::condition_variable m_frameCV;
    bool m_encodeBusy = false;
    std::vector<uint8_t> m_captureBuffer;
    std::vector<uint8_t> m_encodeBuffer;

    // Better Visuals temporary pause state
    bool m_bvWasEnabled = false;
    bool m_bvToggledByUs = false;

    // OpenGL FBO resources (main thread only)
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    GLuint m_fbo = 0;
    GLuint m_texture = 0;
    GLint m_oldFBO = 0;
    GLint m_oldRBO = 0;
    cocos2d::CCDirectorDelegate* m_prevDelegate = nullptr;
    cocos2d::CCDirectorDelegate* m_ourDelegate = nullptr;
};

} // namespace dashreplay
