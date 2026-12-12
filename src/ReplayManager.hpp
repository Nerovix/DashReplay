#pragma once

#include "ReplayData.hpp"
#include "OfflineRenderer.hpp"
#include <Geode/Geode.hpp>
#include <optional>
#include <string>
#include <unordered_map>

namespace dashreplay {

enum class ManagerMode {
    Recording,  // Silent passive recording during normal/practice gameplay
    Verifying,  // Fast dry-run verification (measures max drift without encoding video)
    Rendering   // Offline frame-by-frame video export with optional Desync Guard
};

struct VerifySummary {
    bool completedReplay = false;
    bool diedEarly = false;
    float maxDriftPx = 0.0f;
    uint32_t anchorsChecked = 0;
    uint32_t randomsReplayed = 0;
    uint32_t stepsReplayed = 0;
    uint32_t totalExpectedSteps = 0;
};

class ReplayManager {
public:
    static ReplayManager& get();

    ManagerMode mode() const { return m_mode; }
    bool isReplaying() const { return m_mode == ManagerMode::Verifying || m_mode == ManagerMode::Rendering; }
    bool hasPendingTask() const { return m_hasPendingTask; }
    bool isInjectingInput() const { return m_injectingInput; }
    bool isSplittingSubstep() const { return m_splittingSubstep; }

    // Queue an export or dry-run verify before entering PlayLayer (via LevelInfoLayer::onPlay when available)
    void requestRenderForLevel(GJGameLevel* level, ReplayData replay, LevelInfoLayer* levelInfo = nullptr);
    void requestVerifyForLevel(GJGameLevel* level, ReplayData replay, LevelInfoLayer* levelInfo = nullptr);
    void cancelActiveTask(PlayLayer* pl = nullptr);

    // Safe scene-transition-aware alert presentation
    void presentAlert(std::string title, std::string body);
    void showPendingAlertIfReady();

    // Lifecycle hooks called from Hooks.cpp
    void onPlayLayerBeforeReset(PlayLayer* pl);
    void onPlayLayerReset(PlayLayer* pl);
    void onPlayLayerComplete(PlayLayer* pl);
    void onPlayLayerDestroyPlayer(PlayLayer* pl, PlayerObject* player);
    void onPlayLayerQuit(PlayLayer* pl);
    void onTogglePracticeMode(bool practiceMode);

    // Physics / Input / RNG hooks
    void onPhysicsStepBegin(GJBaseGameLayer* bgl, float dt);
    void onPlayerSubstepAccumulate(PlayerObject* player, float stepDelta);
    void onLiveButton(GJBaseGameLayer* bgl, bool down, int button, bool isPlayer1);
    int onRandomTrigger(RandTriggerGameObject* trigger, int originalResult);

    // Per-trigger deterministic RNG for Random (1912) / Advanced Random (2068) triggers.
    // Returns true if the global fast_rand seed was swapped (caller must call endRandomTrigger).
    bool beginRandomTrigger(GameObject* trigger, uint64_t& savedSeed);
    void endRandomTrigger(uint64_t savedSeed);

    // CBF-faithful rotation fix (mirrors Click Between Frames' updateRotation hook)
    bool handleUpdateRotation(PlayerObject* player, std::function<void(float)> const& origRotate);

    // Replay playback inside PlayerObject::update (supports CBF-exact sub-step injection)
    bool handlePlayerReplayUpdate(PlayerObject* player, float stepDelta, std::function<void(float)> const& origUpdate);

    // Unified scheduler frame stepping inside CCScheduler::update (syncs animations + physics!)
    bool handleSchedulerUpdate(float dt, std::function<void(float)> const& origUpdate);

    uint32_t currentStep() const { return m_stepIndex; }
    uint32_t renderCorrections() const { return m_desyncCorrections; }

    static std::filesystem::path resolveOutputDir();

private:
    ReplayManager() = default;

