#include "LevelScanner.hpp"
#include "OfflineRenderer.hpp"
#include "ReplayData.hpp"
#include "ReplayManager.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/EffectGameObject.hpp>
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
    static DashReplayPopup* create(LevelInfoLayer* levelInfo, GJGameLevel* level) {
        auto* ret = new DashReplayPopup();
        if (ret && ret->initWithLevel(levelInfo, level)) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

private:
    Ref<LevelInfoLayer> m_levelInfo;
    Ref<GJGameLevel> m_level;
    std::optional<ReplayData> m_completion;
    std::optional<ReplayData> m_practice;
    bool m_submitted = false;

    bool initWithLevel(LevelInfoLayer* levelInfo, GJGameLevel* level) {
        if (!Popup::init(410.f, 275.f)) return false;
        m_levelInfo = levelInfo;
        m_level = level;
        this->setTitle("DashReplay");

        auto report = scanLevelDeterminism(level);
        auto compPath = getCompletionReplayPath(level->m_levelID.value(), level->m_levelName);
        auto pracPath = getPracticeReplayPath(level->m_levelID.value(), level->m_levelName);
        m_completion = loadReplayFromFile(compPath);
        m_practice = loadReplayFromFile(pracPath);
        if (m_practice && m_practice->isPractice) m_practice.reset(); // practice-mode segments are not 0% runs

        auto size = m_mainLayer->getContentSize();

        // Determinism scan summary
        auto* scanText = MDTextArea::create(report.detailedSummary(), {370.f, 92.f});
        scanText->setPosition({size.width / 2.f, size.height - 88.f});
        m_mainLayer->addChild(scanText);

        // Saved replay info line
        std::string statusLine;
        if (m_completion) {
            statusLine = fmt::format(
                "Saved Completion: {:.1f}s | {} clicks | attempt #{} | CBF: {}",
                m_completion->durationSeconds,
                m_completion->inputs.size(),
                m_completion->attemptNumber,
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
        if (m_completion) {
            pracLine = "Dry-Run Verify will fast-check your Saved Completion (exact export preview).";
        } else if (m_practice) {
            pracLine = fmt::format(
                "Dry-Run Clip: {}% Normal 0% run ({:.1f}s, {} clicks) — Ready to verify!",
                m_practice->maxPercent,
                m_practice->durationSeconds,
                m_practice->inputs.size()
            );
        } else {
            pracLine = "Dry-Run Clip: Play >= 8% in Normal Mode (from 0%) to enable fast verification.";
        }
        auto* pracLabel = CCLabelBMFont::create(pracLine.c_str(), "chatFont.fnt");
        pracLabel->limitLabelWidth(370.f, 0.68f, 0.35f);
        pracLabel->setPosition({size.width / 2.f, 96.f});
        pracLabel->setColor((m_completion || m_practice) ? ccColor3B{255, 225, 120} : ccColor3B{175, 175, 175});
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
        if (m_submitted) return;
        if (OfflineRenderer::get().isBusy() || ReplayManager::get().hasPendingTask()) {
            FLAlertLayer::create("DashReplay", "A previous export is still finalizing in the background.\nPlease wait a few seconds and try again.", "OK")->show();
            return;
        }
        if (m_levelInfo && m_levelInfo->m_isBusy) {
            FLAlertLayer::create("DashReplay", "Level page is still loading. Please wait a moment and try again.", "OK")->show();
            return;
        }
        if (!m_completion) {
            FLAlertLayer::create("DashReplay", "No saved completion for this level yet.\nBeat the level in Normal Mode first — DashReplay records silently in the background!", "OK")->show();
            return;
        }
        if (m_level->m_levelString.empty()) {
            FLAlertLayer::create("DashReplay", "Please download the level first before exporting.", "OK")->show();
            return;
        }
        std::string dirErr;
        if (!OfflineRenderer::checkOutputDirWritable(ReplayManager::resolveOutputDir(), dirErr)) {
            FLAlertLayer::create("DashReplay", fmt::format("<cr>{}</c>", dirErr), "OK")->show();
            return;
        }
        m_submitted = true;
        auto replay = *m_completion;
        Ref<GJGameLevel> lvl = m_level;
        Ref<LevelInfoLayer> info = m_levelInfo;
        this->onClose(nullptr);
        ReplayManager::get().requestRenderForLevel(lvl, std::move(replay), info);
    }

    void onVerify(CCObject*) {
        if (m_submitted) return;
        if (OfflineRenderer::get().isBusy() || ReplayManager::get().hasPendingTask()) {
            FLAlertLayer::create("DashReplay", "An export is currently finalizing. Please wait a moment and try again.", "OK")->show();
            return;
        }
        if (m_levelInfo && m_levelInfo->m_isBusy) {
            FLAlertLayer::create("DashReplay", "Level page is still loading. Please wait a moment and try again.", "OK")->show();
            return;
        }
        std::optional<ReplayData> target = m_completion ? m_completion : m_practice;
        if (!target) {
            FLAlertLayer::create("DashReplay", "Play at least 8% in Normal Mode (from 0%) first so DashReplay has a segment to verify.", "OK")->show();
            return;
        }
        if (m_level->m_levelString.empty()) {
            FLAlertLayer::create("DashReplay", "Please download the level first before verifying.", "OK")->show();
            return;
        }
        m_submitted = true;
        auto replay = *target;
        Ref<GJGameLevel> lvl = m_level;
        Ref<LevelInfoLayer> info = m_levelInfo;
        this->onClose(nullptr);
        ReplayManager::get().requestVerifyForLevel(lvl, std::move(replay), info);
    }

    void onOpenFolder(CCObject*) {
        auto dir = ReplayManager::resolveOutputDir();
        std::string dirErr;
        if (!OfflineRenderer::checkOutputDirWritable(dir, dirErr)) {
            FLAlertLayer::create("DashReplay", fmt::format("<cr>{}</c>", dirErr), "OK")->show();
            return;
        }
        geode::utils::file::openFolder(dir.string());
    }
};

} // namespace

// ============================================================================
// Physics, Input, CBF Sub-Step, and Offline Render Hooks
// ============================================================================

class $modify(DRScheduler, cocos2d::CCScheduler) {
    void update(float dt) {
        auto& mgr = ReplayManager::get();
        bool handled = mgr.handleSchedulerUpdate(dt, [this](float customDt) {
            CCScheduler::update(customDt);
        });
        if (!handled) {
            CCScheduler::update(dt);
        }
    }
};

class $modify(DRBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        // Run handleButton AFTER CBF so we capture CBF-injected clicks with their exact substep offset
        (void)self.setHookPriority("GJBaseGameLayer::handleButton", Priority::Late);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto* pl = PlayLayer::get();
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            ReplayManager::get().onPhysicsStepBegin(pl, dt, isHalfTick);
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        auto* pl = PlayLayer::get();
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            auto& mgr = ReplayManager::get();
            if (mgr.isReplaying() && !mgr.isInjectingInput()) {
                // Ignore accidental live key presses during automated replay/render
                return;
            }
            if (mgr.mode() == ManagerMode::Recording) {
                mgr.onLiveButton(this, down, button, isPlayer1);
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

class $modify(DRPlayerObject, PlayerObject) {
    static void onModify(auto& self) {
        // Late priority lets us observe CBF's substep delta splits during live recording
        (void)self.setHookPriority("PlayerObject::update", Priority::Late);
    }

    void update(float dt) {
        if (!PlayLayer::get()) {
            PlayerObject::update(dt);
            return;
        }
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

    void updateRotation(float dt) {
        if (PlayLayer::get()) {
            bool handled = ReplayManager::get().handleUpdateRotation(this, [this](float t) {
                PlayerObject::updateRotation(t);
            });
            if (handled) return;
        }
        PlayerObject::updateRotation(dt);
    }
};

class $modify(DRPlayLayer, PlayLayer) {
    void resetLevel() {
        ReplayManager::get().onPlayLayerBeforeReset(this);
        PlayLayer::resetLevel();
        ReplayManager::get().onPlayLayerReset(this);
    }

    void togglePracticeMode(bool practiceMode) {
        PlayLayer::togglePracticeMode(practiceMode);
        ReplayManager::get().onTogglePracticeMode(practiceMode);
    }

    void levelComplete() {
        bool wasVerifying = (ReplayManager::get().mode() == ManagerMode::Verifying);
        ReplayManager::get().onPlayLayerComplete(this);
        if (wasVerifying) {
            // Do not trigger real completion popup/rewards during Dry-Run Verify
            return;
        }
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
    // Advanced Random trigger (2068). getRandomGroupID() is inlined on macOS ARM, so hook the
    // trigger itself and give each activation a deterministic seed.
    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        uint64_t saved = 0;
        bool swapped = ReplayManager::get().beginRandomTrigger(this, saved);
        RandTriggerGameObject::triggerObject(layer, uniqueID, remapKeys);
        if (swapped) ReplayManager::get().endRandomTrigger(saved);
    }
};

class $modify(DREffectTrigger, EffectGameObject) {
    // Plain Random trigger (1912) is an EffectGameObject handled in EffectGameObject::triggerObject
    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        if (m_objectID != 1912) {
            EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
            return;
        }
        uint64_t saved = 0;
        bool swapped = ReplayManager::get().beginRandomTrigger(this, saved);
        EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
        if (swapped) ReplayManager::get().endRandomTrigger(saved);
    }
};

// ============================================================================
// UI Integration: LevelInfoLayer (Risk Badge + Popup)
// ============================================================================

class $modify(DRLevelInfoLayer, LevelInfoLayer) {
    struct Fields {
        CCLabelBMFont* m_badge = nullptr;
    };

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

            // Tiny determinism risk indicator at bottom of the button
            auto* badge = CCLabelBMFont::create(report.shortBadge().c_str(), "bigFont.fnt");
            badge->setScale(0.24f);
            badge->setColor(report.badgeColor());
            badge->setPosition({circle->getContentSize().width / 2.f, 7.f});
            circle->addChild(badge, 5);
            m_fields->m_badge = badge;

            auto* btn = CCMenuItemSpriteExtra::create(circle, this, menu_selector(DRLevelInfoLayer::onDashReplay));
            btn->setID("dashreplay-button"_spr);
            menu->addChild(btn);
            menu->updateLayout();
        }
        return true;
    }

    void levelDownloadFinished(GJGameLevel* level) {
        LevelInfoLayer::levelDownloadFinished(level);
        if (m_fields->m_badge && level) {
            auto report = scanLevelDeterminism(level);
            m_fields->m_badge->setString(report.shortBadge().c_str());
            m_fields->m_badge->setColor(report.badgeColor());
        }
    }

    void onEnterTransitionDidFinish() {
        LevelInfoLayer::onEnterTransitionDidFinish();
        ReplayManager::get().showPendingAlertIfReady();
    }

    void onDashReplay(CCObject*) {
        if (m_level) {
            if (auto* popup = DashReplayPopup::create(this, m_level)) {
                popup->show();
            }
        }
    }
};
