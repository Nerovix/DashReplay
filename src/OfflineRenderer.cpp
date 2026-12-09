#include "OfflineRenderer.hpp"
#include "DSPRecorder.hpp"

#include <ffmpeg-api/events.hpp>
#include <chrono>
#include <thread>

using namespace geode::prelude;

namespace dashreplay {

namespace {
class FlipProjectionDelegate : public cocos2d::CCDirectorDelegate {
public:
    void updateProjection() override {
        kmGLMatrixMode(KM_GL_PROJECTION);
        kmGLLoadIdentity();
        kmMat4 ortho;
        auto size = CCDirector::sharedDirector()->getWinSize();
        kmMat4OrthographicProjection(&ortho, 0.f, size.width, size.height, 0.f, -1024.f, 1024.f);
        kmGLMultMatrix(&ortho);
        kmGLMatrixMode(KM_GL_MODELVIEW);
        kmGLLoadIdentity();
    }
};
} // namespace

OfflineRenderer& OfflineRenderer::get() {
    static OfflineRenderer instance;
    return instance;
}

void OfflineRenderer::createFBO(uint32_t w, uint32_t h) {
    m_width = w;
    m_height = h;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &m_oldRBO);

    glGenTextures(1, &m_texture);
    glBindTexture(GL_TEXTURE_2D, m_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glGenFramebuffers(1, &m_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_texture, 0);

    glBindRenderbuffer(GL_RENDERBUFFER, m_oldRBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);
}

void OfflineRenderer::destroyFBO() {
    if (m_texture) {
        glDeleteTextures(1, &m_texture);
        m_texture = 0;
    }
    if (m_fbo) {
        glDeleteFramebuffers(1, &m_fbo);
        m_fbo = 0;
    }
}

bool OfflineRenderer::start(RenderConfig const& config, std::function<void(RenderResult)> onFinished) {
    if (m_active.load()) return false;

    std::error_code ec;
    std::filesystem::create_directories(config.outputPath.parent_path(), ec);

    m_frameBuffer.assign(static_cast<size_t>(config.width) * config.height * 4, 0);
    m_frameReady = false;
    m_framesCaptured.store(0);
    m_stopRequested.store(false);

    createFBO(config.width, config.height);
    DSPRecorder::get().start();

    auto* director = CCDirector::sharedDirector();
    m_prevDelegate = director->m_pProjectionDelegate;
    m_ourDelegate = new FlipProjectionDelegate();
    director->m_pProjectionDelegate = m_ourDelegate;

    m_active.store(true, std::memory_order_release);

    std::thread(&OfflineRenderer::workerLoop, this, config, std::move(onFinished)).detach();
    return true;
}

void OfflineRenderer::captureFrame(PlayLayer* playLayer, float renderTimeSeconds) {
    if (!m_active.load(std::memory_order_acquire) || !playLayer) return;

    DSPRecorder::get().tryUnpause(renderTimeSeconds);

    // Wait until FFmpeg thread finishes encoding the previous frame
    {
        std::unique_lock lock(m_frameMutex);
        m_frameCV.wait(lock, [&] { return !m_frameReady || m_stopRequested.load() || !m_active.load(); });
        if (m_stopRequested.load() || !m_active.load()) return;
    }

    auto* director = CCDirector::sharedDirector();
    glViewport(0, 0, static_cast<GLsizei>(m_width), static_cast<GLsizei>(m_height));
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);

    director->setProjection(kCCDirectorProjectionCustom);
    playLayer->visit();
    director->setProjection(kCCDirectorProjection2D);

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, static_cast<GLsizei>(m_width), static_cast<GLsizei>(m_height), GL_RGBA, GL_UNSIGNED_BYTE, m_frameBuffer.data());

    glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);
    director->setViewport();

    m_framesCaptured.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(m_frameMutex);
        m_frameReady = true;
    }
    m_frameCV.notify_one();
}

