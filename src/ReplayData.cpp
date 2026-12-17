#include "ReplayData.hpp"

#include <Geode/Geode.hpp>
#include <cmath>
#include <fstream>

using namespace geode::prelude;

namespace dashreplay {

namespace {
constexpr uint32_t kReplayMagic = 0x50525244; // 'DRRP'
constexpr uint32_t kReplayVersion = 4;
constexpr uint32_t kReplayMinVersion = 1;

std::string sanitizeKey(int32_t levelID, std::string const& levelName) {
    if (levelID > 0) {
        return fmt::format("lvl_{}", levelID);
    }
    std::string clean;
    for (char c : levelName) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') {
            clean.push_back(c);
        }
    }
    if (clean.empty()) clean = "local";
    return fmt::format("local_{}", clean);
}

template <typename T>
void writePod(std::ofstream& out, T const& v) {
    out.write(reinterpret_cast<char const*>(&v), sizeof(T));
}

template <typename T>
bool readPod(std::ifstream& in, T& v) {
    return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(T)));
}

void writeString(std::ofstream& out, std::string const& s) {
    uint32_t len = static_cast<uint32_t>(s.size());
    writePod(out, len);
    if (len > 0) out.write(s.data(), len);
}

bool readString(std::ifstream& in, std::string& s, uint32_t maxLen = 4096) {
    uint32_t len = 0;
    if (!readPod(in, len) || len > maxLen) return false;
    s.resize(len);
    if (len > 0 && !in.read(s.data(), len)) return false;
    return true;
}
} // namespace

std::filesystem::path getReplayDir() {
    std::filesystem::path dir = std::filesystem::path(Mod::get()->getSaveDir().c_str()) / "replays";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path getCompletionReplayPath(int32_t levelID, std::string const& levelName) {
    return getReplayDir() / (sanitizeKey(levelID, levelName) + "_completion.drp");
}

std::filesystem::path getPracticeReplayPath(int32_t levelID, std::string const& levelName) {
    return getReplayDir() / (sanitizeKey(levelID, levelName) + "_practice.drp");
}

std::filesystem::path getPlatformerDraftPath(int32_t levelID, std::string const& levelName) {
    return getReplayDir() / (sanitizeKey(levelID, levelName) + "_plat_draft.drp");
}

std::filesystem::path getPlatformerDraftMetaPath(int32_t levelID, std::string const& levelName) {
    return getReplayDir() / (sanitizeKey(levelID, levelName) + "_plat_draft.json");
}

bool saveReplayToFile(ReplayData const& replay, std::filesystem::path const& path) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    auto tmpPath = path;
    tmpPath += ".tmp";

    std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;

    writePod(out, kReplayMagic);
    writePod(out, kReplayVersion);

    writePod(out, replay.levelID);
    writeString(out, replay.levelName);
    writeString(out, replay.author);
    writePod(out, replay.rngSeed);
    writePod(out, replay.recordedAtUnix);
    writePod(out, replay.tps);
    writePod(out, replay.durationSeconds);
    writePod(out, replay.totalSteps);
    writePod(out, replay.wasCBFActive);
    writePod(out, replay.isCompleted);
    writePod(out, replay.isPractice);
    writePod(out, replay.maxPercent);

    // v2 attempt-state block
    writePod(out, replay.flags);
    writePod(out, replay.attemptNumber);
    writeString(out, replay.persistentState);
    uint32_t itemCount = static_cast<uint32_t>(replay.itemCounts.size());
    writePod(out, itemCount);
    for (auto const& [id, val] : replay.itemCounts) {
        writePod(out, id);
        writePod(out, val);
    }

    uint32_t inputCount = static_cast<uint32_t>(replay.inputs.size());
    writePod(out, inputCount);
    if (inputCount > 0) {
        out.write(reinterpret_cast<char const*>(replay.inputs.data()), inputCount * sizeof(InputEvent));
    }

    uint32_t randCount = static_cast<uint32_t>(replay.randoms.size());
    writePod(out, randCount);
    if (randCount > 0) {
        out.write(reinterpret_cast<char const*>(replay.randoms.data()), randCount * sizeof(RandomEvent));
    }

    uint32_t anchorCount = static_cast<uint32_t>(replay.anchors.size());
    writePod(out, anchorCount);
    if (anchorCount > 0) {
        out.write(reinterpret_cast<char const*>(replay.anchors.data()), anchorCount * sizeof(PhysicsAnchor));
    }

    uint32_t scaleCount = static_cast<uint32_t>(replay.stepScales.size());
    writePod(out, scaleCount);
    if (scaleCount > 0) {
        out.write(reinterpret_cast<char const*>(replay.stepScales.data()), scaleCount * sizeof(StepScaleEvent));
    }

    uint32_t cpCount = static_cast<uint32_t>(replay.checkpoints.size());
    writePod(out, cpCount);
    if (cpCount > 0) {
        out.write(reinterpret_cast<char const*>(replay.checkpoints.data()), cpCount * sizeof(CheckpointSpliceEvent));
    }

    out.flush();
    bool ok = out.good();
    out.close();

    if (!ok) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }

    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmpPath, path, ec);
    }
    return !ec;
}

