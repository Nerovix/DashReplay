#include "ReplayManager.hpp"
#include "DSPRecorder.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <random>

using namespace geode::prelude;

namespace dashreplay {

namespace {
std::string sanitizeFilename(std::string const& name) {
    std::string out;
    for (char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == ' ') {
            out.push_back(c == ' ' ? '_' : c);
        }
    }
    if (out.empty()) out = "Level";
    return out;
}

std::string timestampNow() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmBuf{};
    localtime_r(&tt, &tmBuf);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d_%H-%M-%S", &tmBuf);
    return std::string(buf);
}

void deferQuitPlayLayer(PlayLayer* pl) {
    if (!pl) return;
    geode::queueInMainThread([plRef = Ref<PlayLayer>(pl)]() {
        if (PlayLayer::get() == plRef) {
            plRef->onQuit();
        }
    });
}

bool isCleanZeroPercentAttempt(PlayLayer* pl) {
    if (!pl) return false;
    return !pl->m_isPracticeMode &&
           !pl->m_isTestMode &&
           pl->m_startPosObject == nullptr &&
           pl->m_activatedCheckpoint == nullptr;
}
} // namespace

ReplayManager& ReplayManager::get() {
    static ReplayManager instance;
    return instance;
}

std::filesystem::path ReplayManager::resolveOutputDir() {
    auto configured = Mod::get()->getSettingValue<asp::fs::Path>("output-dir");
    if (!configured.empty()) {
        return std::filesystem::path(configured.c_str());
    }
    if (const char* home = std::getenv("HOME")) {
        return std::filesystem::path(home) / "Movies" / "GeometryDash" / "Replays";
    }
    return std::filesystem::path(Mod::get()->getSaveDir().c_str()) / "exports";
}

void ReplayManager::setCBFSoftDisabled(bool disabled) {
    auto* cbf = Loader::get()->getLoadedMod("syzzi.click_between_frames");
    if (!cbf) return;

    if (disabled && !m_cbfToggledByUs) {
        m_cbfWasSoftDisabled = cbf->getSettingValue<bool>("soft-toggle");
        cbf->setSettingValue<bool>("soft-toggle", true);
        m_cbfToggledByUs = true;
    } else if (!disabled && m_cbfToggledByUs) {
        cbf->setSettingValue<bool>("soft-toggle", m_cbfWasSoftDisabled);
        m_cbfToggledByUs = false;
    }
}

void ReplayManager::requestRenderForLevel(GJGameLevel* level, ReplayData replay, LevelInfoLayer* levelInfo) {
    if (!level) return;
    m_pendingReplay = std::move(replay);
    m_pendingMode = ManagerMode::Rendering;
    m_hasPendingTask = true;
    m_pendingAlert.reset();

    if (auto* pl = PlayLayer::get()) {
        pl->resetLevelFromStart();
    } else if (levelInfo) {
        levelInfo->onPlay(nullptr);
    } else {
        auto* scene = PlayLayer::scene(level, false);
        CCDirector::sharedDirector()->replaceScene(CCTransitionFade::create(0.3f, scene));
    }
}

void ReplayManager::requestVerifyForLevel(GJGameLevel* level, ReplayData replay, LevelInfoLayer* levelInfo) {
    if (!level) return;
    m_pendingReplay = std::move(replay);
    m_pendingMode = ManagerMode::Verifying;
    m_hasPendingTask = true;
    m_pendingAlert.reset();

    if (auto* pl = PlayLayer::get()) {
        pl->resetLevelFromStart();
    } else if (levelInfo) {
        levelInfo->onPlay(nullptr);
    } else {
        auto* scene = PlayLayer::scene(level, false);
        CCDirector::sharedDirector()->replaceScene(CCTransitionFade::create(0.3f, scene));
    }
}

void ReplayManager::presentAlert(std::string title, std::string body) {
    auto* dir = CCDirector::sharedDirector();
    auto* running = dir ? dir->getRunningScene() : nullptr;
    bool inTransition = running && (typeinfo_cast<CCTransitionScene*>(running) != nullptr);
    bool inPlayLayer = (PlayLayer::get() != nullptr);

    if (inTransition || inPlayLayer) {
        m_pendingAlert = std::make_pair(std::move(title), std::move(body));
        return;
    }

    m_pendingAlert.reset();
    FLAlertLayer::create(title.c_str(), body, "OK")->show();
}

