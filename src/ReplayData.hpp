#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dashreplay {

struct InputEvent {
    uint32_t step = 0;       // 240Hz physics tick index
    float subFrac = 0.0f;    // CBF sub-step fraction [0.0, 1.0)
    uint8_t button = 1;      // PlayerButton (1 = Jump, 2 = Left, 3 = Right)
    uint8_t down = 0;        // 1 = press, 0 = release
    uint8_t isPlayer1 = 1;   // 1 = P1, 0 = P2
    uint8_t reserved = 0;
};

struct RandomEvent {
    uint32_t step = 0;
    int32_t triggerUID = 0;
    int32_t chosenGroupID = 0;
};

struct PhysicsAnchor {
    uint32_t step = 0;
    float p1x = 0.0f;
    float p1y = 0.0f;
    float p1yVel = 0.0f;
    float p1rot = 0.0f;
    uint8_t p1Flipped = 0;
    uint8_t isDual = 0;
    uint8_t p2Flipped = 0;
    uint8_t reserved = 0;
    float p2x = 0.0f;
    float p2y = 0.0f;
    float p2yVel = 0.0f;
    float p2rot = 0.0f;
};

struct StepScaleEvent {
    uint32_t step = 0;
    float totalFactor = 1.0f; // Total PlayerObject::update delta factor on this step (e.g. >1.0 under macOS CBF negative-fmod)
};

struct CheckpointSpliceEvent {
    uint32_t step = 0;         // 240Hz step index at PlayLayer::processCheckpoints()
    int32_t checkpointUID = 0; // CheckpointGameObject::m_uniqueID / CheckpointObject::m_uniqueID
    uint64_t segmentSeed = 0;  // Deterministic RNG seed used by the winning segment after respawning here
};

static_assert(sizeof(InputEvent) == 12 && std::is_trivially_copyable_v<InputEvent>, "InputEvent ABI mismatch");
static_assert(sizeof(RandomEvent) == 12 && std::is_trivially_copyable_v<RandomEvent>, "RandomEvent ABI mismatch");
static_assert(sizeof(PhysicsAnchor) == 40 && std::is_trivially_copyable_v<PhysicsAnchor>, "PhysicsAnchor ABI mismatch");
static_assert(sizeof(StepScaleEvent) == 8 && std::is_trivially_copyable_v<StepScaleEvent>, "StepScaleEvent ABI mismatch");
static_assert(sizeof(CheckpointSpliceEvent) == 16 && std::is_trivially_copyable_v<CheckpointSpliceEvent>, "CheckpointSpliceEvent ABI mismatch");

// ReplayData::flags bits (format v2+)
constexpr uint32_t kReplayFlagPerTriggerRng  = 1u << 0; // Random triggers reseeded per (trigger, activation)
constexpr uint32_t kReplayFlagHasAttemptState = 1u << 1; // attemptNumber / persistent items captured
constexpr uint32_t kReplayFlagTrueSubstepPos = 1u << 2; // Anchors record live getPosition() (frame-drop invariant)
constexpr uint32_t kReplayFlagHasStepScales  = 1u << 3; // v3 stepScales table present (exact CBF substep total factor)
constexpr uint32_t kReplayFlagPlatformer     = 1u << 4; // v4 Platformer mode replay (supports checkpoint splice boundaries)

struct ReplayData {
    int32_t levelID = 0;
    std::string levelName;
    std::string author;
    uint64_t rngSeed = 0;
    int64_t recordedAtUnix = 0;
    float tps = 240.0f;
    float durationSeconds = 0.0f;
    uint32_t totalSteps = 0;
    uint8_t wasCBFActive = 0;
    uint8_t isCompleted = 0;
    uint8_t isPractice = 0;
    uint8_t maxPercent = 0;

    // v2: level-state snapshot at the START of the recorded attempt, so levels that behave
    // differently on attempt 1 (Attempts item compare / persistent items) replay identically.
    uint32_t flags = 0;
    int32_t attemptNumber = 0;
    std::string persistentState;
    std::vector<std::pair<int32_t, int32_t>> itemCounts;

    std::vector<InputEvent> inputs;
    std::vector<RandomEvent> randoms;
    std::vector<PhysicsAnchor> anchors;
    std::vector<StepScaleEvent> stepScales;
    std::vector<CheckpointSpliceEvent> checkpoints;

    void clear() {
        rngSeed = 0;
        recordedAtUnix = 0;
        durationSeconds = 0.0f;
        totalSteps = 0;
        wasCBFActive = 0;
        isCompleted = 0;
        isPractice = 0;
        maxPercent = 0;
        flags = 0;
        attemptNumber = 0;
        persistentState.clear();
        itemCounts.clear();
        inputs.clear();
        randoms.clear();
        anchors.clear();
        stepScales.clear();
        checkpoints.clear();
    }
};

std::filesystem::path getReplayDir();
std::filesystem::path getCompletionReplayPath(int32_t levelID, std::string const& levelName);
std::filesystem::path getPracticeReplayPath(int32_t levelID, std::string const& levelName);
std::filesystem::path getPlatformerDraftPath(int32_t levelID, std::string const& levelName);
std::filesystem::path getPlatformerDraftMetaPath(int32_t levelID, std::string const& levelName);

bool saveReplayToFile(ReplayData const& replay, std::filesystem::path const& path);
std::optional<ReplayData> loadReplayFromFile(std::filesystem::path const& path);

} // namespace dashreplay