    bool matchesPendingLevel(GJGameLevel* level) const;
    void setCBFSoftDisabled(bool disabled);
    void recordPhysicsAnchor(GJBaseGameLayer* bgl);
    void checkOrCorrectAnchor(GJBaseGameLayer* bgl);
    void injectButtonTracked(GJBaseGameLayer* bgl, bool down, int button, bool isPlayer1);
    void restoreHeldButtonsAfterResume(GJBaseGameLayer* bgl);
    void injectStepInputsAtBoundary(GJBaseGameLayer* bgl, uint32_t step, float maxSubFrac);
    void finishVerification(PlayLayer* pl, bool died);
    void finishRendering(PlayLayer* pl, bool diedEarly);
    bool tryWarmupRetry(PlayLayer* pl);
    void captureAttemptState(PlayLayer* pl);
    void restoreAttemptStateBeforeReset(PlayLayer* pl);
    void verifyAttemptStateAfterReset(PlayLayer* pl);
    void appendHistory(std::string const& kind, std::string const& result, std::string const& extra);
    void appendDriftLog(std::string const& line);
    void appendRecLog(std::string const& line);
    void logDeathContext(PlayLayer* pl, char const* why);
    uint32_t firstPressStep() const;

    ManagerMode m_mode = ManagerMode::Recording;
    bool m_hasPendingTask = false;
    ManagerMode m_pendingMode = ManagerMode::Recording;
    ReplayData m_pendingReplay;

    ReplayData m_activeReplay; // Currently recording OR currently replaying
    uint32_t m_stepIndex = 0;
    float m_stepAccumDt = 0.0f;
    float m_currentFullStepDt = 1.0f / 240.0f;

    // Replay playback cursors
    size_t m_inputCursor = 0;
    size_t m_randomCursor = 0;
    size_t m_anchorCursor = 0;
    bool m_injectingInput = false;
    bool m_splittingSubstep = false;

    // CBF restore state
    bool m_cbfWasSoftDisabled = false;
    bool m_cbfToggledByUs = false;

    // Verification & Desync Guard stats
    float m_maxDriftPx = 0.0f;
    uint32_t m_anchorsChecked = 0;
    uint32_t m_randomsReplayed = 0;
    uint32_t m_desyncCorrections = 0;

    // Offline rendering & scheduler clock
    bool m_inSchedulerStep = false;
    bool m_wasPausedInReplay = false;
    bool m_heldButtons[2][4] = {};

    // CBF-faithful sub-step replay state
    bool m_cbfMidStep = false;
    bool m_cbfP1Split = false;
    bool m_cbfP2Split = false;
    bool m_cbfP2Handled = false;
    float m_cbfRotationDelta = 0.0f;
    cocos2d::CCPoint m_cbfP1Pos;
    cocos2d::CCPoint m_cbfP2Pos;

    // Attempt seed + per-trigger RNG activation counters
    uint64_t m_attemptSeed = 0;
    bool m_perTriggerRng = false;
    std::unordered_map<uint64_t, uint32_t> m_randActivations;

    // Warm-up retries for levels that kill the player on attempt 1 by design
    uint32_t m_warmupRetries = 0;
    bool m_restoreAttemptState = false;
    std::string m_restoreLog;

    // Diagnostics: where does replay first diverge from the recording?
    uint32_t m_lastInjStep = 0;
    int m_lastInjDown = -1;
    int m_driftLogLines = 0;
    uint32_t m_softCorrections = 0;
    double m_prevStepX = 0.0;
    double m_prevStepAdv = 0.0;
    int m_stepAdvLogLines = 0;
    // Recording-side diagnostics (record_adv.log): which live steps moved the player by a non-constant amount?
    double m_recPrevX = 0.0;
    double m_recPrevAdv = 0.0;
    int m_recAdvLines = 0;
    uint32_t m_lastLiveStep = 0;
    float m_lastLiveSub = 0.f;
    int m_lastLiveDown = -1;
    bool m_driftLogReset = true;

    double m_renderTime = 0.0;
    double m_postCompleteTime = 0.0;
    bool m_renderHitComplete = false;
    float m_endDelaySeconds = 2.5f;
    uint16_t m_renderFps = 60;
    std::string m_renderLevelName;
    // Pending alert to display cleanly after scene transitions finish
    std::optional<std::pair<std::string, std::string>> m_pendingAlert;
};

} // namespace dashreplay