void ReplayManager::showPendingAlertIfReady() {
    if (!m_pendingAlert) return;
    auto* dir = CCDirector::sharedDirector();
    auto* running = dir ? dir->getRunningScene() : nullptr;
    if (!running || typeinfo_cast<CCTransitionScene*>(running) != nullptr || PlayLayer::get() != nullptr) {
        return;
    }
    auto alert = std::move(*m_pendingAlert);
    m_pendingAlert.reset();
    FLAlertLayer::create(alert.first.c_str(), alert.second, "OK")->show();
}

bool ReplayManager::matchesPendingLevel(GJGameLevel* level) const {
    if (!level) return false;
    int32_t id = level->m_levelID.value();
    if (id != m_pendingReplay.levelID) return false;
    if (id <= 0 && std::string(level->m_levelName) != m_pendingReplay.levelName) return false;
    return true;
}

void ReplayManager::cancelActiveTask(PlayLayer* pl) {
    if (OfflineRenderer::get().isRendering()) {
        OfflineRenderer::get().stop(true, m_desyncCorrections, m_maxDriftPx);
    } else {
        // Always ensure FMOD master group is unpaused and DSP detached even if renderer failed to start
        DSPRecorder::get().stop();
    }
    setCBFSoftDisabled(false);
    m_mode = ManagerMode::Recording;
    m_hasPendingTask = false;
    m_renderHitComplete = false;
    m_wasPausedInReplay = false;
    m_renderTime = 0.0;
    m_postCompleteTime = 0.0;
    m_activeReplay.clear();
    m_stepIndex = 0;
    (void)pl;
}

void ReplayManager::onPlayLayerBeforeReset(PlayLayer* pl) {
    if (!pl || !pl->m_level) return;
    if (m_hasPendingTask && !matchesPendingLevel(pl->m_level)) {
        // Discard stale pending task from a different level
        m_hasPendingTask = false;
        return;
    }
    // Pause FMOD master group & attach DSP BEFORE PlayLayer::resetLevel() calls startMusic(),
    // so audio sample 0 aligns strictly with video frame 0 (zero head-start desync!).
    if (m_hasPendingTask && m_pendingMode == ManagerMode::Rendering) {
        DSPRecorder::get().prepareAndPauseBeforeMusic();
    }
}

