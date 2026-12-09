#include "OfflineRenderer.hpp"
#include "DSPRecorder.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

using namespace geode::prelude;

namespace dashreplay {

namespace {
class FlipProjectionDelegate : public cocos2d::CCDirectorDelegate {
public:
    virtual ~FlipProjectionDelegate() = default;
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

std::string findFFmpegBinary() {
    for (const char* candidate : {
        "/opt/homebrew/bin/ffmpeg",
        "/usr/local/bin/ffmpeg",
        "/usr/bin/ffmpeg"
    }) {
        if (std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    return "ffmpeg";
}

std::string shellQuote(std::string const& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out += "'";
    return out;
}
} // namespace

OfflineRenderer& OfflineRenderer::get() {
    static OfflineRenderer instance;
    return instance;
}

void OfflineRenderer::setBetterVisualsDisabled(bool disabled) {
    auto* bv = Loader::get()->getLoadedMod("imes.bettervisuals");
    if (!bv) return;
    if (disabled && !m_bvToggledByUs) {
        m_bvWasEnabled = bv->getSettingValue<bool>("enabled");
        if (m_bvWasEnabled) {
            bv->setSettingValue<bool>("enabled", false);
        }
        m_bvToggledByUs = true;
    } else if (!disabled && m_bvToggledByUs) {
        bv->setSettingValue<bool>("enabled", m_bvWasEnabled);
        m_bvToggledByUs = false;
    }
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

    size_t bufSize = static_cast<size_t>(config.width) * config.height * 4;
    m_captureBuffer.assign(bufSize, 0);
    m_encodeBuffer.assign(bufSize, 0);
    m_encodeBusy = false;
    m_framesCaptured.store(0);
    m_stopRequested.store(false);

    // Temporarily disable Better Visuals so its 0.7x viewport scaling never crops our FBO!
    setBetterVisualsDisabled(true);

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

    auto* director = CCDirector::sharedDirector();
    auto* glView = director->getOpenGLView();

    // Save current CCEGLView screen & scale state so GD internal shaders/clipping nodes
    // render full-frame into m_width x m_height instead of cropping to the top-left corner!
    CCSize origScreenSize = glView->m_obScreenSize;
    CCRect origViewPort = glView->m_obViewPortRect;
    float origScaleX = glView->m_fScaleX;
    float origScaleY = glView->m_fScaleY;
    CCSize designSize = glView->getDesignResolutionSize();

    glView->m_obScreenSize = CCSize(static_cast<float>(m_width), static_cast<float>(m_height));
    glView->m_obViewPortRect = CCRect(0.f, 0.f, static_cast<float>(m_width), static_cast<float>(m_height));
    if (designSize.width > 0.f && designSize.height > 0.f) {
        glView->m_fScaleX = static_cast<float>(m_width) / designSize.width;
        glView->m_fScaleY = static_cast<float>(m_height) / designSize.height;
    }

    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    glViewport(0, 0, static_cast<GLsizei>(m_width), static_cast<GLsizei>(m_height));
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);

    director->setProjection(kCCDirectorProjectionCustom);
    playLayer->visit();
    director->setProjection(kCCDirectorProjection2D);

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, static_cast<GLsizei>(m_width), static_cast<GLsizei>(m_height), GL_RGBA, GL_UNSIGNED_BYTE, m_captureBuffer.data());

    // Restore original window viewport & scale
    glView->m_obScreenSize = origScreenSize;
    glView->m_obViewPortRect = origViewPort;
    glView->m_fScaleX = origScaleX;
    glView->m_fScaleY = origScaleY;
    glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);
    director->setViewport();

