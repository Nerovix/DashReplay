#pragma once

#include <Geode/Geode.hpp>
#include <string>

namespace dashreplay {

enum class RiskLevel {
    Low,    // Green: highly deterministic
    Medium, // Yellow: has random/dual/area triggers (handled, recommend dry-run)
    High    // Red: heavy RNG/2P/collision complexity (strongly recommend dry-run + DashRec backup)
};

struct LevelScanReport {
    RiskLevel risk = RiskLevel::Low;
    bool scannedObjects = false;
    int objectCount = 0;
    int randomTriggers = 0;
    int advRandomTriggers = 0;
    int sequenceTriggers = 0;
    int dualPortals = 0;
    int collisionBlocks = 0;
    int areaTriggers = 0;
    bool twoPlayerMode = false;
    bool cbfLoaded = false;

    std::string shortBadge() const;
    std::string detailedSummary() const;
    cocos2d::ccColor3B badgeColor() const;
};

LevelScanReport scanLevelDeterminism(GJGameLevel* level);

} // namespace dashreplay