void ReplayManager::onPlayLayerReset(PlayLayer* pl) {
    if (!pl || !pl->m_level) return;

    // If a render/verify task was queued for THIS level, activate it now!
    if (m_hasPendingTask) {
        if (!matchesPendingLevel(pl->m_level)) {
            m_hasPendingTask = false;
        } else {
            m_hasPendingTask = false;
            m_mode = m_pendingMode;
            m_activeReplay = std::move(m_pendingReplay);
            m_stepIndex = 0;
            m_stepAccumDt = 0.0f;
            m_inputCursor = 0;
            m_randomCursor = 0;
            m_anchorCursor = 0;
            m_maxDriftPx = 0.0f;
            m_anchorsChecked = 0;
            m_randomsReplayed = 0;
            m_desyncCorrections = 0;
            m_renderTime = 0.0;
            m_postCompleteTime = 0.0;
            m_renderHitComplete = false;
            m_wasPausedInReplay = false;
            std::memset(m_heldButtons, 0, sizeof(m_heldButtons));

            // Lock RNG seed to exact recorded value
            GameToolbox::fast_srand(m_activeReplay.rngSeed);

            // Temporarily pause live CBF input polling while our replay injects recorded substeps
            setCBFSoftDisabled(true);

            // Match verify/render frame clock to configured render-fps
            m_renderFps = static_cast<uint16_t>(std::clamp<int64_t>(Mod::get()->getSettingValue<int64_t>("render-fps"), 30, 240));

            if (m_mode == ManagerMode::Rendering) {
                RenderConfig cfg;
                cfg.width = static_cast<uint32_t>(std::clamp<int64_t>(Mod::get()->getSettingValue<int64_t>("render-width"), 640, 3840)) & ~1u;
                cfg.height = static_cast<uint32_t>(std::clamp<int64_t>(Mod::get()->getSettingValue<int64_t>("render-height"), 360, 2160)) & ~1u;
                cfg.fps = m_renderFps;
                cfg.bitrate = std::clamp<int64_t>(Mod::get()->getSettingValue<int64_t>("render-bitrate-mbps"), 8, 120) * 1'000'000LL;
                cfg.codec = Mod::get()->getSettingValue<std::string>("render-codec");
                double rawEndDelay = Mod::get()->getSettingValue<double>("end-delay-seconds");
                m_endDelaySeconds = std::isfinite(rawEndDelay) ? static_cast<float>(std::clamp(rawEndDelay, 0.5, 8.0)) : 2.5f;
                m_renderLevelName = pl->m_level->m_levelName;

                auto outDir = resolveOutputDir();
                auto fileName = fmt::format("{}_{}_{}p_{}fps.mp4",
                    sanitizeFilename(m_renderLevelName),
                    timestampNow(),
                    cfg.height,
                    cfg.fps);
                cfg.outputPath = outDir / fileName;

                bool started = OfflineRenderer::get().start(cfg, [this](RenderResult res) {
                    if (res.cancelled && res.errorMessage.empty()) {
                        return;
                    }
                    std::string body;
                    if (res.success) {
                        std::string guardNote = (res.desyncCorrections == 0)
                            ? "<cg>0 corrections (100% pure replay!)</c>"
                            : fmt::format("<cy>{} micro-corrections applied by Desync Guard</c>", res.desyncCorrections);
                        body = fmt::format(
                            "<cg>Video exported successfully!</c>\n\n"
                            "File: <cl>{}</c>\n"
                            "Frames: {} | Time: {:.1f}s\n"
                            "Max drift: {:.2f} px\n"
                            "Desync Guard: {}",
                            res.outputPath.string(),
                            res.framesRendered,
                            res.elapsedSeconds,
                            res.maxDriftPx,
                            guardNote
                        );
                    } else {
                        body = fmt::format("<cr>Export failed:</c>\n{}", res.errorMessage);
                    }
                    presentAlert("DashReplay Export", std::move(body));
                });

                if (!started) {
                    cancelActiveTask(pl);
                    presentAlert("DashReplay Export", "<cr>Could not start offline renderer.</c>\nCheck export folder permissions or wait for any previous export to finish.");
                    deferQuitPlayLayer(pl);
                }
            }
            return;
        }
    }

    // If we were already verifying/rendering and got reset unexpectedly (e.g. Pause -> Restart), stop cleanly
    if (m_mode == ManagerMode::Verifying) {
        finishVerification(pl, true);
        return;
    }
    if (m_mode == ManagerMode::Rendering) {
        finishRendering(pl, true);
        return;
    }

    // Standard live gameplay: save previous clean Normal 0%-start attempt >= 8% as Dry-Run clip
    if (!m_activeReplay.isPractice &&
        m_activeReplay.levelID == pl->m_level->m_levelID.value() &&
        m_activeReplay.inputs.size() >= 4 && m_activeReplay.maxPercent >= 8 && !m_activeReplay.isCompleted) {
        auto pPath = getPracticeReplayPath(m_activeReplay.levelID, m_activeReplay.levelName);
        auto existing = loadReplayFromFile(pPath);
        if (!existing || m_activeReplay.maxPercent >= existing->maxPercent) {
            m_activeReplay.totalSteps = m_stepIndex;
            m_activeReplay.durationSeconds = static_cast<float>(m_stepIndex) / 240.0f;
            saveReplayToFile(m_activeReplay, pPath);
        }
    }

    m_activeReplay.clear();
    m_activeReplay.levelID = pl->m_level->m_levelID.value();
    m_activeReplay.levelName = pl->m_level->m_levelName;
    if (auto* am = GJAccountManager::sharedState()) {
        m_activeReplay.author = am->m_username;
    }
    m_activeReplay.tps = 240.0f;
    m_activeReplay.isPractice = isCleanZeroPercentAttempt(pl) ? 0 : 1;
    m_activeReplay.recordedAtUnix = static_cast<int64_t>(std::time(nullptr));

    if (auto* cbf = Loader::get()->getLoadedMod("syzzi.click_between_frames")) {
        m_activeReplay.wasCBFActive = cbf->getSettingValue<bool>("soft-toggle") ? 0 : 1;
    }

    // Generate & lock a fresh deterministic RNG seed for this attempt so replay matches 100%
    std::random_device rd;
    uint64_t seed = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    if (seed == 0) seed = 0x9E3779B97F4A7C15ULL;
    GameToolbox::fast_srand(seed);
    m_activeReplay.rngSeed = seed;

    m_stepIndex = 0;
    m_stepAccumDt = 0.0f;
}

