#include "ReplayManager.hpp"
#include "DSPRecorder.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <matjson.hpp>
#include <random>
#include <sstream>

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

bool isPlatformerLevel(PlayLayer* pl) {
    return pl && pl->m_level && pl->m_level->isPlatformer();
}

bool hasActivePlatformerCheckpoint(PlayLayer* pl) {
    return isPlatformerLevel(pl) &&
           !pl->m_isPracticeMode &&
           pl->m_checkpointArray &&
           pl->m_checkpointArray->count() > 0;
}

bool isCleanZeroPercentAttempt(PlayLayer* pl) {
    if (!pl) return false;
    if (isPlatformerLevel(pl)) {
        return !pl->m_isPracticeMode &&
               !pl->m_isTestMode &&
               pl->m_startPosObject == nullptr;
    }
    return !pl->m_isPracticeMode &&
           !pl->m_isTestMode &&
           pl->m_startPosObject == nullptr &&
           pl->m_activatedCheckpoint == nullptr;
}

uint64_t generateFreshSeed() {
    std::random_device rd;
    uint64_t seed = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    if (seed == 0) seed = 0x9E3779B97F4A7C15ULL;
    return seed;
}

uint64_t fnv1a64(std::string const& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

bool queueItemMatches(RenderQueueItem const& item, int32_t levelID, std::string const& levelName) {
    if (item.levelID != levelID) return false;
    if (levelID <= 0) return item.levelName == levelName;
    return true;
}

std::filesystem::path getRenderQueueFilePath() {
    return std::filesystem::path(Mod::get()->getSaveDir().c_str()) / "render_queue.json";
}

std::filesystem::path getLevelCachePath(int32_t levelID, std::string const& levelName) {
    auto comp = getCompletionReplayPath(levelID, levelName);
    auto s = comp.string();
    const std::string suffix = "_completion.drp";
    if (s.size() > suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0) {
        s.replace(s.size() - suffix.size(), suffix.size(), "_level.json");
        return std::filesystem::path(s);
    }
    return comp.parent_path() / (comp.stem().string() + "_level.json");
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
    m_warmupRetries = 0;
    m_restoreAttemptState = true;
    m_pendingAlert.reset();

    // If a Platformer level currently has an active plat save, calling LevelInfoLayer::onPlay
    // triggers GD's "Resume / Restart?" popup instead of entering PlayLayer directly.
    bool hasPlatSave = level->isPlatformer() && !std::string(level->m_platformerSave).empty();

    if (auto* pl = PlayLayer::get()) {
        pl->resetLevelFromStart();
    } else if (levelInfo && !hasPlatSave) {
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
    m_warmupRetries = 0;
    m_restoreAttemptState = true;
    m_pendingAlert.reset();

    bool hasPlatSave = level->isPlatformer() && !std::string(level->m_platformerSave).empty();

    if (auto* pl = PlayLayer::get()) {
        pl->resetLevelFromStart();
    } else if (levelInfo && !hasPlatSave) {
        levelInfo->onPlay(nullptr);
    } else {
        auto* scene = PlayLayer::scene(level, false);
        CCDirector::sharedDirector()->replaceScene(CCTransitionFade::create(0.3f, scene));
    }
}

bool ReplayManager::shouldSkipPersistentCheckpointLoad(PlayLayer* pl) const {
    if (!pl || !pl->m_level) return false;
    if (isReplaying()) return true;
    return m_hasPendingTask && matchesPendingLevel(pl->m_level);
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
    bool wasRendering = OfflineRenderer::get().isRendering();
    if (m_queueRunning && m_mode == ManagerMode::Rendering) {
        m_queueUserCancelled = true;
    }
    if (wasRendering) {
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
    if (m_queueRunning && !wasRendering) {
        finishRenderQueue(true);
    }
    (void)pl;
}

void ReplayManager::onPlayLayerBeforeReset(PlayLayer* pl) {
    if (!pl || !pl->m_level) return;
    if (m_inSilentCheckpointSync) return;

    if (m_hasPendingTask && !matchesPendingLevel(pl->m_level)) {
        // Discard stale pending task from a different level (and never leave queue stuck running!)
        log::warn("DashReplay: pending replay for '{}' (id={}) did not match opened level '{}' (id={}); clearing task",
            m_pendingReplay.levelName, m_pendingReplay.levelID,
            pl->m_level->m_levelName, pl->m_level->m_levelID.value());
        m_hasPendingTask = false;
        if (m_queueRunning) {
            finishRenderQueue(true);
        }
    }

    if (m_hasPendingTask) {
        m_randActivations.clear();
        // Replay: reuse the exact recorded attempt seed so per-trigger RNG matches 1:1
        m_attemptSeed = m_pendingReplay.rngSeed;
        m_perTriggerRng = (m_pendingReplay.flags & kReplayFlagPerTriggerRng) != 0;
        if (m_restoreAttemptState && m_warmupRetries == 0) {
            restoreAttemptStateBeforeReset(pl);
        }
        // Pause FMOD master group & attach DSP BEFORE PlayLayer::resetLevel() calls startMusic(),
        // so audio sample 0 aligns strictly with video frame 0 (zero head-start desync!).
        if (m_pendingMode == ManagerMode::Rendering) {
            DSPRecorder::get().prepareAndPauseBeforeMusic();
        }
        return;
    }

    if (m_mode == ManagerMode::Recording) {
        if (hasActivePlatformerCheckpoint(pl) && m_platMark.valid && m_platMark.fromOrigin) {
            // Platformer checkpoint respawn: keep watermarked random-trigger activation counts
            // and mint a fresh deterministic RNG seed for the winning segment after this checkpoint.
            m_randActivations = m_platMark.randActivations;
            m_attemptSeed = generateFreshSeed();
            m_perTriggerRng = true;
            return;
        }
        // Live play fresh start: fresh random seed for the upcoming attempt (also drives per-trigger RNG)
        m_randActivations.clear();
        m_attemptSeed = generateFreshSeed();
        m_perTriggerRng = true;
    }
}

void ReplayManager::onPlayLayerReset(PlayLayer* pl) {
    if (!pl || !pl->m_level) return;
    if (m_inSilentCheckpointSync) return;
    m_lastAttemptSavedCompletion = false;

    // If a render/verify task was queued for THIS level, activate it now!
    if (m_hasPendingTask) {
        if (!matchesPendingLevel(pl->m_level)) {
            m_hasPendingTask = false;
        } else {
            m_hasPendingTask = false;
            m_mode = m_pendingMode;
            m_activeReplay = std::move(m_pendingReplay);
            m_platMark = {};
            m_stepIndex = 0;
            m_stepAccumDt = 0.0f;
            m_inputCursor = 0;
            m_randomCursor = 0;
            m_anchorCursor = 0;
            m_stepScaleCursor = 0;
            m_spliceCursor = 0;
            m_inVanillaHalfTick = false;
            m_hadInputThisStep = false;
            m_inSilentCheckpointSync = false;
            m_deathStep = 0;
            m_useSubstepReplay = (m_activeReplay.wasCBFActive != 0);
            if (!m_useSubstepReplay && (m_activeReplay.flags & kReplayFlagTrueSubstepPos)) {
                for (auto const& ev : m_activeReplay.inputs) {
                    if (ev.subFrac > 0.001f && ev.subFrac < 0.99f) {
                        m_useSubstepReplay = true;
                        break;
                    }
                }
            }
            m_maxDriftPx = 0.0f;
            m_anchorsChecked = 0;
            m_randomsReplayed = 0;
            m_desyncCorrections = 0;
            m_renderTime = 0.0;
            m_postCompleteTime = 0.0;
            m_renderHitComplete = false;
            m_wasPausedInReplay = false;
            m_driftLogLines = 0;
            m_softCorrections = 0;
            m_driftLogReset = true;
            m_lastInjStep = 0;
            m_lastInjDown = -1;
            m_cbfMidStep = false;
            m_cbfP1Split = false;
            m_cbfP2Split = false;
            m_cbfP2Handled = false;
            std::memset(m_heldButtons, 0, sizeof(m_heldButtons));

            // Make sure level state (Attempts counter / persistent items) matches the recorded attempt
            if (m_restoreAttemptState && m_warmupRetries == 0) {
                verifyAttemptStateAfterReset(pl);
            } else {
                m_restoreLog = fmt::format("warm-up #{} (natural attempt {})", m_warmupRetries, pl->m_attempts);
            }

            // Lock RNG seed to exact recorded value
            if (m_attemptSeed == 0) m_attemptSeed = m_activeReplay.rngSeed;
            GameToolbox::fast_srand(m_attemptSeed);

            // Force-disable vanilla click-between-steps so only recorded inputs drive sub-steps
            pl->m_clickBetweenSteps = false;

            log::info("DashReplay: {} '{}' (CBF={}, inputs={}, splices={}, v2state={}, perTriggerRng={}, attempt={}, {})",
                m_mode == ManagerMode::Rendering ? "export" : "dry-run",
                m_activeReplay.levelName,
                m_activeReplay.wasCBFActive,
                m_activeReplay.inputs.size(),
                m_activeReplay.checkpoints.size(),
                (m_activeReplay.flags & kReplayFlagHasAttemptState) ? 1 : 0,
                m_perTriggerRng ? 1 : 0,
                pl->m_attempts,
                m_restoreLog);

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

                uint64_t sessionId = ++m_renderSessionId;
                std::string levelNameCopy = m_renderLevelName;
                int32_t levelIDCopy = m_activeReplay.levelID;
                m_queueItemFinalizing = false;
                m_queueItemDesyncAborted = false;
                m_queueUserCancelled = false;

                bool started = OfflineRenderer::get().start(cfg, [this, sessionId, levelNameCopy, levelIDCopy](RenderResult res) {
                    if (sessionId != m_renderSessionId) {
                        // Stale callback from a discarded warm-up retry attempt; ignore cleanly
                        return;
                    }

                    m_queueItemFinalizing = false;

                    if (m_queueRunning) {
                        if (m_queueUserCancelled) {
                            m_queueUserCancelled = false;
                            finishRenderQueue(true);
                            return;
                        }
                        if (m_queueItemDesyncAborted) {
                            m_queueItemDesyncAborted = false;
                            m_queueWaitingToLaunchNext = true;
                            m_queueLaunchDelay = 0.35f;
                            return;
                        }
                        if (res.success) {
                            appendHistory("export", "success", fmt::format("\"frames\":{},\"secs\":{:.1f},\"drift\":{:.2f},\"corr\":{},\"queue\":1",
                                res.framesRendered, res.elapsedSeconds, res.maxDriftPx, res.desyncCorrections));
                            popActiveQueueItem();
                            m_queueResults.push_back({
                                levelNameCopy,
                                true,
                                fmt::format("{:.1f}s | {} corr", res.elapsedSeconds, res.desyncCorrections)
                            });
                            m_queueProcessed++;
                            m_queueWaitingToLaunchNext = true;
                            m_queueLaunchDelay = 0.35f;
                            return;
                        }
                        if (res.cancelled && res.errorMessage.empty()) {
                            finishRenderQueue(true);
                            return;
                        }
                        std::string errMsg = res.errorMessage.empty() ? "Render failed" : res.errorMessage;
                        appendHistory("export", "error", fmt::format("\"msg\":\"{}\",\"queue\":1", errMsg));
                        popActiveQueueItem();
                        m_queueResults.push_back({levelNameCopy, false, errMsg});
                        m_queueProcessed++;
                        m_queueWaitingToLaunchNext = true;
                        m_queueLaunchDelay = 0.35f;
                        return;
                    }

                    if (res.cancelled && res.errorMessage.empty()) {
                        return;
                    }
                    std::string body;
                    if (res.success) {
                        // Also remove from Render Queue if this level happened to be queued
                        dequeueLevel(levelIDCopy, levelNameCopy);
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
                        appendHistory("export", "success", fmt::format("\"frames\":{},\"secs\":{:.1f},\"drift\":{:.2f},\"corr\":{}",
                            res.framesRendered, res.elapsedSeconds, res.maxDriftPx, res.desyncCorrections));
                    } else {
                        body = fmt::format("<cr>Export failed:</c>\n{}", res.errorMessage);
                        appendHistory("export", "error", fmt::format("\"msg\":\"{}\"", res.errorMessage));
                    }
                    presentAlert("DashReplay Export", std::move(body));
                });

                if (!started) {
                    if (m_queueRunning) {
                        ++m_renderSessionId;
                        popActiveQueueItem();
                        m_queueResults.push_back({levelNameCopy, false, "Could not start offline renderer"});
                        m_queueProcessed++;
                        setCBFSoftDisabled(false);
                        m_mode = ManagerMode::Recording;
                        m_hasPendingTask = false;
                        m_activeReplay.clear();
                        m_stepIndex = 0;
                        m_queueWaitingToLaunchNext = true;
                        m_queueLaunchDelay = 0.35f;
                        deferQuitPlayLayer(pl);
                    } else {
                        cancelActiveTask(pl);
                        presentAlert("DashReplay Export", "<cr>Could not start offline renderer.</c>\nCheck export folder permissions or wait for any previous export to finish.");
                        deferQuitPlayLayer(pl);
                    }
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

    // Platformer Normal Mode checkpoint respawn: roll back to the active checkpoint watermark,
    // discarding all failed attempts since that checkpoint while keeping earlier segments intact!
    if (hasActivePlatformerCheckpoint(pl)) {
        CheckpointObject* cp = pl->getLastCheckpoint();
        if (cp &&
            m_platMark.valid &&
            m_platMark.fromOrigin &&
            m_activeReplay.levelID == pl->m_level->m_levelID.value() &&
            m_platMark.checkpointUID == cp->m_uniqueID) {
            applyPlatformerCheckpointRollback(pl, cp);
            return;
        }
        // Active checkpoint has no verified 0%-origin history (e.g. a legacy plat save from before
        // DashReplay v1.6.0): do not save a half-replay as a full completion.
        log::warn("DashReplay: platformer respawn at cp uid={} has no 0%-origin watermark (valid={}, fromOrigin={}, markUid={}); recording paused for this run",
            cp ? cp->m_uniqueID : 0, m_platMark.valid, m_platMark.fromOrigin, m_platMark.checkpointUID);
        m_platMark = {};
        m_platMark.fromOrigin = false;
        m_activeReplay.clear();
        m_activeReplay.isPractice = 1;
        m_stepIndex = 0;
        m_deathStep = 0;
        return;
    }

    // Standard live gameplay fresh start from 0%: save previous attempt as Dry-Run clip if better
    savePracticeClipIfBetter(pl);

    m_activeReplay.clear();
    m_platMark = {};
    m_activeReplay.levelID = pl->m_level->m_levelID.value();
    m_activeReplay.levelName = pl->m_level->m_levelName;
    if (auto* am = GJAccountManager::sharedState()) {
        m_activeReplay.author = am->m_username;
    }
    m_activeReplay.tps = 240.0f;
    bool cleanStart = isCleanZeroPercentAttempt(pl);
    m_activeReplay.isPractice = cleanStart ? 0 : 1;
    m_activeReplay.recordedAtUnix = static_cast<int64_t>(std::time(nullptr));

    if (isPlatformerLevel(pl)) {
        m_activeReplay.flags |= kReplayFlagPlatformer;
        m_platMark.fromOrigin = cleanStart;
    }

    if (auto* cbf = Loader::get()->getLoadedMod("syzzi.click_between_frames")) {
        m_activeReplay.wasCBFActive = cbf->getSettingValue<bool>("soft-toggle") ? 0 : 1;
    }

    // Deterministic attempt seed (generated in onPlayLayerBeforeReset) + level-state snapshot
    if (m_attemptSeed == 0) {
        m_attemptSeed = generateFreshSeed();
        m_perTriggerRng = true;
    }
    GameToolbox::fast_srand(m_attemptSeed);
    m_activeReplay.rngSeed = m_attemptSeed;
    m_activeReplay.flags |= kReplayFlagTrueSubstepPos | kReplayFlagHasStepScales;
    if (m_perTriggerRng) m_activeReplay.flags |= kReplayFlagPerTriggerRng;
    captureAttemptState(pl);

    m_stepIndex = 0;
    m_stepAccumDt = 0.0f;
    m_inVanillaHalfTick = false;
    m_hadInputThisStep = false;
    m_deathStep = 0;
}

void ReplayManager::recordCurrentlyHeldButtonsAfterRespawn(PlayLayer* pl, uint32_t targetStep) {
    if (!pl) return;
    auto emitHeld = [&](PlayerObject* p, bool isP1) {
        if (!p) return;
        bool held[4] = {false, false, false, false};
        for (int btn = 1; btn <= 3; ++btn) {
            auto it = p->m_holdingButtons.find(btn);
            if (it != p->m_holdingButtons.end() && it->second) {
                held[btn] = true;
            }
        }
        if (p->m_holdingLeft) held[2] = true;
        if (p->m_holdingRight) held[3] = true;
        for (int btn = 1; btn <= 3; ++btn) {
            if (held[btn]) {
                InputEvent ev;
                ev.step = targetStep;
                ev.subFrac = 0.0f;
                ev.button = static_cast<uint8_t>(btn);
                ev.down = 1;
                ev.isPlayer1 = isP1 ? 1 : 0;
                m_activeReplay.inputs.push_back(ev);
            }
        }
    };
    emitHeld(pl->m_player1, true);
    if (pl->m_gameState.m_isDualMode) {
        emitHeld(pl->m_player2, false);
    }
}

void ReplayManager::applyPlatformerCheckpointRollback(PlayLayer* pl, CheckpointObject* cp) {
    if (!pl || !cp || !m_platMark.valid) return;

    // Discard all inputs / randoms / anchors / stepScales from the failed attempt after this CP
    if (m_activeReplay.inputs.size() > m_platMark.inputCount) {
        m_activeReplay.inputs.resize(m_platMark.inputCount);
    }
    if (m_activeReplay.randoms.size() > m_platMark.randomCount) {
        m_activeReplay.randoms.resize(m_platMark.randomCount);
    }
    if (m_activeReplay.anchors.size() > m_platMark.anchorCount) {
        m_activeReplay.anchors.resize(m_platMark.anchorCount);
    }
    if (m_activeReplay.stepScales.size() > m_platMark.stepScaleCount) {
        m_activeReplay.stepScales.resize(m_platMark.stepScaleCount);
    }
    if (m_activeReplay.checkpoints.size() > m_platMark.spliceCount) {
        m_activeReplay.checkpoints.resize(m_platMark.spliceCount);
    }

    if (m_attemptSeed == 0) {
        m_attemptSeed = generateFreshSeed();
    }
    GameToolbox::fast_srand(m_attemptSeed);

    CheckpointSpliceEvent ev;
    ev.step = m_platMark.step;
    ev.checkpointUID = cp->m_uniqueID;
    ev.segmentSeed = m_attemptSeed;
    m_activeReplay.checkpoints.push_back(ev);

    m_platMark.respawnedHere = true;
    m_platMark.activeSegmentSeed = m_attemptSeed;
    m_randActivations = m_platMark.randActivations;

    m_stepIndex = m_platMark.step;
    m_stepAccumDt = 0.0f;
    m_inVanillaHalfTick = false;
    m_hadInputThisStep = false;
    m_deathStep = 0;

    // If GD itself re-engaged a held button inside loadFromCheckpoint(), capture it cleanly on tick step+1
    recordCurrentlyHeldButtonsAfterRespawn(pl, m_stepIndex + 1);

    log::info("DashReplay: platformer rolled back to CP uid={} at step {} (kept {} inputs, {} splices)",
        cp->m_uniqueID, m_stepIndex, m_activeReplay.inputs.size(), m_activeReplay.checkpoints.size());
}

void ReplayManager::performSilentCheckpointSync(PlayLayer* pl, CheckpointSpliceEvent const& sp) {
    if (!pl) return;
    int savedAttempts = pl->m_attempts;
    m_spliceCursor++;

    // Set the post-checkpoint RNG seed BEFORE pl->resetLevel() so any random trigger fired
    // during checkpoint respawn (respawnID / Event #64) uses the exact same seed as live play.
    m_attemptSeed = (sp.segmentSeed != 0) ? sp.segmentSeed : m_activeReplay.rngSeed;
    GameToolbox::fast_srand(m_attemptSeed);

    bool prevSync = m_inSilentCheckpointSync;
    m_inSilentCheckpointSync = true;
    pl->resetLevel();
    m_inSilentCheckpointSync = prevSync;

    pl->m_attempts = savedAttempts;
    if (pl->m_attemptLabel) {
        pl->m_attemptLabel->setVisible(false);
    }

    GameToolbox::fast_srand(m_attemptSeed);
    pl->m_clickBetweenSteps = false;

    if (m_mode == ManagerMode::Rendering) {
        DSPRecorder::get().ensurePaused();
    }

    // Align step clock and cursors strictly to the checkpoint boundary (post-splice events start at sp.step + 1)
    m_stepIndex = sp.step;
    m_stepAccumDt = 0.0f;
    m_cbfMidStep = false;
    m_cbfP1Split = false;
    m_cbfP2Split = false;
    m_cbfP2Handled = false;
    std::memset(m_heldButtons, 0, sizeof(m_heldButtons));

    while (m_inputCursor < m_activeReplay.inputs.size() && m_activeReplay.inputs[m_inputCursor].step <= sp.step) {
        m_inputCursor++;
    }
    while (m_randomCursor < m_activeReplay.randoms.size() && m_activeReplay.randoms[m_randomCursor].step <= sp.step) {
        m_randomCursor++;
    }
    while (m_anchorCursor < m_activeReplay.anchors.size() && m_activeReplay.anchors[m_anchorCursor].step <= sp.step) {
        m_anchorCursor++;
    }
    while (m_stepScaleCursor < m_activeReplay.stepScales.size() && m_activeReplay.stepScales[m_stepScaleCursor].step <= sp.step) {
        m_stepScaleCursor++;
    }

    log::info("DashReplay: silent platformer checkpoint sync #{}/{} at step {} (uid={})",
        m_spliceCursor, m_activeReplay.checkpoints.size(), sp.step, sp.checkpointUID);
}

void ReplayManager::onPlayLayerProcessCheckpoints(PlayLayer* pl, CheckpointObject* prevCP, CheckpointGameObject* activating) {
    if (!pl || !pl->m_level || !isPlatformerLevel(pl)) return;

    if (m_mode == ManagerMode::Recording) {
        if (pl->m_isPracticeMode || pl->m_isTestMode || !m_platMark.fromOrigin || m_deathStep > 0) return;
        CheckpointObject* newCP = pl->getLastCheckpoint();
        if (activating != nullptr && newCP && newCP != prevCP) {
            m_platMark.valid = true;
            m_platMark.step = m_stepIndex;
            m_platMark.checkpointUID = newCP->m_uniqueID;
            m_platMark.inputCount = m_activeReplay.inputs.size();
            m_platMark.randomCount = m_activeReplay.randoms.size();
            m_platMark.anchorCount = m_activeReplay.anchors.size();
            m_platMark.stepScaleCount = m_activeReplay.stepScales.size();
            m_platMark.spliceCount = m_activeReplay.checkpoints.size();
            m_platMark.respawnedHere = false;
            m_platMark.activeSegmentSeed = m_attemptSeed;
            m_platMark.randActivations = m_randActivations;

            log::info("DashReplay: platformer CP watermark at step {} (uid={}, inputs={}, committedSplices={})",
                m_platMark.step, m_platMark.checkpointUID, m_platMark.inputCount, m_platMark.spliceCount);
        }
        return;
    }

    if (isReplaying() && !m_inSilentCheckpointSync && m_spliceCursor < m_activeReplay.checkpoints.size()) {
        auto const& sp = m_activeReplay.checkpoints[m_spliceCursor];
        CheckpointObject* curCP = pl->getLastCheckpoint();
        int64_t stepDiff = std::abs(static_cast<int64_t>(m_stepIndex) - static_cast<int64_t>(sp.step));
        bool uidMatches = curCP && (sp.checkpointUID == 0 || curCP->m_uniqueID == sp.checkpointUID);
        bool freshMatch = uidMatches && (curCP != prevCP) && stepDiff <= 48;
        bool exactStepFallback = uidMatches && (m_stepIndex == sp.step);
        if (freshMatch || exactStepFallback) {
            performSilentCheckpointSync(pl, sp);
        }
    }
}

void ReplayManager::onPlayLayerResetFromStart(PlayLayer* pl) {
    if (m_mode != ManagerMode::Recording) return;
    if (pl && pl->m_level && isPlatformerLevel(pl)) {
        // Save best stitched progress as Dry-Run clip before clearing; draft deletion is handled
        // in onPlayLayerWritePersistentSave() once GD clears m_platformerSave.
        savePracticeClipIfBetter(pl);
        m_platMark = {};
    }
}

void ReplayManager::savePlatformerDraft(PlayLayer* pl) {
    if (!pl || !pl->m_level || !isPlatformerLevel(pl)) return;
    int32_t lid = pl->m_level->m_levelID.value();
    std::string lname = pl->m_level->m_levelName;
    std::string platSave = pl->m_level->m_platformerSave;

    if (platSave.empty()) {
        deletePlatformerDraft(lid, lname);
        return;
    }
    if (m_mode != ManagerMode::Recording || pl->m_isPracticeMode || pl->m_isTestMode ||
        !m_platMark.valid || !m_platMark.fromOrigin || m_activeReplay.levelID != lid) {
        return;
    }

    // Save a clean stitched draft truncated strictly to the saved checkpoint watermark
    // (dropping any post-checkpoint wandering/retries).
    ReplayData draft = m_activeReplay;
    if (draft.inputs.size() > m_platMark.inputCount) draft.inputs.resize(m_platMark.inputCount);
    if (draft.randoms.size() > m_platMark.randomCount) draft.randoms.resize(m_platMark.randomCount);
    if (draft.anchors.size() > m_platMark.anchorCount) draft.anchors.resize(m_platMark.anchorCount);
    if (draft.stepScales.size() > m_platMark.stepScaleCount) draft.stepScales.resize(m_platMark.stepScaleCount);
    if (draft.checkpoints.size() > m_platMark.spliceCount) draft.checkpoints.resize(m_platMark.spliceCount);
    draft.totalSteps = m_platMark.step;
    draft.durationSeconds = static_cast<float>(m_platMark.step) / 240.0f;
    draft.isCompleted = 0;
    draft.isPractice = 0;
    draft.flags |= kReplayFlagPlatformer;

    auto drpPath = getPlatformerDraftPath(lid, lname);
    if (!saveReplayToFile(draft, drpPath)) return;

    matjson::Value meta;
    meta["levelID"] = lid;
    meta["levelName"] = lname;
    meta["checkpointUID"] = m_platMark.checkpointUID;
    meta["step"] = static_cast<int64_t>(m_platMark.step);
    meta["platformerSaveHash"] = fmt::format("{:016x}", fnv1a64(platSave));
    matjson::Value randArr = matjson::Value::array();
    for (auto const& [k, v] : m_platMark.randActivations) {
        matjson::Value pair = matjson::Value::array();
        pair.push(fmt::format("{:016x}", k));
        pair.push(static_cast<int64_t>(v));
        randArr.push(std::move(pair));
    }
    meta["randActivations"] = std::move(randArr);

    auto metaPath = getPlatformerDraftMetaPath(lid, lname);
    auto tmpPath = metaPath;
    tmpPath += ".tmp";
    std::error_code ec;
    std::ofstream out(tmpPath, std::ios::trunc);
    if (out.is_open()) {
        out << meta.dump(0);
        out.flush();
        bool ok = out.good();
        out.close();
        if (ok) {
            std::filesystem::rename(tmpPath, metaPath, ec);
            if (ec) {
                std::filesystem::remove(metaPath, ec);
                ec.clear();
                std::filesystem::rename(tmpPath, metaPath, ec);
            }
        } else {
            std::filesystem::remove(tmpPath, ec);
        }
    }

    log::info("DashReplay: saved plat-save draft for '{}' at step {} (uid={}, inputs={}, splices={})",
        lname, m_platMark.step, m_platMark.checkpointUID, draft.inputs.size(), draft.checkpoints.size());
}

void ReplayManager::deletePlatformerDraft(int32_t levelID, std::string const& levelName) const {
    std::error_code ec;
    std::filesystem::remove(getPlatformerDraftPath(levelID, levelName), ec);
    ec.clear();
    std::filesystem::remove(getPlatformerDraftMetaPath(levelID, levelName), ec);
}

void ReplayManager::onPlayLayerWritePersistentSave(PlayLayer* pl) {
    if (!pl || !pl->m_level || m_mode != ManagerMode::Recording) return;
    savePlatformerDraft(pl);
}

void ReplayManager::onPlayLayerBeforeLoadPersistentCheckpoint(PlayLayer* pl, std::string const& save) {
    if (!pl || !pl->m_level || m_mode != ManagerMode::Recording) return;
    m_platMark = {};
    m_platMark.fromOrigin = false;

    int32_t lid = pl->m_level->m_levelID.value();
    std::string lname = pl->m_level->m_levelName;
    auto metaPath = getPlatformerDraftMetaPath(lid, lname);
    auto drpPath = getPlatformerDraftPath(lid, lname);

    std::ifstream in(metaPath);
    if (!in.is_open()) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    auto parsed = matjson::parse(ss.str());
    if (!parsed || !parsed.unwrap().isObject()) return;
    auto const& v = parsed.unwrap();

    int32_t metaLid = static_cast<int32_t>(v["levelID"].asInt().unwrapOr(0));
    if (lid > 0 && metaLid != lid) return;

    std::string savedHash = v["platformerSaveHash"].asString().unwrapOr("");
    std::string liveHash = fmt::format("{:016x}", fnv1a64(save));
    if (savedHash.empty() || savedHash != liveHash) {
        log::info("DashReplay: plat-save hash mismatch for '{}' (draft={}, live={}); starting fresh without draft",
            lname, savedHash, liveHash);
        return;
    }

    auto draft = loadReplayFromFile(drpPath);
    if (!draft) return;

    m_activeReplay = std::move(*draft);
    m_activeReplay.levelID = lid;
    m_activeReplay.levelName = lname;
    m_activeReplay.isPractice = 0;
    m_activeReplay.isCompleted = 0;
    m_activeReplay.flags |= kReplayFlagPlatformer;

    m_platMark.valid = true;
    m_platMark.fromOrigin = true;
    m_platMark.step = static_cast<uint32_t>(v["step"].asInt().unwrapOr(m_activeReplay.totalSteps));
    m_platMark.checkpointUID = static_cast<int32_t>(v["checkpointUID"].asInt().unwrapOr(0));
    m_platMark.inputCount = m_activeReplay.inputs.size();
    m_platMark.randomCount = m_activeReplay.randoms.size();
    m_platMark.anchorCount = m_activeReplay.anchors.size();
    m_platMark.stepScaleCount = m_activeReplay.stepScales.size();
    m_platMark.spliceCount = m_activeReplay.checkpoints.size();
    m_platMark.respawnedHere = false;
    m_platMark.randActivations.clear();
    if (v.contains("randActivations") && v["randActivations"].isArray()) {
        for (auto const& pair : v["randActivations"].asArray().unwrap()) {
            if (pair.isArray() && pair.asArray().unwrap().size() == 2) {
                auto const& arr = pair.asArray().unwrap();
                std::string kHex = arr[0].asString().unwrapOr("");
                uint32_t cnt = static_cast<uint32_t>(arr[1].asInt().unwrapOr(0));
                if (!kHex.empty()) {
                    try {
                        uint64_t k = std::stoull(kHex, nullptr, 16);
                        m_platMark.randActivations[k] = cnt;
                    } catch (...) {}
                }
            }
        }
    }

    log::info("DashReplay: restored plat-save draft for '{}' at step {} (uid={}, inputs={}, priorSplices={})",
        lname, m_platMark.step, m_platMark.checkpointUID, m_platMark.inputCount, m_platMark.spliceCount);
}

void ReplayManager::onPlayLayerAfterLoadPersistentCheckpoint(PlayLayer* pl) {
    if (!pl || !pl->m_level || m_mode != ManagerMode::Recording) return;
    if (!m_platMark.valid || !m_platMark.fromOrigin) return;

    CheckpointObject* cp = pl->getLastCheckpoint();
    if (!cp || cp->m_uniqueID != m_platMark.checkpointUID) {
        log::warn("DashReplay: loaded persistent CP uid={} did not match draft uid={}; clearing draft watermark",
            cp ? cp->m_uniqueID : 0, m_platMark.checkpointUID);
        m_platMark = {};
        m_platMark.fromOrigin = false;
        return;
    }

    // If loadPersistentCheckpoint did not invoke PlayLayer::resetLevel() internally,
    // arm the checkpoint respawn splice right away so recording begins cleanly from cp.
    if (!m_platMark.respawnedHere) {
        m_attemptSeed = generateFreshSeed();
        m_perTriggerRng = true;
        applyPlatformerCheckpointRollback(pl, cp);
    }
}

PlatformerDraftInfo ReplayManager::getPlatformerDraftInfo(GJGameLevel* level) {
    PlatformerDraftInfo info;
    if (!level || !level->isPlatformer()) return info;
    std::string platSave = level->m_platformerSave;
    if (platSave.empty()) return info;

    int32_t lid = level->m_levelID.value();
    std::string lname = level->m_levelName;
    auto metaPath = getPlatformerDraftMetaPath(lid, lname);
    auto drpPath = getPlatformerDraftPath(lid, lname);

    std::ifstream in(metaPath);
    if (!in.is_open()) return info;
    std::ostringstream ss;
    ss << in.rdbuf();
    auto parsed = matjson::parse(ss.str());
    if (!parsed || !parsed.unwrap().isObject()) return info;
    auto const& v = parsed.unwrap();

    std::string savedHash = v["platformerSaveHash"].asString().unwrapOr("");
    if (savedHash.empty() || savedHash != fmt::format("{:016x}", fnv1a64(platSave))) return info;

    auto draft = loadReplayFromFile(drpPath);
    if (!draft) return info;

    info.valid = true;
    info.durationSeconds = draft->durationSeconds;
    info.spliceCount = static_cast<uint32_t>(draft->checkpoints.size());
    info.inputCount = static_cast<uint32_t>(draft->inputs.size());
    return info;
}

void ReplayManager::savePracticeClipIfBetter(PlayLayer* pl) {
    if (!pl || !pl->m_level) return;
    bool isPlat = isPlatformerLevel(pl);
    if (m_activeReplay.isPractice ||
        m_activeReplay.levelID != pl->m_level->m_levelID.value() ||
        m_activeReplay.inputs.size() < 4 ||
        m_activeReplay.isCompleted) {
        return;
    }

    int32_t lid = m_activeReplay.levelID;
    uint32_t effectiveSteps = (m_deathStep > 0) ? m_deathStep : m_stepIndex;

    if (isPlat) {
        // Platformer levels have no percentage; keep the longest clean stitched progress >= 5s
        if (!m_platMark.fromOrigin || effectiveSteps < 240u * 5u) return;
        auto it = m_bestPlatClipSteps.find(lid);
        if (it != m_bestPlatClipSteps.end() && effectiveSteps < it->second) return;
        auto pPath = getPracticeReplayPath(lid, m_activeReplay.levelName);
        if (it == m_bestPlatClipSteps.end()) {
            auto existing = loadReplayFromFile(pPath);
            uint32_t existingSteps = (existing && !existing->isPractice) ? existing->totalSteps : 0;
            m_bestPlatClipSteps[lid] = existingSteps;
            if (effectiveSteps < existingSteps) return;
        }
        m_activeReplay.totalSteps = effectiveSteps;
        m_activeReplay.durationSeconds = static_cast<float>(effectiveSteps) / 240.0f;
        if (saveReplayToFile(m_activeReplay, pPath)) {
            m_bestPlatClipSteps[lid] = effectiveSteps;
        }
        return;
    }

    if (m_activeReplay.maxPercent < 8) return;

    auto it = m_bestPracticePct.find(lid);
    if (it != m_bestPracticePct.end() && m_activeReplay.maxPercent < it->second) {
        return; // Fast in-memory reject: zero disk I/O on non-PB resets
    }

    auto pPath = getPracticeReplayPath(lid, m_activeReplay.levelName);
    if (it == m_bestPracticePct.end()) {
        auto existing = loadReplayFromFile(pPath);
        uint8_t existingPct = (existing && !existing->isPractice) ? existing->maxPercent : 0;
        m_bestPracticePct[lid] = existingPct;
        if (m_activeReplay.maxPercent < existingPct) {
            return;
        }
    }

    m_activeReplay.totalSteps = effectiveSteps;
    m_activeReplay.durationSeconds = static_cast<float>(effectiveSteps) / 240.0f;
    if (saveReplayToFile(m_activeReplay, pPath)) {
        m_bestPracticePct[lid] = m_activeReplay.maxPercent;
    }
}

void ReplayManager::onPlayLayerComplete(PlayLayer* pl) {
    if (!pl || !pl->m_level) return;

    if (m_mode == ManagerMode::Recording) {
        bool isPlat = isPlatformerLevel(pl);
        bool eligible = !m_activeReplay.isPractice && isCleanZeroPercentAttempt(pl) && (!isPlat || m_platMark.fromOrigin);
        if (eligible) {
            m_activeReplay.isCompleted = 1;
            m_activeReplay.maxPercent = 100;
            m_activeReplay.totalSteps = m_stepIndex;
            m_activeReplay.durationSeconds = static_cast<float>(m_stepIndex) / 240.0f;
            if (isPlat) {
                m_activeReplay.flags |= kReplayFlagPlatformer;
            }
            auto path = getCompletionReplayPath(m_activeReplay.levelID, m_activeReplay.levelName);
            if (saveReplayToFile(m_activeReplay, path)) {
                m_lastAttemptSavedCompletion = true;
                if (isPlat) {
                    deletePlatformerDraft(m_activeReplay.levelID, m_activeReplay.levelName);
                }
                saveLevelCacheForItem(pl->m_level, m_activeReplay.levelID, m_activeReplay.levelName);
                log::info("DashReplay: saved completion replay for '{}' ({} inputs, plat={}, splices={}, CBF={}, attempt={}, {} items, {} random activations, {} anchors)",
                    m_activeReplay.levelName,
                    m_activeReplay.inputs.size(),
                    isPlat ? 1 : 0,
                    m_activeReplay.checkpoints.size(),
                    m_activeReplay.wasCBFActive,
                    m_activeReplay.attemptNumber,
                    m_activeReplay.itemCounts.size(),
                    m_randomsReplayed,
                    m_activeReplay.anchors.size());
                appendHistory("record", "completion", fmt::format("\"inputs\":{},\"plat\":{},\"splices\":{},\"cbf\":{},\"attempt\":{},\"items\":{},\"rand\":{}",
                    m_activeReplay.inputs.size(), isPlat ? 1 : 0, m_activeReplay.checkpoints.size(),
                    m_activeReplay.wasCBFActive, m_activeReplay.attemptNumber,
                    m_activeReplay.itemCounts.size(), m_randomsReplayed));
                if (Mod::get()->getSettingValue<bool>("auto-queue-completions")) {
                    enqueueLevel(pl->m_level, m_activeReplay);
                }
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
        if (m_deathStep == 0) {
            m_deathStep = m_stepIndex;
        }
        int pct = pl->getCurrentPercentInt();
        if (pct > m_activeReplay.maxPercent) {
            m_activeReplay.maxPercent = static_cast<uint8_t>(std::clamp(pct, 0, 100));
        }
    } else if (m_mode == ManagerMode::Verifying) {
        // Non-completed Dry-Run clip: reaching the recorded live death step cleanly is a PASS, not a desync!
        if (!m_activeReplay.isCompleted &&
            m_activeReplay.totalSteps > 16 &&
            m_stepIndex + 8 >= m_activeReplay.totalSteps) {
            finishVerification(pl, false);
            return;
        }
        logDeathContext(pl, "verify-death");
        // Level killed us before the first recorded click -> scripted attempt-1 death, retry silently
        if (tryWarmupRetry(pl)) return;
        // Stop verification cleanly on death
        finishVerification(pl, true);
    } else if (m_mode == ManagerMode::Rendering) {
        logDeathContext(pl, "render-death");
        if (tryWarmupRetry(pl)) return;
        // If replay unexpectedly dies during render despite Desync Guard, stop cleanly
        finishRendering(pl, true);
    }
}

void ReplayManager::onPlayLayerBeforeQuit(PlayLayer* pl) {
    if (m_mode == ManagerMode::Recording) {
        if (pl && isCleanZeroPercentAttempt(pl)) {
            savePracticeClipIfBetter(pl);
        }
        // Keep m_activeReplay and m_platMark alive until AFTER PlayLayer::onQuit() finishes,
        // because PlayLayer::onQuit() calls PlayLayer::writePersistentSave() at +0x10!
    } else if (m_mode == ManagerMode::Rendering || m_mode == ManagerMode::Verifying) {
        cancelActiveTask(pl);
    }
}

void ReplayManager::onPlayLayerAfterQuit(PlayLayer* pl) {
    (void)pl;
    if (m_mode == ManagerMode::Recording) {
        // Clear any pending warm-up retry task if the user exited PlayLayer mid-respawn.
        // Do NOT clear m_queueRunning while a finished queued export is still muxing MP4 in the background!
        m_hasPendingTask = false;
        if (m_queueRunning && !m_queueWaitingToLaunchNext && !m_queueItemFinalizing && !OfflineRenderer::get().isBusy()) {
            m_queueRunning = false;
        }
        setCBFSoftDisabled(false);
        m_activeReplay.clear();
        m_platMark = {};
        m_stepIndex = 0;
        m_deathStep = 0;
    }
}

void ReplayManager::onTogglePracticeMode(bool practiceMode) {
    if (practiceMode && m_mode == ManagerMode::Recording) {
        m_activeReplay.isPractice = 1;
        m_platMark.fromOrigin = false;
    }
}

void ReplayManager::onPhysicsStepBegin(PlayLayer* pl, float dt, bool isHalfTick) {
    if (m_mode == ManagerMode::Recording) {
        // Vanilla GD Click Between Steps (0177) splits one 240Hz tick into two half-ticks, calling
        // processCommands(dt/2, isHalfTick=true) twice. Keep both halves under the same m_stepIndex
        // so the 2nd-half click naturally records subFrac ~= 0.5 without shifting step numbers.
        if (isHalfTick && m_inVanillaHalfTick) {
            m_inVanillaHalfTick = false;
            return;
        }

        // Capture exact total PlayerObject::update delta factor of the step that just finished.
        // On macOS, CBF's fmod(timestamp - lastFrameTime, stepDelta) can return negative values,
        // causing CBF to advance PlayerObject::update by (1.0 + |inputTime|) on that click tick.
        if (m_stepIndex > 0 && m_deathStep == 0 && m_activeReplay.wasCBFActive && m_hadInputThisStep) {
            float fullStep60Hz = m_currentFullStepDt * 60.0f;
            if (fullStep60Hz > 1e-5f) {
                float totalFactor = m_stepAccumDt / fullStep60Hz;
                if (totalFactor > 1.001f && totalFactor < 2.5f) {
                    m_activeReplay.stepScales.push_back(StepScaleEvent{m_stepIndex, totalFactor});
                }
            }
        }

        m_stepIndex++;
        m_stepAccumDt = 0.0f;
        m_hadInputThisStep = false;
        if (isHalfTick) {
            m_inVanillaHalfTick = true;
            m_currentFullStepDt = (dt > 1e-6f) ? (dt * 2.0f) : (1.0f / 240.0f);
        } else {
            m_inVanillaHalfTick = false;
            m_currentFullStepDt = (dt > 1e-6f) ? dt : (1.0f / 240.0f);
        }

        if (m_deathStep == 0) {
            int pct = pl->getCurrentPercentInt();
            if (pct > m_activeReplay.maxPercent) {
                m_activeReplay.maxPercent = static_cast<uint8_t>(std::clamp(pct, 0, 100));
            }
            // Record a lightweight physics anchor every 24 steps (~0.1s) using live getPosition()
            if (m_stepIndex % 24 == 0) {
                recordPhysicsAnchor(pl);
            }
        }
        return;
    }

    if (isReplaying()) {
        m_stepIndex++;
        m_stepAccumDt = 0.0f;
        m_currentFullStepDt = (dt > 1e-6f) ? dt : (1.0f / 240.0f);
        m_cbfP1Split = false;
        m_cbfP2Split = false;
        m_cbfP2Handled = false;

        // CRITICAL ORDER: Check/correct start-of-step anchor STRICTLY BEFORE injecting inputs!
        // Otherwise an input-step anchor (recorded before handleButton with pre-jump yVel=0)
        // would overwrite a freshly triggered Robot/Cube jump velocity back to 0!
        checkOrCorrectAnchor(pl);
        if (!m_useSubstepReplay) {
            // Pure step-boundary recordings: GD applied the queued click at the start of the tick
            injectStepInputsAtBoundary(pl, m_stepIndex, 0.001f);
        }
        // Substep recordings (CBF or vanilla Click Between Steps): ALL inputs are applied inside
        // P1's PlayerObject::update at the exact recorded sub-step fraction (handlePlayerReplayUpdate).

        if (m_mode == ManagerMode::Verifying && m_activeReplay.totalSteps > 0) {
            if (!m_activeReplay.isCompleted && m_stepIndex >= m_activeReplay.totalSteps) {
                finishVerification(pl, false);
            } else if (m_activeReplay.isCompleted && m_stepIndex >= m_activeReplay.totalSteps + 240) {
                // Completion replay exceeded expected duration by >1s without hitting levelComplete -> desynced!
                finishVerification(pl, true);
            }
        } else if (m_mode == ManagerMode::Rendering && !m_renderHitComplete &&
                   m_activeReplay.totalSteps > 0 && m_stepIndex >= m_activeReplay.totalSteps + 240 * 15) {
            // Hard safety cap so a stuck/stalled render can never loop forever and fill disk
            finishRendering(pl, true);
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
    if (m_mode != ManagerMode::Recording || m_injectingInput || m_deathStep > 0) return;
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
    // Guarantee any live input delivered between checkpoint respawn (resetLevel) and the
    // first post-respawn physics tick lands strictly AFTER the splice boundary (step + 1).
    if (m_platMark.valid && m_platMark.respawnedHere && ev.step <= m_platMark.step) {
        ev.step = m_platMark.step + 1;
        ev.subFrac = 0.0f;
    }
    ev.button = static_cast<uint8_t>(button);
    ev.down = down ? 1 : 0;
    ev.isPlayer1 = isPlayer1 ? 1 : 0;
    m_activeReplay.inputs.push_back(ev);
    m_hadInputThisStep = true;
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
    m_lastInjStep = m_stepIndex;
    m_lastInjDown = down ? 1 : 0;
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

namespace {
// Mirrors CBF's decomp_resetCollisionLog (needed for wave after a mid-step split)
void resetCollisionLog(PlayerObject* p) {
    if (!p) return;
    if (p->m_collisionLogTop) p->m_collisionLogTop->removeAllObjects();
    if (p->m_collisionLogBottom) p->m_collisionLogBottom->removeAllObjects();
    if (p->m_collisionLogLeft) p->m_collisionLogLeft->removeAllObjects();
    if (p->m_collisionLogRight) p->m_collisionLogRight->removeAllObjects();
    p->m_lastCollisionLeft = -1;
    p->m_lastCollisionRight = -1;
    p->m_lastCollisionBottom = -1;
    p->m_lastCollisionTop = -1;
}

constexpr double kSmallestFloat = std::numeric_limits<float>::min();
} // namespace

// Faithful port of Click Between Frames' PlayerObject::update step splitting, driven by the
// recorded sub-step fractions instead of live input timestamps. A recorded subFrac > 0 means
// CBF actually split this step (it was not "buffering"); subFrac == 0 means CBF applied the
// click at the start of the step with a normal full update.
bool ReplayManager::handlePlayerReplayUpdate(PlayerObject* player, float stepDelta, std::function<void(float)> const& origUpdate) {
    if (!isReplaying() || m_cbfMidStep) return false;
    if (!m_useSubstepReplay) return false;
    auto* pl = PlayLayer::get();
    if (!pl || !player) return false;

    if (player == pl->m_player2) {
        // P2 was already advanced inside P1's split step (exactly like CBF) -> skip its own update
        return m_cbfP2Handled;
    }
    if (player != pl->m_player1) return false;

    // Look up recorded total delta factor for this step (handles macOS CBF negative-fmod overshoot > 1.0)
    double targetTotalFactor = 1.0;
    while (m_stepScaleCursor < m_activeReplay.stepScales.size() &&
           m_activeReplay.stepScales[m_stepScaleCursor].step < m_stepIndex) {
        m_stepScaleCursor++;
    }
    if (m_stepScaleCursor < m_activeReplay.stepScales.size() &&
        m_activeReplay.stepScales[m_stepScaleCursor].step == m_stepIndex) {
        targetTotalFactor = static_cast<double>(m_activeReplay.stepScales[m_stepScaleCursor++].totalFactor);
    }

    // Gather this step's inputs (and any overdue ones)
    std::vector<InputEvent> midInputs;
    while (m_inputCursor < m_activeReplay.inputs.size()) {
        auto const& ev = m_activeReplay.inputs[m_inputCursor];
        if (ev.step > m_stepIndex) break;
        m_inputCursor++;
        if (ev.step == m_stepIndex && ev.subFrac > 0.0f) {
            midInputs.push_back(ev);
        } else {
            // Buffered click (CBF applied it before a full update) or overdue input
            injectButtonTracked(pl, ev.down != 0, static_cast<int>(ev.button), ev.isPlayer1 != 0);
        }
    }
    if (midInputs.empty()) return false;

    PlayerObject* p1 = player;
    PlayerObject* p2 = pl->m_player2;
    bool isDual = pl->m_gameState.m_isDualMode;

    bool clickThisStep = false;
    bool releaseThisStep = false;
    for (auto const& ev : midInputs) {
        if (ev.down) clickThisStep = true;
        else releaseThisStep = true;
    }

    bool p1StartedOnGround = p1->m_isOnGround;
    bool p2StartedOnGround = p2 ? p2->m_isOnGround : false;
    m_cbfP1Pos = p1->getPosition();
    if (p2) m_cbfP2Pos = p2->getPosition();

    bool p2NotBuffering = p2 && (
        p2StartedOnGround
        || p2->m_isDashing
        || (p2->m_isDart || p2->m_isBird || p2->m_isShip || p2->m_isSwing)
        || (p2->m_isRobot && releaseThisStep)
        || (p2->m_touchingRings && p2->m_touchingRings->count() && clickThisStep)
        || (isDual && p1->m_touchingRings && p1->m_touchingRings->count() && clickThisStep));

    m_cbfP1Split = true; // recorded subFrac > 0 => CBF split P1 on this step
    m_cbfP2Split = p2NotBuffering && isDual;

    // Rebuild CBF's per-substep delta factors from cumulative recorded fractions
    struct Seg { double factor; InputEvent const* ev; };
    std::vector<Seg> segs;
    double elapsed = 0.0;
    for (auto const& ev : midInputs) {
        double t = static_cast<double>(ev.subFrac);
        segs.push_back({ std::clamp(t - elapsed, kSmallestFloat, 1.0), &ev });
        elapsed = t;
    }
    segs.push_back({ std::max(kSmallestFloat, targetTotalFactor - elapsed), nullptr });

    m_cbfMidStep = true;
    bool firstLoop = true;
    for (auto const& seg : segs) {
        bool endStep = (seg.ev == nullptr);
        float substepDelta = static_cast<float>(stepDelta * seg.factor);
        m_cbfRotationDelta = substepDelta;

        // P1
        origUpdate(substepDelta);
        if (!endStep) {
            if (firstLoop && ((p1->m_yVelocity < 0) ^ p1->m_isUpsideDown)) p1->m_isOnGround = p1StartedOnGround;
            if (!p1->m_isOnSlope || p1->m_isDart) pl->checkCollisions(p1, 0.0f, true);
            else pl->checkCollisions(p1, stepDelta, true);
            p1->updateRotation(substepDelta);
            resetCollisionLog(p1);
        }

        // P2 (CBF advances P2 inside P1's update and skips P2's own update this step)
        if (p2) {
            if (m_cbfP2Split) {
                p2->update(substepDelta);
                if (!endStep) {
                    if (firstLoop && ((p2->m_yVelocity < 0) ^ p2->m_isUpsideDown)) p2->m_isOnGround = p2StartedOnGround;
                    if (!p2->m_isOnSlope || p2->m_isDart) pl->checkCollisions(p2, 0.0f, true);
                    else pl->checkCollisions(p2, stepDelta, true);
                    p2->updateRotation(substepDelta);
                    resetCollisionLog(p2);
                }
            } else if (endStep) {
                p2->update(stepDelta);
            }
        }

        // CBF applies the click between this substep and the next one
        if (!endStep) {
            injectButtonTracked(pl, seg.ev->down != 0, static_cast<int>(seg.ev->button), seg.ev->isPlayer1 != 0);
        }
        firstLoop = false;
    }
    m_cbfMidStep = false;
    m_cbfP2Handled = true;
    return true;
}

bool ReplayManager::handleUpdateRotation(PlayerObject* player, std::function<void(float)> const& origRotate) {
    if (!isReplaying() || m_cbfMidStep || !m_useSubstepReplay) return false;
    auto* pl = PlayLayer::get();
    if (!pl || !player) return false;
    if (player == pl->m_player1 && m_cbfP1Split) {
        // Finish only the remaining rotation of the last substep, and restore pre-step position for
        // move triggers / spider (identical to CBF)
        origRotate(m_cbfRotationDelta);
        player->m_lastPosition = m_cbfP1Pos;
        return true;
    }
    if (player == pl->m_player2 && m_cbfP2Split) {
        origRotate(m_cbfRotationDelta);
        player->m_lastPosition = m_cbfP2Pos;
        return true;
    }
    return false;
}

bool ReplayManager::beginRandomTrigger(GameObject* trigger, uint64_t& savedSeed) {
    if (!trigger || !m_perTriggerRng || !PlayLayer::get()) return false;
    auto* eff = static_cast<EffectGameObject*>(trigger);

    auto mix = [](uint64_t x) {
        x += 0x9E3779B97F4A7C15ULL;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
        return x ^ (x >> 31);
    };
    uint32_t xb = 0, yb = 0;
    float sx = trigger->m_startPosition.x, sy = trigger->m_startPosition.y;
    std::memcpy(&xb, &sx, 4);
    std::memcpy(&yb, &sy, 4);
    uint64_t key = mix(static_cast<uint64_t>(trigger->m_objectID));
    key = mix(key ^ (static_cast<uint64_t>(xb) << 32 | yb));
    key = mix(key ^ (static_cast<uint64_t>(static_cast<uint32_t>(eff->m_targetGroupID)) << 32 |
                     static_cast<uint32_t>(eff->m_centerGroupID)));

    uint32_t idx = m_randActivations[key]++;
    savedSeed = GameToolbox::getfast_srand();
    uint64_t seed = mix(m_attemptSeed ^ key ^ (static_cast<uint64_t>(idx) * 0xD1B54A32D192ED03ULL));
    GameToolbox::fast_srand(seed);
    m_randomsReplayed++;
    return true;
}

void ReplayManager::endRandomTrigger(uint64_t savedSeed) {
    GameToolbox::fast_srand(savedSeed);
}

uint32_t ReplayManager::firstPressStep() const {
    for (auto const& ev : m_activeReplay.inputs) {
        if (ev.down) return ev.step;
    }
    return std::numeric_limits<uint32_t>::max();
}

bool ReplayManager::tryWarmupRetry(PlayLayer* pl) {
    if (!pl || m_warmupRetries >= 3 || m_spliceCursor > 0) return false;
    uint32_t fp = firstPressStep();
    if (m_stepIndex >= fp) return false; // a real click already happened -> genuine desync

    m_warmupRetries++;
    log::info("DashReplay: '{}' killed the player at step {} before the first recorded click (step {}) -> "
              "treating as scripted attempt-1 death, warm-up retry #{}",
        m_activeReplay.levelName, m_stepIndex, fp, m_warmupRetries);
    appendHistory(m_mode == ManagerMode::Rendering ? "export" : "dry-run", "warmup",
        fmt::format("\"deathStep\":{},\"firstPress\":{},\"retry\":{}", m_stepIndex, fp, m_warmupRetries));

    ManagerMode mode = m_mode;
    if (mode == ManagerMode::Rendering) {
        ++m_renderSessionId; // Invalidate the discarded warmup's async onFinished callback
        OfflineRenderer::get().stop(true, 0, 0.0f); // discard partial video silently
    }
    m_pendingReplay = m_activeReplay;
    m_pendingMode = mode;
    m_hasPendingTask = true;
    m_mode = ManagerMode::Recording; // let GD's normal respawn run in real time
    m_renderHitComplete = false;
    m_wasPausedInReplay = false;
    m_cbfMidStep = m_cbfP1Split = m_cbfP2Split = m_cbfP2Handled = false;
    m_activeReplay.clear();
    m_stepIndex = 0;
    return true;
}

void ReplayManager::captureAttemptState(PlayLayer* pl) {
    if (!pl) return;
    m_activeReplay.flags |= kReplayFlagHasAttemptState;
    m_activeReplay.attemptNumber = pl->m_attempts;
    m_activeReplay.persistentState.clear();
    m_activeReplay.itemCounts.clear();
    if (auto* em = pl->m_effectManager) {
        m_activeReplay.persistentState = em->getPersistentStateString();
        for (auto const& [id, val] : em->m_itemCountMap) {
            if (val != 0) m_activeReplay.itemCounts.emplace_back(id, val);
        }
        std::sort(m_activeReplay.itemCounts.begin(), m_activeReplay.itemCounts.end());
    }
}

void ReplayManager::restoreAttemptStateBeforeReset(PlayLayer* pl) {
    auto const& r = m_pendingReplay;
    if (!pl || !(r.flags & kReplayFlagHasAttemptState)) return;
    // resetLevel() increments the attempt counter, so pre-set it one lower
    if (r.attemptNumber > 0) {
        pl->m_attempts = r.attemptNumber - 1;
    }
    if (auto* em = pl->m_effectManager; em && !r.persistentState.empty()) {
        em->loadPersistentStateString(r.persistentState);
    }
}

void ReplayManager::verifyAttemptStateAfterReset(PlayLayer* pl) {
    auto const& r = m_activeReplay;
    m_restoreLog.clear();
    if (!pl) return;
    if (!(r.flags & kReplayFlagHasAttemptState)) {
        m_restoreLog = "legacy replay (no attempt state)";
        return;
    }
    if (r.attemptNumber > 0 && pl->m_attempts != r.attemptNumber) {
        m_restoreLog += fmt::format("attempts {}->{} ", pl->m_attempts, r.attemptNumber);
        pl->m_attempts = r.attemptNumber;
    }
    if (auto* em = pl->m_effectManager) {
        if (!r.persistentState.empty() && em->getPersistentStateString() != r.persistentState) {
            em->loadPersistentStateString(r.persistentState);
            m_restoreLog += "persistent-reloaded ";
        }
        for (auto const& [id, val] : r.itemCounts) {
            if (em->countForItem(id) != val) {
                em->updateCountForItem(id, val);
                m_restoreLog += fmt::format("item{}={} ", id, val);
            }
        }
    }
    if (m_restoreLog.empty()) m_restoreLog = fmt::format("attempt state OK (attempt {}, {} items)", r.attemptNumber, r.itemCounts.size());
}

void ReplayManager::appendHistory(std::string const& kind, std::string const& result, std::string const& extra) {
    auto esc = [](std::string s) {
        std::string o;
        for (char c : s) {
            if (c == '"' || c == '\\') { o.push_back('\\'); o.push_back(c); }
            else if (c == '\n' || c == '\r') o += ' ';
            else o.push_back(c);
        }
        return o;
    };
    std::string level = !m_activeReplay.levelName.empty() ? m_activeReplay.levelName : m_renderLevelName;
    int32_t id = m_activeReplay.levelID;
    auto path = std::filesystem::path(Mod::get()->getSaveDir().c_str()) / "history.jsonl";
    std::ofstream out(path, std::ios::app);
    if (!out.is_open()) return;
    out << fmt::format("{{\"t\":\"{}\",\"kind\":\"{}\",\"result\":\"{}\",\"level\":\"{}\",\"id\":{},\"ver\":\"{}\"{}{}}}\n",
        timestampNow(), kind, result, esc(level), id, Mod::get()->getVersion().toVString(),
        extra.empty() ? "" : ",", extra);
}

bool ReplayManager::handleSchedulerUpdate(float dt, std::function<void(float)> const& origUpdate) {
    if (m_inSchedulerStep) return false;

    auto* pl = PlayLayer::get();
    if (!pl) {
        if (m_queueRunning && m_queueWaitingToLaunchNext) {
            tickQueueAdvance(dt);
        }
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
    // CRITICAL: Read getPosition() (live per-240Hz-step position), NOT m_position (+0xa30)!
    // In GD 2.2, m_position is only copied from getPosition() ONCE per render frame after the
    // physics sub-step loop finishes, so reading m_position makes anchors depend on live FPS/lag.
    auto p1Pos = bgl->m_player1->getPosition();
    PhysicsAnchor a;
    a.step = m_stepIndex;
    a.p1x = p1Pos.x;
    a.p1y = p1Pos.y;
    a.p1yVel = static_cast<float>(bgl->m_player1->m_yVelocity);
    a.p1rot = bgl->m_player1->getRotation();
    a.p1Flipped = bgl->m_player1->m_isUpsideDown ? 1 : 0;
    a.isDual = bgl->m_gameState.m_isDualMode ? 1 : 0;
    if (a.isDual && bgl->m_player2) {
        auto p2Pos = bgl->m_player2->getPosition();
        a.p2x = p2Pos.x;
        a.p2y = p2Pos.y;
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

    bool trueSubstepPos = (m_activeReplay.flags & kReplayFlagTrueSubstepPos) != 0;
    auto p1Pos = trueSubstepPos ? bgl->m_player1->getPosition() : bgl->m_player1->m_position;
    float dx = p1Pos.x - a.p1x;
    float dy = p1Pos.y - a.p1y;
    float drift = std::hypot(dx, dy);
    float p2Drift = 0.0f;
    bool dualActive = a.isDual && bgl->m_gameState.m_isDualMode && bgl->m_player2;
    if (dualActive) {
        auto p2Pos = trueSubstepPos ? bgl->m_player2->getPosition() : bgl->m_player2->m_position;
        p2Drift = std::hypot(p2Pos.x - a.p2x, p2Pos.y - a.p2y);
        if (p2Drift > drift) drift = p2Drift;
    }
    if (drift > m_maxDriftPx) m_maxDriftPx = drift;
    m_anchorsChecked++;

    if (isReplaying() && drift > 0.05f && m_driftLogLines < 120) {
        auto* p = bgl->m_player1;
        appendDriftLog(fmt::format(
            "step={} t={:.2f}s drift={:.3f} dx={:.3f} dy={:.3f} yvel(rec={:.2f} now={:.2f}) rot(rec={:.1f} now={:.1f}) "
            "mode[ship={} ufo={} ball={} wave={} robot={} spider={} swing={} dual={}] ground={} flipped(rec={} now={}) "
            "lastInput(step={} down={}) nextInput(step={} sub={:.3f} down={})",
            m_stepIndex, m_stepIndex / 240.0, drift, dx, dy, a.p1yVel, static_cast<float>(p->m_yVelocity), a.p1rot, p->getRotation(),
            p->m_isShip, p->m_isBird, p->m_isBall, p->m_isDart, p->m_isRobot, p->m_isSpider, p->m_isSwing,
            bgl->m_gameState.m_isDualMode ? 1 : 0, p->m_isOnGround, a.p1Flipped, p->m_isUpsideDown ? 1 : 0,
            m_lastInjStep, m_lastInjDown,
            m_inputCursor < m_activeReplay.inputs.size() ? m_activeReplay.inputs[m_inputCursor].step : 0,
            m_inputCursor < m_activeReplay.inputs.size() ? m_activeReplay.inputs[m_inputCursor].subFrac : 0.0f,
            m_inputCursor < m_activeReplay.inputs.size() ? static_cast<int>(m_activeReplay.inputs[m_inputCursor].down) : -1));
    }

    // Legacy v1/v2 fallback only: older recordings lacked stepScales (macOS CBF negative-fmod
    // overshoot) and true per-substep positions, so keep soft X rail-keeping for backward compat.
    // v3+ recordings have exact getPosition() + stepScales and need zero artificial nudging!
    if (!trueSubstepPos && isReplaying() && Mod::get()->getSettingValue<bool>("desync-guard")) {
        auto nudge = [&](PlayerObject* pl, float ax, float ay) {
            if (!pl) return;
            float ddx = ax - pl->m_position.x;
            float ddy = std::abs(ay - pl->m_position.y);
            if (std::abs(ddx) > 0.25f && std::abs(ddx) <= 6.0f && ddy < 1.5f) {
                pl->m_position.x = ax;
                pl->setPosition({ax, static_cast<float>(pl->m_position.y)});
                m_softCorrections++;
            }
        };
        nudge(bgl->m_player1, a.p1x, a.p1y);
        if (dualActive) nudge(bgl->m_player2, a.p2x, a.p2y);
    }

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
    bool isPlat = (m_activeReplay.flags & kReplayFlagPlatformer) != 0;
    size_t totalSplices = m_activeReplay.checkpoints.size();
    size_t splicesApplied = m_spliceCursor;
    uint32_t deathStep = m_stepIndex;
    uint32_t firstPress = firstPressStep();
    appendHistory("dry-run", died ? "fail" : "pass", fmt::format(
        "\"step\":{},\"total\":{},\"firstPress\":{},\"drift\":{:.2f},\"corr\":{},\"soft\":{},\"cbf\":{},\"plat\":{},\"splices\":{},\"rand\":{},\"warmups\":{},\"state\":\"{}\"",
        deathStep, s.totalExpectedSteps, firstPress == std::numeric_limits<uint32_t>::max() ? 0u : firstPress,
        s.maxDriftPx, m_desyncCorrections, m_softCorrections, wasCBF ? 1 : 0, isPlat ? 1 : 0, splicesApplied, s.randomsReplayed, m_warmupRetries, m_restoreLog));
    log::info("DashReplay: dry-run {} at step {}/{} (drift {:.2f}px, {} corrections, CBF={}, plat={}, splices={}/{}, warmups={}, {})",
        died ? "FAILED" : "PASSED", deathStep, s.totalExpectedSteps, s.maxDriftPx, m_desyncCorrections,
        wasCBF ? 1 : 0, isPlat ? 1 : 0, splicesApplied, totalSplices, m_warmupRetries, m_restoreLog);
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

    std::string spliceNote = isPlat
        ? fmt::format("\nPlatformer checkpoint splices: {}/{}", splicesApplied, totalSplices)
        : std::string();

    std::string body = fmt::format(
        "{}\n\n"
        "Steps verified: {} / {}\n"
        "Max drift: <cy>{:.2f} px</c> ({} anchors)\n"
        "Desync Guard corrections: {}\n"
        "Random trigger activations: {} | CBF: {}{}{}",
        verdict,
        s.stepsReplayed, s.totalExpectedSteps,
        s.maxDriftPx, s.anchorsChecked,
        m_desyncCorrections,
        s.randomsReplayed,
        wasCBF ? "Yes" : "No",
        spliceNote,
        m_warmupRetries > 0 ? fmt::format("\n<cy>Attempt-1 death skipped ({} warm-up retry)</c>", m_warmupRetries) : std::string()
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
    if (diedEarly) {
        appendHistory("export", "aborted", fmt::format("\"step\":{},\"total\":{},\"drift\":{:.2f},\"corr\":{},\"cbf\":{},\"warmups\":{},\"state\":\"{}\"",
            m_stepIndex, m_activeReplay.totalSteps, m_maxDriftPx, m_desyncCorrections,
            m_activeReplay.wasCBFActive, m_warmupRetries, m_restoreLog));
    }
    uint32_t deathStep = m_stepIndex;
    bool handledByQueue = false;
    if (m_queueRunning) {
        m_queueItemFinalizing = true;
    }
    if (diedEarly && m_queueRunning) {
        m_queueItemDesyncAborted = true;
        popActiveQueueItem();
        m_queueResults.push_back({
            m_queueActiveLevelName,
            false,
            fmt::format("Desynced at step {}", deathStep)
        });
        m_queueProcessed++;
        handledByQueue = true;
    }
    OfflineRenderer::get().stop(diedEarly, m_desyncCorrections, m_maxDriftPx);
    setCBFSoftDisabled(false);
    m_mode = ManagerMode::Recording;
    m_renderHitComplete = false;
    m_wasPausedInReplay = false;
    m_activeReplay.clear();
    m_stepIndex = 0;
    if (diedEarly && !handledByQueue) {
        log::warn("DashReplay: offline render ended early at step {}", deathStep);
        presentAlert("DashReplay Export", fmt::format("<cr>Export aborted:</c>\nReplay desynced or was restarted at step {}.", deathStep));
    }
    if (pl) {
        deferQuitPlayLayer(pl);
    }
}

// ============================================================================
// Persistent Batch Render Queue
// ============================================================================

void ReplayManager::ensureQueueLoaded() {
    if (m_queueLoaded) return;
    m_queueLoaded = true;
    m_renderQueue.clear();

    auto path = getRenderQueueFilePath();
    std::ifstream in(path);
    if (!in.is_open()) return;
    std::ostringstream ss;
    ss << in.rdbuf();

    auto parsed = matjson::parse(ss.str());
    if (!parsed || !parsed.unwrap().isArray()) return;

    auto const& arr = parsed.unwrap().asArray().unwrap();
    for (auto const& v : arr) {
        if (!v.isObject()) continue;
        RenderQueueItem item;
        item.levelID = static_cast<int32_t>(v["levelID"].asInt().unwrapOr(0));
        item.levelName = v["levelName"].asString().unwrapOr("");
        item.levelType = static_cast<int32_t>(v["levelType"].asInt().unwrapOr(0));
        item.dailyID = static_cast<int32_t>(v["dailyID"].asInt().unwrapOr(0));
        item.isGauntlet = v["isGauntlet"].asBool().unwrapOr(false);
        item.replayPath = v["replayPath"].asString().unwrapOr("");
        item.durationSeconds = static_cast<float>(v["durationSeconds"].asDouble().unwrapOr(0.0));
        item.inputCount = static_cast<uint32_t>(v["inputCount"].asInt().unwrapOr(0));
        item.wasCBFActive = static_cast<uint8_t>(v["wasCBFActive"].asInt().unwrapOr(0));

        if (item.replayPath.empty()) {
            item.replayPath = getCompletionReplayPath(item.levelID, item.levelName).string();
        }
        // Only keep items whose replay file still exists on disk
        if (!item.levelName.empty() && std::filesystem::exists(item.replayPath)) {
            m_renderQueue.push_back(std::move(item));
        }
    }
}

void ReplayManager::saveQueueToDisk() const {
    auto path = getRenderQueueFilePath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    matjson::Value arr = matjson::Value::array();
    for (auto const& item : m_renderQueue) {
        matjson::Value obj;
        obj["levelID"] = item.levelID;
        obj["levelName"] = item.levelName;
        obj["levelType"] = item.levelType;
        obj["dailyID"] = item.dailyID;
        obj["isGauntlet"] = item.isGauntlet;
        obj["replayPath"] = item.replayPath;
        obj["durationSeconds"] = static_cast<double>(item.durationSeconds);
        obj["inputCount"] = static_cast<int64_t>(item.inputCount);
        obj["wasCBFActive"] = static_cast<int64_t>(item.wasCBFActive);
        arr.push(std::move(obj));
    }

    auto tmpPath = path;
    tmpPath += ".tmp";
    std::ofstream out(tmpPath, std::ios::trunc);
    if (!out.is_open()) return;
    out << arr.dump(2);
    out.flush();
    bool ok = out.good();
    out.close();
    if (!ok) {
        std::filesystem::remove(tmpPath, ec);
        return;
    }
    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmpPath, path, ec);
    }
}

std::vector<RenderQueueItem> const& ReplayManager::renderQueue() {
    ensureQueueLoaded();
    return m_renderQueue;
}

size_t ReplayManager::renderQueueSize() {
    ensureQueueLoaded();
    return m_renderQueue.size();
}

bool ReplayManager::isLevelQueued(int32_t levelID, std::string const& levelName) {
    ensureQueueLoaded();
    for (auto const& item : m_renderQueue) {
        if (queueItemMatches(item, levelID, levelName)) return true;
    }
    return false;
}

bool ReplayManager::enqueueLevel(GJGameLevel* level, ReplayData const& replay) {
    ensureQueueLoaded();
    int32_t lid = level ? level->m_levelID.value() : replay.levelID;
    std::string lname = (level && !std::string(level->m_levelName).empty())
        ? std::string(level->m_levelName)
        : replay.levelName;
    auto path = getCompletionReplayPath(lid, lname);
    if (!std::filesystem::exists(path)) {
        return false;
    }

    RenderQueueItem entry;
    entry.levelID = lid;
    entry.levelName = lname;
    entry.levelType = level ? static_cast<int32_t>(level->m_levelType) : static_cast<int32_t>(GJLevelType::Saved);
    entry.dailyID = level ? level->m_dailyID.value() : 0;
    entry.isGauntlet = level ? level->m_gauntletLevel : false;
    entry.replayPath = path.string();
    entry.durationSeconds = replay.durationSeconds;
    entry.inputCount = static_cast<uint32_t>(replay.inputs.size());
    entry.wasCBFActive = replay.wasCBFActive;
    entry.cachedLevel = level;

    if (level && !std::string(level->m_levelString).empty()) {
        saveLevelCacheForItem(level, lid, lname);
    }

    for (auto& existing : m_renderQueue) {
        if (queueItemMatches(existing, lid, lname)) {
            existing = std::move(entry);
            saveQueueToDisk();
            log::info("DashReplay: updated '{}' in render queue ({} total)", lname, m_renderQueue.size());
            return true;
        }
    }

    m_renderQueue.push_back(std::move(entry));
    saveQueueToDisk();
    refreshMenuBadge();
    log::info("DashReplay: added '{}' to render queue ({} total)", lname, m_renderQueue.size());
    return true;
}

bool ReplayManager::dequeueLevel(int32_t levelID, std::string const& levelName) {
    ensureQueueLoaded();
    auto it = std::find_if(m_renderQueue.begin(), m_renderQueue.end(), [&](RenderQueueItem const& item) {
        return queueItemMatches(item, levelID, levelName);
    });
    if (it == m_renderQueue.end()) return false;
    std::string removedName = it->levelName;
    m_renderQueue.erase(it);
    saveQueueToDisk();
    refreshMenuBadge();
    log::info("DashReplay: removed '{}' from render queue ({} remaining)", removedName, m_renderQueue.size());
    return true;
}

void ReplayManager::removeQueueAt(size_t index) {
    ensureQueueLoaded();
    if (index >= m_renderQueue.size()) return;
    m_renderQueue.erase(m_renderQueue.begin() + static_cast<ptrdiff_t>(index));
    saveQueueToDisk();
    refreshMenuBadge();
}

void ReplayManager::clearRenderQueue() {
    ensureQueueLoaded();
    m_renderQueue.clear();
    saveQueueToDisk();
    refreshMenuBadge();
}

void ReplayManager::registerMenuBadge(CCLabelBMFont* badge) {
    m_menuBadge = badge;
    refreshMenuBadge();
}

void ReplayManager::refreshMenuBadge() {
    if (auto badge = m_menuBadge.lock()) {
        size_t count = renderQueueSize();
        if (count > 0) {
            badge->setString(fmt::format("Q:{}", count).c_str());
            badge->setColor({110, 255, 140});
        } else {
            badge->setString("Q");
            badge->setColor({220, 220, 220});
        }
    }
}

void ReplayManager::saveLevelCacheForItem(GJGameLevel* level, int32_t levelID, std::string const& levelName) const {
    if (!level || std::string(level->m_levelString).empty()) return;
    auto path = getLevelCachePath(levelID, levelName);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    matjson::Value obj;
    obj["levelID"] = level->m_levelID.value();
    obj["levelName"] = std::string(level->m_levelName);
    obj["levelString"] = std::string(level->m_levelString);
    obj["creatorName"] = std::string(level->m_creatorName);
    obj["audioTrack"] = level->m_audioTrack;
    obj["songID"] = level->m_songID;
    obj["songIDs"] = std::string(level->m_songIDs);
    obj["sfxIDs"] = std::string(level->m_sfxIDs);
    obj["levelType"] = static_cast<int32_t>(level->m_levelType);
    obj["levelLength"] = level->m_levelLength;
    obj["levelVersion"] = level->m_levelVersion;
    obj["gameVersion"] = level->m_gameVersion;
    obj["objectCount"] = level->m_objectCount.value();
    obj["twoPlayerMode"] = level->m_twoPlayerMode;
    obj["lowDetailMode"] = level->m_lowDetailMode;
    obj["lowDetailModeToggled"] = level->m_lowDetailModeToggled;
    obj["disableShake"] = level->m_disableShake;
    obj["disableShakeToggled"] = level->m_disableShakeToggled;
    obj["coins"] = level->m_coins;
    obj["dailyID"] = level->m_dailyID.value();
    obj["gauntletLevel"] = level->m_gauntletLevel;

    auto tmpPath = path;
    tmpPath += ".tmp";
    std::ofstream out(tmpPath, std::ios::trunc);
    if (!out.is_open()) return;
    out << obj.dump(0);
    out.flush();
    bool ok = out.good();
    out.close();
    if (!ok) {
        std::filesystem::remove(tmpPath, ec);
        return;
    }
    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmpPath, path, ec);
    }
}

GJGameLevel* ReplayManager::loadLevelFromCache(RenderQueueItem const& item) const {
    auto path = getLevelCachePath(item.levelID, item.levelName);
    std::ifstream in(path);
    if (!in.is_open()) return nullptr;
    std::ostringstream ss;
    ss << in.rdbuf();

    auto parsed = matjson::parse(ss.str());
    if (!parsed || !parsed.unwrap().isObject()) return nullptr;
    auto const& v = parsed.unwrap();

    std::string levelStr = v["levelString"].asString().unwrapOr("");
    if (levelStr.empty()) return nullptr;

    int32_t cachedId = static_cast<int32_t>(v["levelID"].asInt().unwrapOr(item.levelID));
    if (item.levelID > 0 && cachedId != item.levelID) return nullptr;

    auto* lvl = GJGameLevel::create();
    if (!lvl) return nullptr;
    lvl->m_levelID = cachedId;
    lvl->m_levelName = v["levelName"].asString().unwrapOr(item.levelName);
    lvl->m_levelString = std::move(levelStr);
    lvl->m_creatorName = v["creatorName"].asString().unwrapOr("");
    lvl->m_audioTrack = static_cast<int>(v["audioTrack"].asInt().unwrapOr(0));
    lvl->m_songID = static_cast<int>(v["songID"].asInt().unwrapOr(0));
    lvl->m_songIDs = v["songIDs"].asString().unwrapOr("");
    lvl->m_sfxIDs = v["sfxIDs"].asString().unwrapOr("");
    lvl->m_levelType = static_cast<GJLevelType>(v["levelType"].asInt().unwrapOr(item.levelType));
    lvl->m_levelLength = static_cast<int>(v["levelLength"].asInt().unwrapOr(0));
    lvl->m_levelVersion = static_cast<int>(v["levelVersion"].asInt().unwrapOr(1));
    lvl->m_gameVersion = static_cast<int>(v["gameVersion"].asInt().unwrapOr(22));
    lvl->m_objectCount = static_cast<int>(v["objectCount"].asInt().unwrapOr(0));
    lvl->m_twoPlayerMode = v["twoPlayerMode"].asBool().unwrapOr(false);
    lvl->m_lowDetailMode = v["lowDetailMode"].asBool().unwrapOr(false);
    lvl->m_lowDetailModeToggled = v["lowDetailModeToggled"].asBool().unwrapOr(false);
    lvl->m_disableShake = v["disableShake"].asBool().unwrapOr(false);
    lvl->m_disableShakeToggled = v["disableShakeToggled"].asBool().unwrapOr(false);
    lvl->m_coins = static_cast<int>(v["coins"].asInt().unwrapOr(0));
    lvl->m_dailyID = static_cast<int>(v["dailyID"].asInt().unwrapOr(item.dailyID));
    lvl->m_gauntletLevel = v["gauntletLevel"].asBool().unwrapOr(item.isGauntlet);
    lvl->m_dontSave = true;
    return lvl;
}

GJGameLevel* ReplayManager::resolveLevelForQueueItem(RenderQueueItem const& item) const {
    auto isValidMatch = [&](GJGameLevel* lvl) -> bool {
        if (!lvl || std::string(lvl->m_levelString).empty()) return false;
        if (item.levelID > 0) return lvl->m_levelID.value() == item.levelID;
        return std::string(lvl->m_levelName) == item.levelName;
    };

    if (isValidMatch(item.cachedLevel.data())) {
        return item.cachedLevel.data();
    }

    auto* glm = GameLevelManager::sharedState();
    if (item.levelID > 0 && glm) {
        if (item.levelType == static_cast<int32_t>(GJLevelType::Main)) {
            if (auto* mainLvl = glm->getMainLevel(item.levelID, false); isValidMatch(mainLvl)) {
                return mainLvl;
            }
        }
        if (auto* saved = glm->getSavedLevel(item.levelID); isValidMatch(saved)) {
            return saved;
        }
        auto findInDict = [&](CCDictionary* dict) -> GJGameLevel* {
            if (!dict) return nullptr;
            auto checkObj = [&](CCObject* obj) -> GJGameLevel* {
                if (auto* lvl = typeinfo_cast<GJGameLevel*>(obj)) {
                    if (isValidMatch(lvl)) return lvl;
                }
                return nullptr;
            };
            if (dict->m_eDictType == CCDictionary::kCCDictInt) {
                for (auto [key, obj] : CCDictionaryExt<int, CCObject*>(dict)) {
                    (void)key;
                    if (auto* lvl = checkObj(obj)) return lvl;
                }
            } else if (dict->m_eDictType == CCDictionary::kCCDictStr) {
                for (auto [key, obj] : CCDictionaryExt<std::string_view, CCObject*>(dict)) {
                    (void)key;
                    if (auto* lvl = checkObj(obj)) return lvl;
                }
            }
            return nullptr;
        };
        if (auto* l = findInDict(glm->m_onlineLevels)) return l;
        if (auto* l = findInDict(glm->m_dailyLevels)) return l;
        if (auto* l = findInDict(glm->m_gauntletLevels)) return l;
    }

    if (item.levelID <= 0) {
        if (auto* llm = LocalLevelManager::sharedState(); llm && llm->m_localLevels) {
            for (auto* lvl : CCArrayExt<GJGameLevel*>(llm->m_localLevels)) {
                if (isValidMatch(lvl)) return lvl;
            }
        }
    }

    // Offline fallback: reconstruct from DashReplay's local level snapshot saved on completion/enqueue
    if (auto* cached = loadLevelFromCache(item); isValidMatch(cached)) {
        log::info("DashReplay: loaded '{}' (id={}) from local level cache", item.levelName, item.levelID);
        return cached;
    }

    return nullptr;
}

void ReplayManager::popActiveQueueItem() {
    auto it = std::find_if(m_renderQueue.begin(), m_renderQueue.end(), [&](RenderQueueItem const& item) {
        return queueItemMatches(item, m_queueActiveLevelID, m_queueActiveLevelName);
    });
    if (it != m_renderQueue.end()) {
        m_renderQueue.erase(it);
        saveQueueToDisk();
        refreshMenuBadge();
    }
}

bool ReplayManager::startRenderQueue(std::string& outError) {
    ensureQueueLoaded();
    // Self-heal stale m_queueRunning if nothing is actually running or pending
    if (m_queueRunning &&
        !isReplaying() &&
        !m_hasPendingTask &&
        !m_queueWaitingToLaunchNext &&
        !OfflineRenderer::get().isBusy() &&
        PlayLayer::get() == nullptr) {
        log::warn("DashReplay: resetting stale m_queueRunning flag");
        m_queueRunning = false;
    }
    if (m_queueRunning) {
        outError = "Render queue is already running.";
        return false;
    }
    if (OfflineRenderer::get().isBusy() || m_hasPendingTask || isReplaying()) {
        outError = "Another export is currently active or finalizing.\nPlease wait a few seconds and try again.";
        return false;
    }
    if (m_renderQueue.empty()) {
        outError = "Render queue is empty.\nBeat a level and click '+ Queue' first!";
        return false;
    }
    if (!OfflineRenderer::checkOutputDirWritable(resolveOutputDir(), outError)) {
        return false;
    }

    m_queueRunning = true;
    m_queueWaitingToLaunchNext = false;
    m_queueItemFinalizing = false;
    m_queueItemDesyncAborted = false;
    m_queueUserCancelled = false;
    m_queueLaunchDelay = 0.0f;
    m_queueTotalAtStart = m_renderQueue.size();
    m_queueProcessed = 0;
    m_queueResults.clear();
    m_pendingAlert.reset();

    log::info("DashReplay: starting Render Queue batch ({} levels)", m_queueTotalAtStart);
    startNextQueuedRender();
    return true;
}

void ReplayManager::startNextQueuedRender() {
    if (!m_queueRunning) return;

    while (!m_renderQueue.empty()) {
        RenderQueueItem item = m_renderQueue.front();
        m_queueActiveLevelID = item.levelID;
        m_queueActiveLevelName = item.levelName;

        auto replay = loadReplayFromFile(item.replayPath);
        if (!replay) {
            log::warn("DashReplay: queue skipping '{}' — replay file missing or unreadable", item.levelName);
            m_queueResults.push_back({item.levelName, false, "Replay file missing"});
            m_queueProcessed++;
            m_renderQueue.erase(m_renderQueue.begin());
            saveQueueToDisk();
            continue;
        }

        GJGameLevel* level = resolveLevelForQueueItem(item);
        if (!level || std::string(level->m_levelString).empty()) {
            log::warn("DashReplay: queue skipping '{}' (id={}) — level data not cached locally", item.levelName, item.levelID);
            m_queueResults.push_back({item.levelName, false, "Level not downloaded locally"});
            m_queueProcessed++;
            m_renderQueue.erase(m_renderQueue.begin());
            saveQueueToDisk();
            continue;
        }

        log::info("DashReplay: queue launching {}/{} '{}'",
            m_queueProcessed + 1, m_queueTotalAtStart, item.levelName);
        m_queueItemDesyncAborted = false;
        m_queueUserCancelled = false;
        requestRenderForLevel(level, std::move(*replay), nullptr);
        return;
    }

    finishRenderQueue(false);
}

void ReplayManager::tickQueueAdvance(float dt) {
    if (!m_queueRunning || !m_queueWaitingToLaunchNext) return;
    if (PlayLayer::get() != nullptr) return;
    if (OfflineRenderer::get().isBusy() || m_hasPendingTask) return;

    auto* dir = CCDirector::sharedDirector();
    auto* running = dir ? dir->getRunningScene() : nullptr;
    if (!running || typeinfo_cast<CCTransitionScene*>(running) != nullptr) return;

    m_queueLaunchDelay -= std::clamp(dt, 0.0f, 0.1f);
    if (m_queueLaunchDelay > 0.0f) return;

    m_queueWaitingToLaunchNext = false;
    startNextQueuedRender();
}

void ReplayManager::finishRenderQueue(bool cancelledByUser) {
    m_queueRunning = false;
    m_queueWaitingToLaunchNext = false;
    m_queueItemFinalizing = false;
    m_queueItemDesyncAborted = false;
    m_queueUserCancelled = false;
    refreshMenuBadge();

    size_t okCount = 0;
    size_t failCount = 0;
    for (auto const& r : m_queueResults) {
        if (r.success) okCount++;
        else failCount++;
    }

    std::string header;
    if (cancelledByUser) {
        header = fmt::format("<cy>Render Queue stopped by user</c> ({} exported, {} remaining in queue)",
            okCount, m_renderQueue.size());
    } else if (failCount == 0) {
        header = fmt::format("<cg>Render Queue complete! All {} videos exported!</c>", okCount);
    } else {
        header = fmt::format("<cy>Render Queue finished:</c> <cg>{} succeeded</c>, <cr>{} failed</c>",
            okCount, failCount);
    }

    std::string lines;
    constexpr size_t kMaxShown = 10;
    for (size_t i = 0; i < m_queueResults.size() && i < kMaxShown; ++i) {
        auto const& r = m_queueResults[i];
        lines += fmt::format("\n{} <cl>{}</c> ({})",
            r.success ? "<cg>[OK]</c>" : "<cr>[FAIL]</c>",
            r.levelName,
            r.detail);
    }
    if (m_queueResults.size() > kMaxShown) {
        lines += fmt::format("\n... and {} more", m_queueResults.size() - kMaxShown);
    }
    if (okCount > 0) {
        lines += fmt::format("\n\nFolder: <cl>{}</c>", resolveOutputDir().string());
    }

    log::info("DashReplay: Render Queue finished (cancelled={}, ok={}, fail={}, remaining={})",
        cancelledByUser, okCount, failCount, m_renderQueue.size());
    presentAlert("DashReplay Render Queue", header + lines);
}

void ReplayManager::appendDriftLog(std::string const& line) {
    auto path = std::filesystem::path(Mod::get()->getSaveDir().c_str()) / "drift.log";
    std::ofstream out(path, m_driftLogReset ? (std::ios::out | std::ios::trunc) : (std::ios::out | std::ios::app));
    if (!out.is_open()) return;
    if (m_driftLogReset) {
        out << fmt::format("# {} replay of '{}' (id {}) CBF={} plat={} splices={} totalSteps={} anchors={} inputs={}\n",
            m_mode == ManagerMode::Rendering ? "export" : "dry-run", m_activeReplay.levelName, m_activeReplay.levelID,
            m_activeReplay.wasCBFActive, (m_activeReplay.flags & kReplayFlagPlatformer) ? 1 : 0,
            m_activeReplay.checkpoints.size(), m_activeReplay.totalSteps, m_activeReplay.anchors.size(), m_activeReplay.inputs.size());
        m_driftLogReset = false;
    }
    out << line << "\n";
    m_driftLogLines++;
}

void ReplayManager::logDeathContext(PlayLayer* pl, char const* why) {
    if (!pl || !pl->m_player1) return;
    auto* p = pl->m_player1;
    // nearest recorded anchor at or before the current step
    PhysicsAnchor const* best = nullptr;
    for (auto const& a : m_activeReplay.anchors) {
        if (a.step <= m_stepIndex) best = &a; else break;
    }
    auto pos = p->getPosition();
    appendDriftLog(fmt::format(
        "DEATH/END ({}) step={} t={:.2f}s pos=({:.1f},{:.1f}) yvel={:.2f} percent={} mode[ship={} ufo={} ball={} wave={} robot={} spider={} swing={}] "
        "nearestAnchor(step={} x={:.1f} y={:.1f}) lastInput(step={} down={})",
        why, m_stepIndex, m_stepIndex / 240.0, pos.x, pos.y, static_cast<float>(p->m_yVelocity), pl->getCurrentPercentInt(),
        p->m_isShip, p->m_isBird, p->m_isBall, p->m_isDart, p->m_isRobot, p->m_isSpider, p->m_isSwing,
        best ? best->step : 0, best ? best->p1x : 0.f, best ? best->p1y : 0.f, m_lastInjStep, m_lastInjDown));
}

} // namespace dashreplay