std::optional<ReplayData> loadReplayFromFile(std::filesystem::path const& path) {
    std::error_code ec;
    auto fileSize = std::filesystem::file_size(path, ec);
    if (ec || fileSize < 40) return std::nullopt;

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return std::nullopt;

    uint32_t magic = 0, version = 0;
    if (!readPod(in, magic) || magic != kReplayMagic) return std::nullopt;
    if (!readPod(in, version) || version < kReplayMinVersion || version > kReplayVersion) return std::nullopt;

    ReplayData replay;
    if (!readPod(in, replay.levelID)) return std::nullopt;
    if (!readString(in, replay.levelName)) return std::nullopt;
    if (!readString(in, replay.author)) return std::nullopt;
    if (!readPod(in, replay.rngSeed)) return std::nullopt;
    if (!readPod(in, replay.recordedAtUnix)) return std::nullopt;
    if (!readPod(in, replay.tps)) return std::nullopt;
    if (!readPod(in, replay.durationSeconds)) return std::nullopt;
    if (!readPod(in, replay.totalSteps)) return std::nullopt;
    if (!readPod(in, replay.wasCBFActive)) return std::nullopt;
    if (!readPod(in, replay.isCompleted)) return std::nullopt;
    if (!readPod(in, replay.isPractice)) return std::nullopt;
    if (!readPod(in, replay.maxPercent)) return std::nullopt;

    if (version >= 2) {
        if (!readPod(in, replay.flags)) return std::nullopt;
        if (!readPod(in, replay.attemptNumber)) return std::nullopt;
        if (!readString(in, replay.persistentState, 1u << 20)) return std::nullopt;
        uint32_t itemCount = 0;
        if (!readPod(in, itemCount) || itemCount > 100'000) return std::nullopt;
        replay.itemCounts.reserve(itemCount);
        for (uint32_t i = 0; i < itemCount; ++i) {
            int32_t id = 0, val = 0;
            if (!readPod(in, id) || !readPod(in, val)) return std::nullopt;
            replay.itemCounts.emplace_back(id, val);
        }
    }

    if (!std::isfinite(replay.tps) || replay.tps <= 0.0f ||
        !std::isfinite(replay.durationSeconds) || replay.durationSeconds < 0.0f) {
        return std::nullopt;
    }

    auto remainingBytes = [&]() -> uint64_t {
        auto pos = in.tellg();
        if (pos < 0 || static_cast<uint64_t>(pos) > fileSize) return 0;
        return fileSize - static_cast<uint64_t>(pos);
    };

    uint32_t inputCount = 0;
    if (!readPod(in, inputCount) || inputCount > 5'000'000) return std::nullopt;
    if (static_cast<uint64_t>(inputCount) * sizeof(InputEvent) > remainingBytes()) return std::nullopt;
    replay.inputs.resize(inputCount);
    if (inputCount > 0 && !in.read(reinterpret_cast<char*>(replay.inputs.data()), inputCount * sizeof(InputEvent))) {
        return std::nullopt;
    }
    for (auto& ev : replay.inputs) {
        if (!std::isfinite(ev.subFrac) || ev.subFrac < 0.0f || ev.subFrac >= 1.0f) {
            ev.subFrac = 0.0f;
        }
    }

    uint32_t randCount = 0;
    if (!readPod(in, randCount) || randCount > 1'000'000) return std::nullopt;
    if (static_cast<uint64_t>(randCount) * sizeof(RandomEvent) > remainingBytes()) return std::nullopt;
    replay.randoms.resize(randCount);
    if (randCount > 0 && !in.read(reinterpret_cast<char*>(replay.randoms.data()), randCount * sizeof(RandomEvent))) {
        return std::nullopt;
    }

    uint32_t anchorCount = 0;
    if (!readPod(in, anchorCount) || anchorCount > 1'000'000) return std::nullopt;
    if (static_cast<uint64_t>(anchorCount) * sizeof(PhysicsAnchor) > remainingBytes()) return std::nullopt;
    replay.anchors.resize(anchorCount);
    if (anchorCount > 0 && !in.read(reinterpret_cast<char*>(replay.anchors.data()), anchorCount * sizeof(PhysicsAnchor))) {
        return std::nullopt;
    }
    for (auto const& a : replay.anchors) {
        if (!std::isfinite(a.p1x) || !std::isfinite(a.p1y) || !std::isfinite(a.p1yVel) || !std::isfinite(a.p1rot)) {
            return std::nullopt;
        }
    }

    if (version >= 3 && remainingBytes() >= sizeof(uint32_t)) {
        uint32_t scaleCount = 0;
        if (!readPod(in, scaleCount) || scaleCount > 1'000'000) return std::nullopt;
        if (static_cast<uint64_t>(scaleCount) * sizeof(StepScaleEvent) > remainingBytes()) return std::nullopt;
        replay.stepScales.resize(scaleCount);
        if (scaleCount > 0 && !in.read(reinterpret_cast<char*>(replay.stepScales.data()), scaleCount * sizeof(StepScaleEvent))) {
            return std::nullopt;
        }
        for (auto& s : replay.stepScales) {
            if (!std::isfinite(s.totalFactor) || s.totalFactor <= 0.0f || s.totalFactor > 4.0f) {
                s.totalFactor = 1.0f;
            }
        }
    }

    if (version >= 4 && remainingBytes() >= sizeof(uint32_t)) {
        uint32_t cpCount = 0;
        if (!readPod(in, cpCount) || cpCount > 100'000) return std::nullopt;
        if (static_cast<uint64_t>(cpCount) * sizeof(CheckpointSpliceEvent) > remainingBytes()) return std::nullopt;
        replay.checkpoints.resize(cpCount);
        if (cpCount > 0 && !in.read(reinterpret_cast<char*>(replay.checkpoints.data()), cpCount * sizeof(CheckpointSpliceEvent))) {
            return std::nullopt;
        }
    }

    return replay;
}

} // namespace dashreplay