void ReplayManager::onPlayLayerComplete(PlayLayer* pl) {
    if (!pl || !pl->m_level) return;

    if (m_mode == ManagerMode::Recording) {
        if (!m_activeReplay.isPractice && isCleanZeroPercentAttempt(pl)) {
            m_activeReplay.isCompleted = 1;
            m_activeReplay.maxPercent = 100;
            m_activeReplay.totalSteps = m_stepIndex;
            m_activeReplay.durationSeconds = static_cast<float>(m_stepIndex) / 240.0f;
            auto path = getCompletionReplayPath(m_activeReplay.levelID, m_activeReplay.levelName);
            if (saveReplayToFile(m_activeReplay, path)) {
                log::info("DashReplay: saved completion replay for '{}' ({} inputs, {} randoms, {} anchors)",
                    m_activeReplay.levelName,
                    m_activeReplay.inputs.size(),
                    m_activeReplay.randoms.size(),
                    m_activeReplay.anchors.size());
            }
        }
    } else if (m_mode == ManagerMode::Verifying) {
        finishVerification(pl, false);
    } else if (m_mode == ManagerMode::Rendering) {
        m_renderHitComplete = true;
        m_postCompleteTime = 0.0;
    }
}

void ReplayManager::onPlayLayerDestroyPlayer(PlayLayer* pl, PlayerObject* player) {
    if (!pl || !player) return;
    if (m_mode == ManagerMode::Recording) {
        int pct = pl->getCurrentPercentInt();
        if (pct > m_activeReplay.maxPercent) {
            m_activeReplay.maxPercent = static_cast<uint8_t>(std::clamp(pct, 0, 100));
        }
    } else if (m_mode == ManagerMode::Verifying) {
        // Stop verification cleanly on death
        finishVerification(pl, true);
    } else if (m_mode == ManagerMode::Rendering) {
        // If replay unexpectedly dies during render despite Desync Guard, stop cleanly
        finishRendering(pl, true);
    }
}

void ReplayManager::onPlayLayerQuit(PlayLayer* pl) {
    if (m_mode == ManagerMode::Recording) {
        if (!m_activeReplay.isPractice && pl && pl->m_level &&
            m_activeReplay.levelID == pl->m_level->m_levelID.value() &&
            isCleanZeroPercentAttempt(pl) &&
            m_activeReplay.inputs.size() >= 4 && m_activeReplay.maxPercent >= 8 && !m_activeReplay.isCompleted) {
            auto pPath = getPracticeReplayPath(m_activeReplay.levelID, m_activeReplay.levelName);
            auto existing = loadReplayFromFile(pPath);
            if (!existing || m_activeReplay.maxPercent >= existing->maxPercent) {
                m_activeReplay.totalSteps = m_stepIndex;
                m_activeReplay.durationSeconds = static_cast<float>(m_stepIndex) / 240.0f;
                saveReplayToFile(m_activeReplay, pPath);
            }
        }
        m_activeReplay.clear();
        m_stepIndex = 0;
    } else if (m_mode == ManagerMode::Rendering || m_mode == ManagerMode::Verifying) {
        cancelActiveTask(pl);
    }
}

void ReplayManager::onTogglePracticeMode(bool practiceMode) {
    if (practiceMode && m_mode == ManagerMode::Recording) {
        m_activeReplay.isPractice = 1;
    }
}

