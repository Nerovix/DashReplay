#include "OfflineRenderer.hpp"
#include "DSPRecorder.hpp"

#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/wait.h>
#include <thread>

using namespace geode::prelude;

namespace dashreplay {

namespace {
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

std::string readTailOfFile(std::filesystem::path const& path, size_t maxChars = 400) {
    std::ifstream in(path);
    if (!in.is_open()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string content = ss.str();
    while (!content.empty() && (content.back() == '\n' || content.back() == '\r' || content.back() == ' ')) {
        content.pop_back();
    }
    if (content.size() > maxChars) {
        content = "..." + content.substr(content.size() - maxChars);
    }
    return content;
}

int decodeExitCode(int rawStatus) {
    if (rawStatus < 0) return rawStatus;
    if (WIFEXITED(rawStatus)) return WEXITSTATUS(rawStatus);
    if (WIFSIGNALED(rawStatus)) return 128 + WTERMSIG(rawStatus);
    return rawStatus;
}
} // namespace

OfflineRenderer& OfflineRenderer::get() {
    static OfflineRenderer instance;
    return instance;
}

OfflineRenderer::~OfflineRenderer() {
    {
        std::lock_guard lock(m_frameMutex);
        m_cancelled = true;
        m_stopRequested.store(true, std::memory_order_release);
        m_active.store(false, std::memory_order_release);
        m_audioHandoffReady = true;
    }
    m_frameCV.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
}

bool OfflineRenderer::checkOutputDirWritable(std::filesystem::path const& dir, std::string& outError) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec || !std::filesystem::is_directory(dir, ec)) {
        outError = fmt::format("Export folder is not accessible:\n{}", dir.string());
        return false;
    }
    auto probe = dir / ".dashreplay_write_test.tmp";
    {
        std::ofstream test(probe, std::ios::binary | std::ios::trunc);
        if (!test.is_open()) {
            outError = fmt::format("Export folder is not writable:\n{}", dir.string());
            return false;
        }
    }
    std::filesystem::remove(probe, ec);
    return true;
}

void OfflineRenderer::setBetterVisualsDisabled(bool disabled) {
    auto* bv = Loader::get()->getLoadedMod("imes.bettervisuals");
    if (!bv || !bv->hasSetting("enabled")) return;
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

bool OfflineRenderer::createFBO(uint32_t w, uint32_t h) {
    m_width = w;
    m_height = h;
    GLint oldTex = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &m_oldRBO);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTex);

    glGenTextures(1, &m_texture);
    glBindTexture(GL_TEXTURE_2D, m_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    // Attach Depth + Stencil renderbuffer so CCClippingNode stencil masks render accurately!
    glGenRenderbuffers(1, &m_depthStencilRBO);
    glBindRenderbuffer(GL_RENDERBUFFER, m_depthStencilRBO);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, static_cast<GLsizei>(w), static_cast<GLsizei>(h));

    glGenFramebuffers(1, &m_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_texture, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, m_depthStencilRBO);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(oldTex));
    glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(m_oldRBO));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(m_oldFBO));

    if (status != GL_FRAMEBUFFER_COMPLETE) {
        log::error("DashReplay: FBO incomplete (status=0x{:X}) for {}x{}", status, w, h);
        destroyFBO();
        return false;
    }
    return true;
}

void OfflineRenderer::destroyFBO() {
    if (m_depthStencilRBO) {
        glDeleteRenderbuffers(1, &m_depthStencilRBO);
        m_depthStencilRBO = 0;
    }
    if (m_texture) {
        glDeleteTextures(1, &m_texture);
        m_texture = 0;
    }
    if (m_fbo) {
        glDeleteFramebuffers(1, &m_fbo);
        m_fbo = 0;
    }
}

bool OfflineRenderer::start(RenderConfig const& rawConfig, std::function<void(RenderResult)> onFinished) {
    if (m_active.load(std::memory_order_acquire)) return false;
    // A previous (e.g. cancelled warm-up) worker may still be flushing FFmpeg; wait for it.
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }

    // Enforce even dimensions required by yuv420p
    RenderConfig config = rawConfig;
    config.width = std::clamp(config.width, 640u, 3840u) & ~1u;
    config.height = std::clamp(config.height, 360u, 2160u) & ~1u;
    config.fps = std::clamp<uint16_t>(config.fps, 30, 240);

    std::string dirErr;
    if (!checkOutputDirWritable(config.outputPath.parent_path(), dirErr)) {
        log::error("DashReplay: {}", dirErr);
        DSPRecorder::get().stop();
        return false;
    }

    size_t bufSize = static_cast<size_t>(config.width) * config.height * 4;
    m_captureBuffer.assign(bufSize, 0);
    m_encodeBuffer.assign(bufSize, 0);

    // Temporarily disable Better Visuals so its 0.7x viewport scaling never crops our FBO!
    setBetterVisualsDisabled(true);

    if (!createFBO(config.width, config.height)) {
        setBetterVisualsDisabled(false);
        DSPRecorder::get().stop();
        return false;
    }

    DSPRecorder::get().start();

    {
        std::lock_guard lock(m_frameMutex);
        m_encodeBusy = false;
        m_cancelled = false;
        m_audioHandoffReady = false;
        m_audioHandoff.clear();
        m_finalCorrections = 0;
        m_finalMaxDriftPx = 0.0f;
        m_framesCaptured.store(0, std::memory_order_relaxed);
        m_stopRequested.store(false, std::memory_order_release);
        m_workerBusy.store(true, std::memory_order_release);
        m_active.store(true, std::memory_order_release);
    }

    m_workerThread = std::thread(&OfflineRenderer::workerLoop, this, config, std::move(onFinished));
    return true;
}

