#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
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

static_assert(sizeof(InputEvent) == 12 && std::is_trivially_copyable_v<InputEvent>, "InputEvent ABI mismatch");
static_assert(sizeof(RandomEvent) == 12 && std::is_trivially_copyable_v<RandomEvent>, "RandomEvent ABI mismatch");
static_assert(sizeof(PhysicsAnchor) == 40 && std::is_trivially_copyable_v<PhysicsAnchor>, "PhysicsAnchor ABI mismatch");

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

    std::vector<InputEvent> inputs;
    std::vector<RandomEvent> randoms;
    std::vector<PhysicsAnchor> anchors;

    void clear() {
        rngSeed = 0;
        recordedAtUnix = 0;
        durationSeconds = 0.0f;
        totalSteps = 0;
        wasCBFActive = 0;
        isCompleted = 0;
        isPractice = 0;
        maxPercent = 0;
        inputs.clear();
        randoms.clear();
        anchors.clear();
    }
};

std::filesystem::path getReplayDir();
std::filesystem::path getCompletionReplayPath(int32_t levelID, std::string const& levelName);
std::filesystem::path getPracticeReplayPath(int32_t levelID, std::string const& levelName);

bool saveReplayToFile(ReplayData const& replay, std::filesystem::path const& path);
std::optional<ReplayData> loadReplayFromFile(std::filesystem::path const& path);

} // namespace dashreplay