void ReplayManager::onPhysicsStepBegin(GJBaseGameLayer* bgl, float dt) {
    m_stepIndex++;
    m_stepAccumDt = 0.0f;
    m_currentFullStepDt = (dt > 1e-6f) ? dt : (1.0f / 240.0f);

    if (m_mode == ManagerMode::Recording) {
        if (auto* pl = typeinfo_cast<PlayLayer*>(bgl)) {
            int pct = pl->getCurrentPercentInt();
            if (pct > m_activeReplay.maxPercent) {
                m_activeReplay.maxPercent = static_cast<uint8_t>(std::clamp(pct, 0, 100));
            }
        }
        // Record a lightweight physics anchor every 24 steps (~0.1s)
        if (m_stepIndex % 24 == 0) {
            recordPhysicsAnchor(bgl);
        }
    } else if (isReplaying()) {
        // CRITICAL ORDER: Check/correct start-of-step anchor STRICTLY BEFORE injecting inputs!
        // Otherwise an input-step anchor (recorded before handleButton with pre-jump yVel=0)
        // would overwrite a freshly triggered Robot/Cube jump velocity back to 0!
        checkOrCorrectAnchor(bgl);
        injectStepInputsAtBoundary(bgl, m_stepIndex, 0.001f);

        if (m_mode == ManagerMode::Verifying && m_activeReplay.totalSteps > 0) {
            if (!m_activeReplay.isCompleted && m_stepIndex >= m_activeReplay.totalSteps) {
                if (auto* pl = typeinfo_cast<PlayLayer*>(bgl)) {
                    finishVerification(pl, false);
                }
            } else if (m_activeReplay.isCompleted && m_stepIndex >= m_activeReplay.totalSteps + 240) {
                // Completion replay exceeded expected duration by >1s without hitting levelComplete -> desynced!
                if (auto* pl = typeinfo_cast<PlayLayer*>(bgl)) {
                    finishVerification(pl, true);
                }
            }
        } else if (m_mode == ManagerMode::Rendering && !m_renderHitComplete &&
                   m_activeReplay.totalSteps > 0 && m_stepIndex >= m_activeReplay.totalSteps + 240 * 15) {
            // Hard safety cap so a stuck/stalled render can never loop forever and fill disk
            if (auto* pl = typeinfo_cast<PlayLayer*>(bgl)) {
                finishRendering(pl, true);
            }
        }
    }
}

void ReplayManager::onPlayerSubstepAccumulate(PlayerObject* player, float stepDelta) {
    if (m_mode != ManagerMode::Recording) return;
    auto* bgl = GJBaseGameLayer::get();
    if (!bgl || player != bgl->m_player1) return;
    m_stepAccumDt += stepDelta;
}

void ReplayManager::onLiveButton(GJBaseGameLayer* bgl, bool down, int button, bool isPlayer1) {
    if (m_mode != ManagerMode::Recording || m_injectingInput) return;
    if (auto* pl = PlayLayer::get(); !pl || pl->m_isPaused) return;

    // PlayerObject::update(stepDelta) uses 60Hz-scaled units (0.25 per 240Hz step),
    // whereas GJBaseGameLayer::processCommands(dt) uses seconds (1/240 = 0.004167s).
    float subFrac = 0.0f;
    float fullStep60Hz = m_currentFullStepDt * 60.0f;
    if (fullStep60Hz > 1e-5f && m_stepAccumDt > 0.0f) {
        subFrac = std::clamp(m_stepAccumDt / fullStep60Hz, 0.0f, 0.999f);
    }

    InputEvent ev;
    ev.step = m_stepIndex;
    ev.subFrac = subFrac;
    ev.button = static_cast<uint8_t>(button);
    ev.down = down ? 1 : 0;
    ev.isPlayer1 = isPlayer1 ? 1 : 0;
    m_activeReplay.inputs.push_back(ev);
    // Note: Do NOT record mid-input anchors here — periodic start-of-step anchors in
    // onPhysicsStepBegin stay cleanly aligned with step boundaries and never store pre-jump yVel=0
    // on top of jump ticks.
    (void)bgl;
}

int ReplayManager::onRandomTrigger(RandTriggerGameObject* trigger, int originalResult) {
    if (m_mode == ManagerMode::Recording) {
        RandomEvent re;
        re.step = m_stepIndex;
        re.triggerUID = trigger ? trigger->m_uniqueID : 0;
        re.chosenGroupID = originalResult;
        m_activeReplay.randoms.push_back(re);
        return originalResult;
    }

    if (isReplaying() && m_randomCursor < m_activeReplay.randoms.size()) {
        auto const& rec = m_activeReplay.randoms[m_randomCursor++];
        m_randomsReplayed++;
        return rec.chosenGroupID;
    }
    return originalResult;
}

void ReplayManager::injectButtonTracked(GJBaseGameLayer* bgl, bool down, int button, bool isPlayer1) {
    int pIdx = isPlayer1 ? 0 : 1;
    if (button >= 0 && button < 4) {
        m_heldButtons[pIdx][button] = down;
    }
    m_injectingInput = true;
    bgl->handleButton(down, button, isPlayer1);
    m_injectingInput = false;
}