void OfflineRenderer::captureFrame(PlayLayer* playLayer, float renderTimeSeconds) {
    if (!m_active.load(std::memory_order_acquire) || !playLayer || !m_fbo) return;

    DSPRecorder::get().syncToRenderTime(renderTimeSeconds);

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

    GLint oldPackAlign = 4;
    GLboolean oldScissor = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_PACK_ALIGNMENT, &oldPackAlign);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);

    glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, static_cast<GLsizei>(m_width), static_cast<GLsizei>(m_height));
    glStencilMask(0xFF);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    // Render with 100% native unmodified 2D projection so GD 2.2 ShaderLayers & FBOs never invert!
    // Vertical flip from OpenGL bottom-up pixels is handled cleanly by FFmpeg's vflip filter.
    director->setProjection(kCCDirectorProjection2D);
    playLayer->visit();

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, static_cast<GLsizei>(m_width), static_cast<GLsizei>(m_height), GL_RGBA, GL_UNSIGNED_BYTE, m_captureBuffer.data());
    glPixelStorei(GL_PACK_ALIGNMENT, oldPackAlign);

    if (oldScissor) glEnable(GL_SCISSOR_TEST);
    else glDisable(GL_SCISSOR_TEST);

    // Restore original window viewport & scale
    glView->m_obScreenSize = origScreenSize;
    glView->m_obViewPortRect = origViewPort;
    glView->m_fScaleX = origScaleX;
    glView->m_fScaleY = origScaleY;
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(m_oldFBO));
    director->setViewport();

    // Double-buffered swap: wait only if FFmpeg is still busy with the previous frame,
    // then swap pointers in O(1) so OpenGL can immediately start rendering the next frame!
    {
        std::unique_lock lock(m_frameMutex);
        m_frameCV.wait(lock, [&] {
            return !m_encodeBusy || m_stopRequested.load(std::memory_order_acquire) || !m_active.load(std::memory_order_acquire);
        });
        if (m_stopRequested.load(std::memory_order_acquire) || !m_active.load(std::memory_order_acquire)) return;
        m_captureBuffer.swap(m_encodeBuffer);
        m_encodeBusy = true;
    }
    m_framesCaptured.fetch_add(1, std::memory_order_relaxed);
    m_frameCV.notify_one();
}