    // Double-buffered swap: wait only if FFmpeg is still busy with the previous frame,
    // then swap pointers in O(1) so OpenGL can immediately start rendering the next frame!
    {
        std::unique_lock lock(m_frameMutex);
        m_frameCV.wait(lock, [&] { return !m_encodeBusy || m_stopRequested.load() || !m_active.load(); });
        if (m_stopRequested.load() || !m_active.load()) return;
        m_captureBuffer.swap(m_encodeBuffer);
        m_encodeBusy = true;
    }
    m_framesCaptured.fetch_add(1, std::memory_order_relaxed);
    m_frameCV.notify_one();
}

void OfflineRenderer::stop() {
    if (!m_active.load()) return;

    m_stopRequested.store(true, std::memory_order_release);
    m_active.store(false, std::memory_order_release);
    m_frameCV.notify_all();

    destroyFBO();
    DSPRecorder::get().stop();
    setBetterVisualsDisabled(false);

    auto* director = CCDirector::sharedDirector();
    if (director) {
        if (director->m_pProjectionDelegate == m_ourDelegate) {
            director->m_pProjectionDelegate = m_prevDelegate;
        }
        delete static_cast<FlipProjectionDelegate*>(m_ourDelegate);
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

    std::string ffmpegBin = findFFmpegBinary();
    auto rawVideoPath = config.outputPath;
    rawVideoPath += ".video_only.mp4";
    auto rawAudioPath = config.outputPath;
    rawAudioPath += ".audio.f32";

    std::string codecArgs;
    if (config.codec == "hevc_videotoolbox") {
        codecArgs = fmt::format("-c:v hevc_videotoolbox -b:v {} -spatial_aq 1 -prio_speed false -tag:v hvc1 -pix_fmt yuv420p", config.bitrate);
    } else if (config.codec == "h264_videotoolbox") {
        codecArgs = fmt::format("-c:v h264_videotoolbox -b:v {} -spatial_aq 1 -prio_speed false -pix_fmt yuv420p", config.bitrate);
    } else if (config.codec == "libx265") {
        codecArgs = fmt::format("-c:v libx265 -preset fast -b:v {} -tag:v hvc1 -pix_fmt yuv420p", config.bitrate);
    } else {
        codecArgs = fmt::format("-c:v libx264 -preset fast -b:v {} -pix_fmt yuv420p", config.bitrate);
    }

    std::string cmd = fmt::format(
        "{} -y -hide_banner -loglevel error "
        "-f rawvideo -pix_fmt rgba -s {}x{} -r {} -i pipe:0 "
        "-vf scale=out_color_matrix=bt709:out_range=tv "
        "{} -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv -movflags +faststart {}",
        shellQuote(ffmpegBin),
        config.width,
        config.height,
        config.fps,
        codecArgs,
        shellQuote(rawVideoPath.string())
    );

    FILE* pipe = popen(cmd.c_str(), "w");
    if (!pipe) {
        result.errorMessage = fmt::format("Failed to spawn ffmpeg ({}).", ffmpegBin);
        m_active.store(false);
        m_stopRequested.store(true);
        m_frameCV.notify_all();
        if (onFinished) {
            geode::queueInMainThread([cb = std::move(onFinished), result]() { cb(result); });
        }
        return;
    }

    uint64_t written = 0;
    const size_t frameBytes = static_cast<size_t>(config.width) * config.height * 4;
    while (true) {
        {
            std::unique_lock lock(m_frameMutex);
            m_frameCV.wait(lock, [&] { return m_encodeBusy || m_stopRequested.load(); });
            if (!m_encodeBusy && m_stopRequested.load()) break;
        }

        size_t n = std::fwrite(m_encodeBuffer.data(), 1, frameBytes, pipe);
        if (n != frameBytes) {
            result.errorMessage = "FFmpeg pipe write interrupted (encoder exited early).";
            break;
        }
        written++;

        {
            std::lock_guard lock(m_frameMutex);
            m_encodeBusy = false;
        }
        m_frameCV.notify_one();

        if (m_stopRequested.load() && !m_encodeBusy) break;
    }

    int closeCode = pclose(pipe);
    if (closeCode != 0 && result.errorMessage.empty()) {
        result.errorMessage = fmt::format("FFmpeg video encoding exited with code {}.", closeCode);
    }

    DSPRecorder::get().stop();
    auto audioSamples = DSPRecorder::get().takeData();

    int sampleRate = 48000;
    int channels = 2;
    if (auto* engine = FMODAudioEngine::get(); engine && engine->m_system) {
        engine->m_system->getSoftwareFormat(&sampleRate, nullptr, &channels);
    }

    std::error_code ec;
    if (result.errorMessage.empty() && written > 0) {
        if (!audioSamples.empty()) {
            {
                std::ofstream aout(rawAudioPath, std::ios::binary | std::ios::trunc);
                aout.write(reinterpret_cast<char const*>(audioSamples.data()), audioSamples.size() * sizeof(float));
            }
            std::string muxCmd = fmt::format(
                "{} -y -hide_banner -loglevel error "
                "-i {} -f f32le -ar {} -ac {} -i {} "
                "-c:v copy -c:a aac -b:a 256k -shortest -movflags +faststart {}",
                shellQuote(ffmpegBin),
                shellQuote(rawVideoPath.string()),
                sampleRate,
                channels,
                shellQuote(rawAudioPath.string()),
                shellQuote(config.outputPath.string())
            );
            int muxCode = std::system(muxCmd.c_str());
            std::filesystem::remove(rawAudioPath, ec);
            if (muxCode == 0 && std::filesystem::exists(config.outputPath)) {
                std::filesystem::remove(rawVideoPath, ec);
            } else {
                log::warn("Audio mux returned {}, keeping video-only file", muxCode);
                std::filesystem::rename(rawVideoPath, config.outputPath, ec);
            }
        } else {
            std::filesystem::rename(rawVideoPath, config.outputPath, ec);
        }
        result.success = std::filesystem::exists(config.outputPath);
        if (!result.success && result.errorMessage.empty()) {
            result.errorMessage = "Output video file was not created.";
        }
    } else {
        std::filesystem::remove(rawVideoPath, ec);
        std::filesystem::remove(rawAudioPath, ec);
    }

    auto endTime = std::chrono::steady_clock::now();
    result.elapsedSeconds = std::chrono::duration<double>(endTime - startTime).count();
    result.framesRendered = written;

    if (onFinished) {
        geode::queueInMainThread([cb = std::move(onFinished), result]() { cb(result); });
    }
}

} // namespace dashreplay