void ReplayManager::restoreHeldButtonsAfterResume(GJBaseGameLayer* bgl) {
    if (!bgl) return;
    // PlayLayer::pauseGame() calls releaseAllButtons() on both P1 and P2; re-assert any
    // button still supposed to be held by the replay so resuming mid-hold (especially in Dual)
    // never drops jumps or causes Desync Guard teleports!
    for (int pIdx = 0; pIdx < 2; ++pIdx) {
        bool isP1 = (pIdx == 0);
        for (int btn = 1; btn < 4; ++btn) {
            if (m_heldButtons[pIdx][btn]) {
                m_injectingInput = true;
                bgl->handleButton(true, btn, isP1);
                m_injectingInput = false;
            }
        }
    }
}

void ReplayManager::injectStepInputsAtBoundary(GJBaseGameLayer* bgl, uint32_t step, float maxSubFrac) {
    while (m_inputCursor < m_activeReplay.inputs.size()) {
        auto const& ev = m_activeReplay.inputs[m_inputCursor];
        if (ev.step > step) break;
        if (ev.step == step && ev.subFrac > maxSubFrac) break;

        m_inputCursor++;
        injectButtonTracked(bgl, ev.down != 0, static_cast<int>(ev.button), ev.isPlayer1 != 0);
    }
}

bool ReplayManager::handlePlayerReplayUpdate(PlayerObject* player, float stepDelta, std::function<void(float)> const& origUpdate) {
    if (!isReplaying() || m_splittingSubstep) return false;
    auto* bgl = GJBaseGameLayer::get();
    if (!bgl || player != bgl->m_player1) return false;

    // Check if there are mid-step (CBF sub-frame) inputs scheduled on m_stepIndex
    std::vector<InputEvent> midInputs;
    while (m_inputCursor < m_activeReplay.inputs.size()) {
        auto const& ev = m_activeReplay.inputs[m_inputCursor];
        if (ev.step > m_stepIndex) break;
        if (ev.step == m_stepIndex) {
            midInputs.push_back(ev);
            m_inputCursor++;
        } else {
            // Catch up any overdue input immediately
            m_inputCursor++;
            injectButtonTracked(bgl, ev.down != 0, static_cast<int>(ev.button), ev.isPlayer1 != 0);
        }
    }

    if (midInputs.empty()) return false;

    m_splittingSubstep = true;
    float elapsedFrac = 0.0f;
    for (auto const& ev : midInputs) {
        float targetFrac = std::clamp(ev.subFrac, elapsedFrac, 0.999f);
        float segFrac = targetFrac - elapsedFrac;
        if (segFrac > 1e-4f) {
            float subDt = stepDelta * segFrac;
            origUpdate(subDt);
            bgl->checkCollisions(player, subDt, true);
            player->updateRotation(subDt);
            elapsedFrac = targetFrac;
        }
        injectButtonTracked(bgl, ev.down != 0, static_cast<int>(ev.button), ev.isPlayer1 != 0);
    }

    float remFrac = std::max(1e-4f, 1.0f - elapsedFrac);
    origUpdate(stepDelta * remFrac);
    m_splittingSubstep = false;
    return true;
}

