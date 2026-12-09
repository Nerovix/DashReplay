#include "LevelScanner.hpp"

#include <Geode/utils/string.hpp>
#include <sstream>

using namespace geode::prelude;

namespace dashreplay {

std::string LevelScanReport::shortBadge() const {
    switch (risk) {
        case RiskLevel::Low:    return "SAFE";
        case RiskLevel::Medium: return "CHECK";
        case RiskLevel::High:   return "RISKY";
    }
    return "SAFE";
}

cocos2d::ccColor3B LevelScanReport::badgeColor() const {
    switch (risk) {
        case RiskLevel::Low:    return {80, 225, 110};
        case RiskLevel::Medium: return {255, 200, 60};
        case RiskLevel::High:   return {255, 85, 85};
    }
    return {80, 225, 110};
}

std::string LevelScanReport::detailedSummary() const {
    std::string riskText;
    switch (risk) {
        case RiskLevel::Low:
            riskText = "<cg>LOW RISK (Highly Deterministic)</c>";
            break;
        case RiskLevel::Medium:
            riskText = "<cy>MEDIUM RISK (Dry-Run Recommended)</c>";
            break;
        case RiskLevel::High:
            riskText = "<cr>HIGH RISK (Test Dry-Run + Use DashRec Backup)</c>";
            break;
    }

    std::string out = fmt::format("Determinism: {}\n", riskText);
    out += fmt::format("Objects: {} | Dual Portals: {} | 2P: {}\n",
        objectCount, dualPortals, twoPlayerMode ? "Yes" : "No");
    out += fmt::format("Random Triggers: {} | Adv. Random: {} | Sequence: {}\n",
        randomTriggers, advRandomTriggers, sequenceTriggers);
    out += fmt::format("Collision Triggers: {} | Area Triggers: {}\n",
        collisionBlocks, areaTriggers);
    out += fmt::format("CBF Active: {} (Sub-step capture + Desync Guard enabled)",
        cbfLoaded ? "Yes" : "No");

    if (!scannedObjects) {
        out += "\n<co>Note: Download level first to inspect triggers.</c>";
    }
    return out;
}

LevelScanReport scanLevelDeterminism(GJGameLevel* level) {
    LevelScanReport report;
    if (!level) return report;

    report.objectCount = level->m_objectCount.value();
    report.twoPlayerMode = level->m_twoPlayerMode;

    if (auto* cbf = Loader::get()->getLoadedMod("syzzi.click_between_frames")) {
        report.cbfLoaded = !cbf->getSettingValue<bool>("soft-toggle");
    }

    std::string compressed = level->m_levelString;
    if (compressed.empty()) {
        report.scannedObjects = false;
        report.risk = report.twoPlayerMode ? RiskLevel::Medium : RiskLevel::Low;
        return report;
    }

    std::string raw = ZipUtils::decompressString(compressed, false, 0);
    if (raw.empty()) {
        // Uncompressed local level string
        raw = compressed;
    }

    report.scannedObjects = true;

    // Fast linear scan of GD object strings separated by ';'
    // Object ID is key '1' (e.g. "1,1912,2,...")
    size_t pos = 0;
    bool firstSection = true; // Skip level header before first ';'
    while (pos < raw.size()) {
        size_t semi = raw.find(';', pos);
        if (semi == std::string::npos) semi = raw.size();

        if (!firstSection && semi > pos) {
            std::string_view obj(raw.data() + pos, semi - pos);
            // Parse key,value pairs to find key == "1"
            size_t cur = 0;
            while (cur < obj.size()) {
                size_t c1 = obj.find(',', cur);
                if (c1 == std::string_view::npos) break;
                size_t c2 = obj.find(',', c1 + 1);
                if (c2 == std::string_view::npos) c2 = obj.size();

                std::string_view key = obj.substr(cur, c1 - cur);
                if (key == "1") {
                    std::string_view val = obj.substr(c1 + 1, c2 - (c1 + 1));
                    int objID = 0;
                    for (char ch : val) {
                        if (ch >= '0' && ch <= '9') objID = objID * 10 + (ch - '0');
                        else break;
                    }
                    switch (objID) {
                        case 1912: report.randomTriggers++; break;
                        case 2068: report.advRandomTriggers++; break;
                        case 3607: report.sequenceTriggers++; break;
                        case 286:  report.dualPortals++; break;
                        case 1815:
                        case 1816:
                        case 3609: report.collisionBlocks++; break;
                        case 3006:
                        case 3007:
                        case 3008:
                        case 3009:
                        case 3010: report.areaTriggers++; break;
                        default: break;
                    }
                    break;
                }
                cur = (c2 < obj.size()) ? c2 + 1 : obj.size();
            }
        }
        firstSection = false;
        pos = (semi < raw.size()) ? semi + 1 : raw.size();
    }

    int totalRandom = report.randomTriggers + report.advRandomTriggers;
    int score = 0;
    if (totalRandom > 0) score += 2;
    if (totalRandom >= 10) score += 2;
    if (report.sequenceTriggers > 0) score += 1;
    if (report.twoPlayerMode) score += 2;
    if (report.dualPortals > 0) score += 1;
    if (report.collisionBlocks >= 15) score += 1;
    if (report.areaTriggers >= 30) score += 1;

    if (score >= 4) {
        report.risk = RiskLevel::High;
    } else if (score >= 2) {
        report.risk = RiskLevel::Medium;
    } else {
        report.risk = RiskLevel::Low;
    }
    return report;
}

} // namespace dashreplay
