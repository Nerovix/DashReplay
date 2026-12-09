#include "LevelScanner.hpp"
#include "OfflineRenderer.hpp"
#include "ReplayData.hpp"
#include "ReplayManager.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/RandTriggerGameObject.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/file.hpp>

using namespace geode::prelude;
using namespace dashreplay;

namespace {

class DashReplayPopup : public geode::Popup {
public:
    static DashReplayPopup* create(GJGameLevel* level) {
        auto* ret = new DashReplayPopup();
        if (ret && ret->initWithLevel(level)) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

private:
    Ref<GJGameLevel> m_level;
    std::optional<ReplayData> m_completion;
    std::optional<ReplayData> m_practice;

    bool initWithLevel(GJGameLevel* level) {
        if (!Popup::init(410.f, 275.f)) return false;
        m_level = level;
        this->setTitle("DashReplay");

        auto report = scanLevelDeterminism(level);
        auto compPath = getCompletionReplayPath(level->m_levelID.value(), level->m_levelName);
        auto pracPath = getPracticeReplayPath(level->m_levelID.value(), level->m_levelName);
        m_completion = loadReplayFromFile(compPath);
        m_practice = loadReplayFromFile(pracPath);

        auto size = m_mainLayer->getContentSize();

        // Determinism scan summary
        auto* scanText = MDTextArea::create(report.detailedSummary(), {370.f, 92.f});
        scanText->setPosition({size.width / 2.f, size.height - 88.f});
        m_mainLayer->addChild(scanText);

        // Saved replay info line
        std::string statusLine;
        if (m_completion) {
            statusLine = fmt::format(
                "Saved Completion: {:.1f}s | {} clicks | {} randoms | CBF: {}",
                m_completion->durationSeconds,
                m_completion->inputs.size(),
                m_completion->randoms.size(),
                m_completion->wasCBFActive ? "Yes" : "No"
            );
        } else {
            statusLine = "No completion recorded yet. Beat this level in Normal Mode to auto-save!";
        }

        auto* compLabel = CCLabelBMFont::create(statusLine.c_str(), "chatFont.fnt");
        compLabel->limitLabelWidth(370.f, 0.72f, 0.35f);
        compLabel->setPosition({size.width / 2.f, 118.f});
        compLabel->setColor(m_completion ? ccColor3B{130, 255, 160} : ccColor3B{215, 215, 215});
        m_mainLayer->addChild(compLabel);

        std::string pracLine;
        if (m_practice) {
            pracLine = fmt::format(
                "Dry-Run Clip: {}% ({:.1f}s, {} clicks) — Ready to test determinism!",
                m_practice->maxPercent,
                m_practice->durationSeconds,
                m_practice->inputs.size()
            );
        } else {
            pracLine = "Dry-Run Clip: Play >= 8% in Normal or Practice to enable fast verification.";
        }
        auto* pracLabel = CCLabelBMFont::create(pracLine.c_str(), "chatFont.fnt");
        pracLabel->limitLabelWidth(370.f, 0.68f, 0.35f);
        pracLabel->setPosition({size.width / 2.f, 96.f});
        pracLabel->setColor(m_practice ? ccColor3B{255, 225, 120} : ccColor3B{175, 175, 175});
        m_mainLayer->addChild(pracLabel);

        // Buttons row
        auto* btnMenu = CCMenu::create();
        btnMenu->setPosition({size.width / 2.f, 48.f});
        btnMenu->setContentSize({380.f, 50.f});
        btnMenu->setLayout(RowLayout::create()->setGap(12.f)->setAutoScale(true));

        auto* exportSpr = ButtonSprite::create("Export Video", "goldFont.fnt", m_completion ? "GJ_button_01.png" : "GJ_button_04.png", 0.78f);
        auto* exportBtn = CCMenuItemSpriteExtra::create(exportSpr, this, menu_selector(DashReplayPopup::onExport));
        btnMenu->addChild(exportBtn);

        bool canVerify = m_completion.has_value() || m_practice.has_value();
        auto* verifySpr = ButtonSprite::create("Dry-Run Verify", "goldFont.fnt", canVerify ? "GJ_button_02.png" : "GJ_button_04.png", 0.78f);
        auto* verifyBtn = CCMenuItemSpriteExtra::create(verifySpr, this, menu_selector(DashReplayPopup::onVerify));
        btnMenu->addChild(verifyBtn);

        auto* folderSpr = ButtonSprite::create("Exports", "goldFont.fnt", "GJ_button_05.png", 0.78f);
        auto* folderBtn = CCMenuItemSpriteExtra::create(folderSpr, this, menu_selector(DashReplayPopup::onOpenFolder));
        btnMenu->addChild(folderBtn);

        btnMenu->updateLayout();
        m_mainLayer->addChild(btnMenu);

        return true;
    }

    void onExport(CCObject*) {
        if (!m_completion) {
            FLAlertLayer::create("DashReplay", "No saved completion for this level yet.\nBeat the level in Normal Mode first — DashReplay records silently in the background!", "OK")->show();
            return;
        }
        if (m_level->m_levelString.empty()) {
            FLAlertLayer::create("DashReplay", "Please download the level first before exporting.", "OK")->show();
            return;
        }
        auto replay = *m_completion;
        Ref<GJGameLevel> lvl = m_level;
        this->onClose(nullptr);
        ReplayManager::get().requestRenderForLevel(lvl, std::move(replay));
    }

    void onVerify(CCObject*) {
        std::optional<ReplayData> target = m_practice ? m_practice : m_completion;
        if (!target) {
            FLAlertLayer::create("DashReplay", "Play at least 8% in Normal or Practice mode first so DashReplay has a test segment to verify.", "OK")->show();
            return;
        }
        if (m_level->m_levelString.empty()) {
            FLAlertLayer::create("DashReplay", "Please download the level first before verifying.", "OK")->show();
            return;
        }
        auto replay = *target;
        Ref<GJGameLevel> lvl = m_level;
        this->onClose(nullptr);
        ReplayManager::get().requestVerifyForLevel(lvl, std::move(replay));
    }

    void onOpenFolder(CCObject*) {
        auto dir = ReplayManager::resolveOutputDir();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        geode::utils::file::openFolder(dir.string());
    }
};

} // namespace

// ============================================================================
// Physics, Input, CBF Sub-Step, and Offline Render Hooks
// ============================================================================

class $modify(DRBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        // Run handleButton AFTER CBF so we capture CBF-injected clicks with their exact substep offset
        (void)self.setHookPriority("GJBaseGameLayer::handleButton", Priority::Late);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        ReplayManager::get().onPhysicsStepBegin(this, dt);
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        auto& mgr = ReplayManager::get();
        if (mgr.isReplaying() && !mgr.isInjectingInput()) {
            // Ignore accidental live key presses during automated replay/render
            return;
        }
        if (mgr.mode() == ManagerMode::Recording) {
            mgr.onLiveButton(this, down, button, isPlayer1);
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void update(float dt) {
        auto& mgr = ReplayManager::get();
        bool handled = mgr.handleGameLayerUpdate(this, dt, [this](float customDt) {
            GJBaseGameLayer::update(customDt);
        });
        if (!handled) {
            GJBaseGameLayer::update(dt);
        }
    }
};

class $modify(DRPlayerObject, PlayerObject) {
    static void onModify(auto& self) {
        // Late priority lets us observe CBF's substep delta splits during live recording
        (void)self.setHookPriority("PlayerObject::update", Priority::Late);
    }

    void update(float dt) {
        auto& mgr = ReplayManager::get();
        if (mgr.isReplaying()) {
            bool handled = mgr.handlePlayerReplayUpdate(this, dt, [this](float subDt) {
                PlayerObject::update(subDt);
            });
            if (handled) return;
        }
        PlayerObject::update(dt);
        mgr.onPlayerSubstepAccumulate(this, dt);
    }
};

class $modify(DRPlayLayer, PlayLayer) {
    void resetLevel() {
        PlayLayer::resetLevel();
        ReplayManager::get().onPlayLayerReset(this);
    }

    void levelComplete() {
        ReplayManager::get().onPlayLayerComplete(this);
        PlayLayer::levelComplete();
    }

    void destroyPlayer(PlayerObject* player, GameObject* obj) {
        bool wasDead = player && player->m_isDead;
        PlayLayer::destroyPlayer(player, obj);
        if (!wasDead && player && player->m_isDead) {
            ReplayManager::get().onPlayLayerDestroyPlayer(this, player);
        }
    }

    void onQuit() {
        ReplayManager::get().onPlayLayerQuit(this);
        PlayLayer::onQuit();
    }
};

// ============================================================================
// Random Trigger Determinism Hook (Records & Replays Exact Chosen Group IDs)
// ============================================================================

class $modify(DRRandTrigger, RandTriggerGameObject) {
    int getRandomGroupID() {
        int res = RandTriggerGameObject::getRandomGroupID();
        return ReplayManager::get().onRandomTrigger(this, res);
    }
};

// ============================================================================
// UI Integration: LevelInfoLayer (Risk Badge + Popup) & EndLevelLayer (Export)
// ============================================================================

class $modify(DRLevelInfoLayer, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;

        if (auto* menu = this->getChildByID("left-side-menu")) {
            auto report = scanLevelDeterminism(level);
            auto compPath = getCompletionReplayPath(level->m_levelID.value(), level->m_levelName);
            bool hasComp = std::filesystem::exists(compPath);

            auto* iconSpr = CCSprite::createWithSpriteFrameName("GJ_playBtn2_001.png");
            if (!iconSpr) iconSpr = CCSprite::createWithSpriteFrameName("GJ_videoBtn_001.png");
            if (iconSpr) iconSpr->setScale(0.45f);

            auto* circle = CircleButtonSprite::create(
                iconSpr ? static_cast<CCNode*>(iconSpr) : static_cast<CCNode*>(CCLabelBMFont::create("DR", "bigFont.fnt")),
                hasComp ? CircleBaseColor::Green : CircleBaseColor::DarkPurple,
                CircleBaseSize::Medium
            );

            // Tiny determinism risk indicator dot in top-right corner of the button
            auto* badge = CCLabelBMFont::create(report.shortBadge().c_str(), "bigFont.fnt");
            badge->setScale(0.24f);
            badge->setColor(report.badgeColor());
            badge->setPosition({circle->getContentSize().width / 2.f, 7.f});
            circle->addChild(badge, 5);

            auto* btn = CCMenuItemSpriteExtra::create(circle, this, menu_selector(DRLevelInfoLayer::onDashReplay));
            btn->setID("dashreplay-button"_spr);
            menu->addChild(btn);
            menu->updateLayout();
        }
        return true;
    }

    void onDashReplay(CCObject*) {
        if (m_level) {
            if (auto* popup = DashReplayPopup::create(m_level)) {
                popup->show();
            }
        }
    }
};

class $modify(DREndLevelLayer, EndLevelLayer) {
    void customSetup() {
        EndLevelLayer::customSetup();

        auto* pl = PlayLayer::get();
        if (!pl || !pl->m_level) return;

        // Only show one-click Export button if we have a saved completion (and aren't currently rendering/verifying)
        if (ReplayManager::get().isReplaying()) return;

        auto compPath = getCompletionReplayPath(pl->m_level->m_levelID.value(), pl->m_level->m_levelName);
        if (!std::filesystem::exists(compPath)) return;

        if (auto* menu = m_mainLayer->getChildByID("button-menu")) {
            auto* spr = ButtonSprite::create("Export MP4", "goldFont.fnt", "GJ_button_01.png", 0.65f);
            auto* btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(DREndLevelLayer::onExportCompletion));
            btn->setID("dashreplay-export-btn"_spr);
            btn->setPosition({0.f, -128.f});
            menu->addChild(btn);
        }
    }

    void onExportCompletion(CCObject*) {
        auto* pl = PlayLayer::get();
        if (!pl || !pl->m_level) return;
        auto compPath = getCompletionReplayPath(pl->m_level->m_levelID.value(), pl->m_level->m_levelName);
        auto replay = loadReplayFromFile(compPath);
        if (!replay) {
            FLAlertLayer::create("DashReplay", "Could not load saved completion replay.", "OK")->show();
            return;
        }
        ReplayManager::get().requestRenderForLevel(pl->m_level, std::move(*replay));
    }
};