bool ReplayManager::handleSchedulerUpdate(float dt, std::function<void(float)> const& origUpdate) {
    if (m_inSchedulerStep) return false;

    auto* pl = PlayLayer::get();
    if (!pl) {
        // Guarantee pending alerts are delivered even when returning to LevelBrowserLayer / MenuLayer
        if (m_pendingAlert) {
            showPendingAlertIfReady();
        }
        return false;
    }

    if (m_mode != ManagerMode::Rendering && m_mode != ManagerMode::Verifying) {
        return false;
    }

    // Let scene transitions (e.g. CCTransitionFade entering PlayLayer) complete at real-time speed
    // instead of recording 40-60 frozen fade-in frames and shifting audio!
    auto* dir = CCDirector::sharedDirector();
    auto* running = dir ? dir->getRunningScene() : nullptr;
    if (running && typeinfo_cast<CCTransitionScene*>(running) != nullptr) {
        if (m_mode == ManagerMode::Rendering) {
            DSPRecorder::get().ensurePaused();
        }
        return false;
    }

    if (pl->m_isPaused) {
        m_wasPausedInReplay = true;
        return false;
    }
    if (m_wasPausedInReplay) {
        m_wasPausedInReplay = false;
        if (m_mode == ManagerMode::Rendering) {
            DSPRecorder::get().ensurePaused();
        }
        restoreHeldButtonsAfterResume(pl);
    }

    m_inSchedulerStep = true;
    float frameDt = 1.0f / static_cast<float>(std::max<uint16_t>(30, m_renderFps));

    if (m_mode == ManagerMode::Rendering) {
        // Advance the ENTIRE Cocos2d scheduler (physics + Robot/Spider animations + particles + shaders)
        // by the exact same offline frame delta so animations and gameplay stay 100% in sync!
        origUpdate(frameDt);

        if (m_mode == ManagerMode::Rendering && PlayLayer::get() == pl) {
            m_renderTime += frameDt;
            OfflineRenderer::get().captureFrame(pl, static_cast<float>(m_renderTime));

            if (m_renderHitComplete) {
                m_postCompleteTime += frameDt;
                if (m_postCompleteTime >= m_endDelaySeconds) {
                    finishRendering(pl, false);
                }
            }
        }
        m_inSchedulerStep = false;
        return true;
    }

    if (m_mode == ManagerMode::Verifying) {
        // Fast-forward dry-run using the exact same unified scheduler clock as Export Video
        int stepsPerRealFrame = (m_renderFps >= 120) ? 6 : 4;
        for (int i = 0; i < stepsPerRealFrame && m_mode == ManagerMode::Verifying; ++i) {
            if (PlayLayer::get() != pl || pl->m_isPaused) break;
            origUpdate(frameDt);
        }
        m_inSchedulerStep = false;
        return true;
    }

    m_inSchedulerStep = false;
    (void)dt;
    return false;
}

void ReplayManager::recordPhysicsAnchor(GJBaseGameLayer* bgl) {
    if (!bgl || !bgl->m_player1) return;
    PhysicsAnchor a;
    a.step = m_stepIndex;
    a.p1x = bgl->m_player1->m_position.x;
    a.p1y = bgl->m_player1->m_position.y;
    a.p1yVel = static_cast<float>(bgl->m_player1->m_yVelocity);
    a.p1rot = bgl->m_player1->getRotation();
    a.p1Flipped = bgl->m_player1->m_isUpsideDown ? 1 : 0;
    a.isDual = bgl->m_gameState.m_isDualMode ? 1 : 0;
    if (a.isDual && bgl->m_player2) {
        a.p2x = bgl->m_player2->m_position.x;
        a.p2y = bgl->m_player2->m_position.y;
        a.p2yVel = static_cast<float>(bgl->m_player2->m_yVelocity);
        a.p2rot = bgl->m_player2->getRotation();
        a.p2Flipped = bgl->m_player2->m_isUpsideDown ? 1 : 0;
    }
    m_activeReplay.anchors.push_back(a);
}

void ReplayManager::checkOrCorrectAnchor(GJBaseGameLayer* bgl) {
    if (!bgl || !bgl->m_player1) return;

    while (m_anchorCursor < m_activeReplay.anchors.size() &&
           m_activeReplay.anchors[m_anchorCursor].step < m_stepIndex) {
        m_anchorCursor++;
    }
    if (m_anchorCursor >= m_activeReplay.anchors.size()) return;
    auto const& a = m_activeReplay.anchors[m_anchorCursor];
    if (a.step != m_stepIndex) return;
    m_anchorCursor++;

    float dx = bgl->m_player1->m_position.x - a.p1x;
    float dy = bgl->m_player1->m_position.y - a.p1y;
    float drift = std::hypot(dx, dy);
    float p2Drift = 0.0f;
    bool dualActive = a.isDual && bgl->m_gameState.m_isDualMode && bgl->m_player2;
    if (dualActive) {
        p2Drift = std::hypot(bgl->m_player2->m_position.x - a.p2x, bgl->m_player2->m_position.y - a.p2y);
        if (p2Drift > drift) drift = p2Drift;
    }
    if (drift > m_maxDriftPx) m_maxDriftPx = drift;
    m_anchorsChecked++;

    // Desync Guard only intervenes on genuine divergence (> 6.0 px), never on harmless sub-pixel
    // jitter, so Robot/Cube trails stay 100% smooth without micro-snap sawtooths!
    if (isReplaying() &&
        Mod::get()->getSettingValue<bool>("desync-guard") &&
        drift > 6.0f) {
        if (std::hypot(dx, dy) > 6.0f) {
            bgl->m_player1->m_position.x = a.p1x;
            bgl->m_player1->m_position.y = a.p1y;
            bgl->m_player1->setPosition({a.p1x, a.p1y});
            if (!(bgl->m_player1->m_wasRobotJump && std::abs(bgl->m_player1->m_yVelocity) > 1.0 && std::abs(a.p1yVel) < 0.01f)) {
                bgl->m_player1->m_yVelocity = a.p1yVel;
            }
            bgl->m_player1->setRotation(a.p1rot);
        }
        if (dualActive && p2Drift > 6.0f) {
            bgl->m_player2->m_position.x = a.p2x;
            bgl->m_player2->m_position.y = a.p2y;
            bgl->m_player2->setPosition({a.p2x, a.p2y});
            if (!(bgl->m_player2->m_wasRobotJump && std::abs(bgl->m_player2->m_yVelocity) > 1.0 && std::abs(a.p2yVel) < 0.01f)) {
                bgl->m_player2->m_yVelocity = a.p2yVel;
            }
            bgl->m_player2->setRotation(a.p2rot);
        }
        m_desyncCorrections++;
    }
}