void OfflineRenderer::stop() {
    if (!m_active.load()) return;

    m_stopRequested.store(true, std::memory_order_release);
    m_active.store(false, std::memory_order_release);
    m_frameCV.notify_all();

    destroyFBO();
    DSPRecorder::get().stop();

    auto* director = CCDirector::sharedDirector();
    if (director) {
        if (director->m_pProjectionDelegate == m_ourDelegate) {
            director->m_pProjectionDelegate = m_prevDelegate;
        }
        delete m_ourDelegate;
        m_ourDelegate = nullptr;
        m_prevDelegate = nullptr;
        director->setProjection(kCCDirectorProjection2D);
        director->setViewport();
    }
}

void OfflineRenderer::workerLoop(RenderConfig config, std::function<void(RenderResult)> onFinished) {
    auto startTime = std::chrono::steady_clock::now();
    RenderResult result;
    result.outputPath = config.outputPath;

    ffmpeg::events::Recorder recorder;
    if (!recorder.isValid()) {
        result.errorMessage = "eclipse.ffmpeg-api is not loaded or initialized.";
        m_active.store(false);
        m_stopRequested.store(true);
        m_frameCV.notify_all();
        if (onFinished) {
            geode::queueInMainThread([cb = std::move(onFinished), result]() { cb(result); });
        }
        return;
    }

    ffmpeg::RenderSettings rs;
    rs.m_width = config.width;
    rs.m_height = config.height;
    rs.m_fps = config.fps;
    rs.m_bitrate = config.bitrate;
    rs.m_codec = config.codec;
    rs.m_pixelFormat = ffmpeg::PixelFormat::RGBA;
    rs.m_doVerticalFlip = false; // Already flipped via FlipProjectionDelegate
    rs.m_outputFile = config.outputPath;

    auto initRes = recorder.init(rs);
    if (initRes.isErr()) {
        // Fallback to libx264 if requested hardware codec failed
        if (rs.m_codec != "libx264") {
            log::warn("Codec {} failed ({}), falling back to libx264", rs.m_codec, initRes.unwrapErr());
            rs.m_codec = "libx264";
            initRes = recorder.init(rs);
        }
    }

    if (initRes.isErr()) {
        result.errorMessage = fmt::format("FFmpeg init failed: {}", initRes.unwrapErr());
        m_active.store(false);
        m_stopRequested.store(true);
        m_frameCV.notify_all();
        if (onFinished) {
            geode::queueInMainThread([cb = std::move(onFinished), result]() { cb(result); });
        }
        return;
    }

    uint64_t written = 0;
    while (true) {
        {
            std::unique_lock lock(m_frameMutex);
            m_frameCV.wait(lock, [&] { return m_frameReady || m_stopRequested.load(); });
            if (!m_frameReady && m_stopRequested.load()) break;
        }

        auto wr = recorder.writeFrame(m_frameBuffer);
        if (wr.isErr()) {
            result.errorMessage = fmt::format("FFmpeg writeFrame error: {}", wr.unwrapErr());
            break;
        }
        written++;

        {
            std::lock_guard lock(m_frameMutex);
            m_frameReady = false;
        }
        m_frameCV.notify_one();

        if (m_stopRequested.load()) break;
    }

    recorder.stop();
    DSPRecorder::get().stop();
    auto audioSamples = DSPRecorder::get().takeData();

    if (result.errorMessage.empty() && written > 0) {
        if (!audioSamples.empty()) {
            auto tempMux = config.outputPath;
            tempMux += ".muxed.mp4";
            auto mixRes = ffmpeg::events::AudioMixer::mixVideoRaw(config.outputPath, audioSamples, tempMux);
            if (mixRes.isOk()) {
                std::error_code ec;
                std::filesystem::remove(config.outputPath, ec);
                std::filesystem::rename(tempMux, config.outputPath, ec);
            } else {
                log::warn("Audio mix failed ({}), keeping silent video", mixRes.unwrapErr());
            }
        }
        result.success = true;
    }

    auto endTime = std::chrono::steady_clock::now();
    result.elapsedSeconds = std::chrono::duration<double>(endTime - startTime).count();
    result.framesRendered = written;

    if (onFinished) {
        geode::queueInMainThread([cb = std::move(onFinished), result]() { cb(result); });
    }
}

} // namespace dashreplay