void OfflineRenderer::stop(bool cancelled, uint32_t desyncCorrections, float maxDriftPx) {
    // Main-thread-only! Always clean up FMOD, FBO, and Better Visuals even if m_active already went false.
    DSPRecorder::get().stop();
    auto audioSamples = DSPRecorder::get().takeData();
    int sr = DSPRecorder::get().sampleRate();
    int ch = DSPRecorder::get().channels();

    {
        std::lock_guard lock(m_frameMutex);
        if (!m_audioHandoffReady) {
            m_audioHandoff = std::move(audioSamples);
            m_audioSampleRate = sr;
            m_audioChannels = ch;
            m_audioHandoffReady = true;
            m_cancelled = cancelled;
            m_finalCorrections = desyncCorrections;
            m_finalMaxDriftPx = maxDriftPx;
        } else if (cancelled) {
            m_cancelled = true;
        }
        m_stopRequested.store(true, std::memory_order_release);
        m_active.store(false, std::memory_order_release);
    }
    m_frameCV.notify_all();

    destroyFBO();
    setBetterVisualsDisabled(false);

    if (auto* director = CCDirector::sharedDirector()) {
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
    auto logPath = config.outputPath;
    logPath += ".ffmpeg.log";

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
        "-vf vflip,scale=out_color_matrix=bt709:out_range=tv "
        "{} -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv -movflags +faststart {} 2>{}",
        shellQuote(ffmpegBin),
        config.width,
        config.height,
        config.fps,
        codecArgs,
        shellQuote(rawVideoPath.string()),
        shellQuote(logPath.string())
    );

    auto abortMainThread = [this]() {
        {
            std::lock_guard lock(m_frameMutex);
            m_encodeBusy = false;
            m_stopRequested.store(true, std::memory_order_release);
            m_active.store(false, std::memory_order_release);
        }
        m_frameCV.notify_all();
        geode::queueInMainThread([]() {
            OfflineRenderer::get().stop(true);
        });
    };

    FILE* pipe = popen(cmd.c_str(), "w");
    if (!pipe) {
        result.errorMessage = fmt::format("Failed to spawn ffmpeg ({}).", ffmpegBin);
        abortMainThread();
        m_workerBusy.store(false, std::memory_order_release);
        if (onFinished) {
            geode::queueInMainThread([cb = std::move(onFinished), result]() { cb(result); });
        }
        return;
    }

#ifdef F_SETNOSIGPIPE
    // Prevent SIGPIPE from killing Geometry Dash if FFmpeg exits early!
    fcntl(fileno(pipe), F_SETNOSIGPIPE, 1);
#endif

    uint64_t written = 0;
    const size_t frameBytes = static_cast<size_t>(config.width) * config.height * 4;
    while (true) {
        {
            std::unique_lock lock(m_frameMutex);
            m_frameCV.wait(lock, [&] { return m_encodeBusy || m_stopRequested.load(std::memory_order_acquire); });
            if (!m_encodeBusy && m_stopRequested.load(std::memory_order_acquire)) break;
        }

        size_t n = std::fwrite(m_encodeBuffer.data(), 1, frameBytes, pipe);
        if (n != frameBytes) {
            result.errorMessage = "FFmpeg pipe write interrupted (encoder exited early).";
            abortMainThread();
            break;
        }
        written++;

        bool shouldStop = false;
        {
            std::lock_guard lock(m_frameMutex);
            m_encodeBusy = false;
            shouldStop = m_stopRequested.load(std::memory_order_acquire);
        }
        m_frameCV.notify_one();

        if (shouldStop) break;
    }

    int closeCode = decodeExitCode(pclose(pipe));
    if (closeCode != 0) {
        std::string stderrTail = readTailOfFile(logPath);
        if (!stderrTail.empty()) {
            result.errorMessage = fmt::format("FFmpeg error (code {}): {}", closeCode, stderrTail);
        } else if (result.errorMessage.empty()) {
            result.errorMessage = fmt::format("FFmpeg video encoding exited with code {}.", closeCode);
        }
    }

    // Receive audio & stats snapshot handed off by main thread's stop() (worker NEVER touches FMOD!)
    std::vector<float> audioSamples;
    int sampleRate = 48000;
    int channels = 2;
    bool cancelled = false;
    {
        std::unique_lock lock(m_frameMutex);
        m_frameCV.wait_for(lock, std::chrono::seconds(3), [&] { return m_audioHandoffReady; });
        audioSamples = std::move(m_audioHandoff);
        sampleRate = m_audioSampleRate;
        channels = m_audioChannels;
        cancelled = m_cancelled;
        result.desyncCorrections = m_finalCorrections;
        result.maxDriftPx = m_finalMaxDriftPx;
    }

    std::error_code ec;
    result.cancelled = cancelled;
    if (!cancelled && result.errorMessage.empty() && written > 0) {
        if (!audioSamples.empty() && sampleRate > 0 && channels > 0) {
            {
                std::ofstream aout(rawAudioPath, std::ios::binary | std::ios::trunc);
                aout.write(reinterpret_cast<char const*>(audioSamples.data()), audioSamples.size() * sizeof(float));
            }
            // Apply transparent limiter so unbounded FMOD float32 peaks (>1.0) never hard-clip in AAC!
            std::string muxCmd = fmt::format(
                "{} -y -hide_banner -loglevel error "
                "-i {} -f f32le -ar {} -ac {} -i {} "
                "-c:v copy -af alimiter=limit=0.98:attack=1:release=50:level=disabled "
                "-c:a aac -b:a 256k -shortest -movflags +faststart {} 2>{}",
                shellQuote(ffmpegBin),
                shellQuote(rawVideoPath.string()),
                sampleRate,
                channels,
                shellQuote(rawAudioPath.string()),
                shellQuote(config.outputPath.string()),
                shellQuote(logPath.string())
            );
            int muxCode = decodeExitCode(std::system(muxCmd.c_str()));
            std::filesystem::remove(rawAudioPath, ec);
            if (muxCode == 0 && std::filesystem::exists(config.outputPath)) {
                std::filesystem::remove(rawVideoPath, ec);
            } else {
                log::warn("DashReplay: audio mux returned {} ({}), keeping video-only file", muxCode, readTailOfFile(logPath));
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
    std::filesystem::remove(logPath, ec);

    auto endTime = std::chrono::steady_clock::now();
    result.elapsedSeconds = std::chrono::duration<double>(endTime - startTime).count();
    result.framesRendered = written;

    m_workerBusy.store(false, std::memory_order_release);

    if (onFinished) {
        geode::queueInMainThread([cb = std::move(onFinished), result]() { cb(result); });
    }
}

} // namespace dashreplay