void ReplayManager::finishVerification(PlayLayer* pl, bool died) {
    VerifySummary s;
    s.completedReplay = !died;
    s.diedEarly = died;
    s.maxDriftPx = m_maxDriftPx;
    s.anchorsChecked = m_anchorsChecked;
    s.randomsReplayed = m_randomsReplayed;
    s.stepsReplayed = m_stepIndex;
    s.totalExpectedSteps = m_activeReplay.totalSteps;

    bool wasCBF = (m_activeReplay.wasCBFActive != 0);
    setCBFSoftDisabled(false);
    m_mode = ManagerMode::Recording;
    m_wasPausedInReplay = false;
    m_activeReplay.clear();
    m_stepIndex = 0;

    std::string verdict;
    if (!died && m_desyncCorrections == 0 && s.maxDriftPx < 0.5f) {
        verdict = "<cg>PASS — 100% Pure Deterministic! (0 corrections)</c>";
    } else if (!died) {
        verdict = fmt::format(
            "<cg>PASS — Export Video Ready!</c>\n<cy>(Desync Guard applied {} micro-corrections)</c>",
            m_desyncCorrections
        );
    } else {
        verdict = "<cr>FAILED — Desynced before end! Recommend DashRec backup</c>";
    }

    std::string body = fmt::format(
        "{}\n\n"
        "Steps verified: {} / {}\n"
        "Max drift: <cy>{:.2f} px</c> ({} anchors)\n"
        "Desync Guard corrections: {}\n"
        "Random triggers locked: {} | CBF: {}",
        verdict,
        s.stepsReplayed, s.totalExpectedSteps,
        s.maxDriftPx, s.anchorsChecked,
        m_desyncCorrections,
        s.randomsReplayed,
        wasCBF ? "Yes" : "No"
    );

    // Queue alert BEFORE deferred pl->onQuit() so it appears cleanly once LevelInfoLayer finishes fading in
    m_pendingAlert = std::make_pair(std::string("DashReplay Dry-Run Verification"), std::move(body));

    if (pl) {
        deferQuitPlayLayer(pl);
    } else {
        showPendingAlertIfReady();
    }
}

void ReplayManager::finishRendering(PlayLayer* pl, bool diedEarly) {
    OfflineRenderer::get().stop(diedEarly, m_desyncCorrections, m_maxDriftPx);
    setCBFSoftDisabled(false);
    m_mode = ManagerMode::Recording;
    m_renderHitComplete = false;
    m_wasPausedInReplay = false;
    uint32_t deathStep = m_stepIndex;
    m_activeReplay.clear();
    m_stepIndex = 0;
    if (diedEarly) {
        log::warn("DashReplay: offline render ended early at step {}", deathStep);
        presentAlert("DashReplay Export", fmt::format("<cr>Export aborted:</c>\nReplay desynced or was restarted at step {}.", deathStep));
    }
    if (pl) {
        deferQuitPlayLayer(pl);
    }
}

} // namespace dashreplay
