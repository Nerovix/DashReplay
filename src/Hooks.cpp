#include "LevelScanner.hpp"
#include "OfflineRenderer.hpp"
#include "ReplayData.hpp"
#include "ReplayManager.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/RandTriggerGameObject.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/utils/file.hpp>

using namespace geode::prelude;
using namespace dashreplay;

namespace {

std::string formatDurationMinSec(float seconds) {
    int total = std::max(0, static_cast<int>(std::round(seconds)));
    int mins = total / 60;
    int secs = total % 60;
    if (mins > 0) {
        return fmt::format("{}:{:02d}", mins, secs);
    }
    return fmt::format("{}s", secs);
}

class RenderQueuePopup : public geode::Popup {
public:
    static RenderQueuePopup* create(std::function<void()> onChanged = nullptr) {
        auto* ret = new RenderQueuePopup();
        if (ret && ret->initQueue(std::move(onChanged))) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

private:
    std::function<void()> m_onChanged;
    CCLabelBMFont* m_summaryLabel = nullptr;
    CCLabelBMFont* m_emptyLabel = nullptr;
    geode::ScrollLayer* m_scroll = nullptr;
    ButtonSprite* m_startSpr = nullptr;
    ButtonSprite* m_clearSpr = nullptr;
    CCMenuItemToggler* m_autoToggle = nullptr;
    bool m_submitted = false;

    bool initQueue(std::function<void()> onChanged) {
        if (!Popup::init(430.f, 290.f)) return false;
        m_onChanged = std::move(onChanged);
        this->setTitle("DashReplay Render Queue");

        auto size = m_mainLayer->getContentSize();

        m_summaryLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_summaryLabel->setPosition({size.width / 2.f, size.height - 44.f});
        m_summaryLabel->setColor({180, 235, 255});
        m_mainLayer->addChild(m_summaryLabel);

        // Scrollable queue container
        constexpr float kListW = 388.f;
        constexpr float kListH = 148.f;
        auto* listBg = CCScale9Sprite::create("square02b_001.png");
        listBg->setContentSize({kListW + 6.f, kListH + 6.f});
        listBg->setColor({0, 0, 0});
        listBg->setOpacity(95);
        listBg->setPosition({size.width / 2.f, 158.f});
        m_mainLayer->addChild(listBg);

        m_scroll = geode::ScrollLayer::create({kListW, kListH});
        // geode::ScrollLayer sets anchorPoint to (0.5, 0.5), so center it directly on listBg!
        m_scroll->setPosition({size.width / 2.f, 158.f});
        m_mainLayer->addChild(m_scroll, 2);

        m_emptyLabel = CCLabelBMFont::create(
            "Render queue is empty.\nBeat a level and click '+ Queue' (or turn on Auto-Queue below)!",
            "chatFont.fnt"
        );
        m_emptyLabel->setAlignment(kCCTextAlignmentCenter);
        m_emptyLabel->setScale(0.75f);
        m_emptyLabel->setColor({200, 200, 200});
        m_emptyLabel->setPosition({size.width / 2.f, 158.f});
        m_mainLayer->addChild(m_emptyLabel, 3);

        // Auto-Queue toggle row
        auto* optMenu = CCMenu::create();
        optMenu->setPosition({0.f, 0.f});
        m_mainLayer->addChild(optMenu, 3);

        m_autoToggle = CCMenuItemToggler::createWithStandardSprites(
            this,
            menu_selector(RenderQueuePopup::onToggleAutoQueue),
            0.65f
        );
        m_autoToggle->setPosition({44.f, 68.f});
        m_autoToggle->toggle(Mod::get()->getSettingValue<bool>("auto-queue-completions"));
        optMenu->addChild(m_autoToggle);

        auto* autoLabel = CCLabelBMFont::create("Auto-Queue every new 0% completion", "chatFont.fnt");
        autoLabel->setAnchorPoint({0.f, 0.5f});
        autoLabel->setScale(0.72f);
        autoLabel->setColor({235, 235, 235});
        autoLabel->setPosition({62.f, 68.f});
        m_mainLayer->addChild(autoLabel, 3);

        // Bottom action buttons
        auto* btnMenu = CCMenu::create();
        btnMenu->setPosition({size.width / 2.f, 32.f});
        btnMenu->setContentSize({396.f, 42.f});
        btnMenu->setLayout(RowLayout::create()->setGap(12.f)->setAutoScale(true));

        m_startSpr = ButtonSprite::create("Start Queue (0)", "goldFont.fnt", "GJ_button_01.png", 0.78f);
        auto* startBtn = CCMenuItemSpriteExtra::create(m_startSpr, this, menu_selector(RenderQueuePopup::onStartQueue));
        btnMenu->addChild(startBtn);

        m_clearSpr = ButtonSprite::create("Clear", "goldFont.fnt", "GJ_button_06.png", 0.78f);
        auto* clearBtn = CCMenuItemSpriteExtra::create(m_clearSpr, this, menu_selector(RenderQueuePopup::onClearQueue));
        btnMenu->addChild(clearBtn);

        auto* folderSpr = ButtonSprite::create("Exports", "goldFont.fnt", "GJ_button_05.png", 0.78f);
        auto* folderBtn = CCMenuItemSpriteExtra::create(folderSpr, this, menu_selector(RenderQueuePopup::onOpenFolder));
        btnMenu->addChild(folderBtn);

        btnMenu->updateLayout();
        m_mainLayer->addChild(btnMenu, 3);

        rebuildList();
        return true;
    }

    void rebuildList() {
        auto const& queue = ReplayManager::get().renderQueue();
        auto* content = m_scroll->m_contentLayer;
        content->removeAllChildren();

        float totalSec = 0.0f;
        for (auto const& item : queue) totalSec += item.durationSeconds;

        int64_t h = Mod::get()->getSettingValue<int64_t>("render-height");
        int64_t fps = Mod::get()->getSettingValue<int64_t>("render-fps");
        if (queue.empty()) {
            m_summaryLabel->setString(fmt::format("0 levels queued | Output: {}p {}fps", h, fps).c_str());
        } else {
            m_summaryLabel->setString(fmt::format(
                "{} level{} queued | Total gameplay: {} | {}p {}fps",
                queue.size(),
                queue.size() == 1 ? "" : "s",
                formatDurationMinSec(totalSec),
                h,
                fps
            ).c_str());
        }
        m_summaryLabel->limitLabelWidth(390.f, 0.72f, 0.35f);

        m_emptyLabel->setVisible(queue.empty());

        if (m_startSpr) {
            m_startSpr->setString(fmt::format("Start Queue ({})", queue.size()).c_str());
            m_startSpr->updateBGImage(queue.empty() ? "GJ_button_04.png" : "GJ_button_01.png");
        }
        if (m_clearSpr) {
            m_clearSpr->updateBGImage(queue.empty() ? "GJ_button_04.png" : "GJ_button_06.png");
        }

        constexpr float kListW = 388.f;
        constexpr float kRowH = 38.f;
        float totalH = std::max(m_scroll->getContentSize().height, static_cast<float>(queue.size()) * kRowH);
        content->setContentSize({kListW, totalH});

        for (size_t i = 0; i < queue.size(); ++i) {
            auto const& item = queue[i];
            float yBottom = totalH - static_cast<float>(i + 1) * kRowH;

            auto* row = CCNode::create();
            row->setContentSize({kListW, kRowH});
            row->setPosition({0.f, yBottom});

            auto* rowBg = CCLayerColor::create(
                (i % 2 == 0) ? ccColor4B{255, 255, 255, 18} : ccColor4B{0, 0, 0, 28},
                kListW,
                kRowH - 2.f
            );
            rowBg->setPosition({0.f, 1.f});
            row->addChild(rowBg);

            auto* title = CCLabelBMFont::create(
                fmt::format("{}. {}", i + 1, item.levelName).c_str(),
                "bigFont.fnt"
            );
            title->setAnchorPoint({0.f, 0.5f});
            title->limitLabelWidth(295.f, 0.48f, 0.22f);
            title->setPosition({10.f, kRowH - 12.f});
            row->addChild(title, 1);

            auto* meta = CCLabelBMFont::create(
                fmt::format("{} | {} clicks | {}",
                    formatDurationMinSec(item.durationSeconds),
                    item.inputCount,
                    item.wasCBFActive ? "CBF" : "Standard"
                ).c_str(),
                "chatFont.fnt"
            );
            meta->setAnchorPoint({0.f, 0.5f});
            meta->setScale(0.64f);
            meta->setColor({185, 235, 195});
            meta->setPosition({12.f, 10.f});
            row->addChild(meta, 1);

            auto* rowMenu = CCMenu::create();
            rowMenu->setPosition({0.f, 0.f});
            row->addChild(rowMenu, 2);

            auto* rmSpr = ButtonSprite::create("X", "bigFont.fnt", "GJ_button_06.png", 0.55f);
            rmSpr->setScale(0.62f);
            auto* rmBtn = CCMenuItemSpriteExtra::create(rmSpr, this, menu_selector(RenderQueuePopup::onRemoveItem));
            rmBtn->setTag(static_cast<int>(i));
            rmBtn->setPosition({kListW - 22.f, kRowH / 2.f});
            rowMenu->addChild(rmBtn);

            content->addChild(row);
        }

        m_scroll->scrollToTop();
        handleTouchPriority(this);
        if (m_onChanged) m_onChanged();
    }

    void onRemoveItem(CCObject* sender) {
        if (!sender) return;
        int idx = sender->getTag();
        if (idx >= 0) {
            ReplayManager::get().removeQueueAt(static_cast<size_t>(idx));
            rebuildList();
        }
    }

    void onToggleAutoQueue(CCObject* sender) {
        auto* toggler = typeinfo_cast<CCMenuItemToggler*>(sender);
        if (!toggler) return;
        // CCMenuItemToggler callback fires before internal toggle state flips
        bool nextState = !toggler->isToggled();
        Mod::get()->setSettingValue<bool>("auto-queue-completions", nextState);
    }

    void onClearQueue(CCObject*) {
        if (ReplayManager::get().renderQueueSize() == 0) return;
        ReplayManager::get().clearRenderQueue();
        rebuildList();
    }

    void onStartQueue(CCObject*) {
        if (m_submitted) return;
        if (ReplayManager::get().renderQueueSize() == 0) {
            FLAlertLayer::create("DashReplay Render Queue", "Queue is empty.\nBeat a level and click '+ Queue' first!", "OK")->show();
            return;
        }
        std::string err;
        m_submitted = true;
        this->onClose(nullptr);
        if (!ReplayManager::get().startRenderQueue(err)) {
            FLAlertLayer::create("DashReplay Render Queue", fmt::format("<cr>{}</c>", err), "OK")->show();
        }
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
    ButtonSprite* m_queueBtnSpr = nullptr;
    ButtonSprite* m_openQueueSpr = nullptr;
    bool m_submitted = false;

    bool initWithLevel(LevelInfoLayer* levelInfo, GJGameLevel* level) {
        if (!Popup::init(420.f, 296.f)) return false;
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
        auto* scanText = MDTextArea::create(report.detailedSummary(), {380.f, 88.f});
        scanText->setPosition({size.width / 2.f, size.height - 84.f});
        m_mainLayer->addChild(scanText);

        // Saved replay info line
        auto platDraft = ReplayManager::getPlatformerDraftInfo(level);
        bool isPlat = level->isPlatformer();

        std::string statusLine;
        if (m_completion) {
            if (isPlat || (m_completion->flags & kReplayFlagPlatformer)) {
                statusLine = fmt::format(
                    "Saved Completion: {} | {} inputs | {} CP splices",
                    formatDurationMinSec(m_completion->durationSeconds),
                    m_completion->inputs.size(),
                    m_completion->checkpoints.size()
                );
            } else {
                statusLine = fmt::format(
                    "Saved Completion: {:.1f}s | {} clicks | attempt #{} | CBF: {}",
                    m_completion->durationSeconds,
                    m_completion->inputs.size(),
                    m_completion->attemptNumber,
                    m_completion->wasCBFActive ? "Yes" : "No"
                );
            }
        } else if (platDraft.valid) {
            statusLine = fmt::format(
                "Plat Save Draft: {} | {} inputs | {} CP splices (linked!)",
                formatDurationMinSec(platDraft.durationSeconds),
                platDraft.inputCount,
                platDraft.spliceCount
            );
        } else {
            statusLine = "No completion recorded yet. Beat this level in Normal Mode to auto-save!";
        }

        auto* compLabel = CCLabelBMFont::create(statusLine.c_str(), "chatFont.fnt");
        compLabel->limitLabelWidth(380.f, 0.72f, 0.35f);
        compLabel->setPosition({size.width / 2.f, 140.f});
        compLabel->setColor(m_completion ? ccColor3B{130, 255, 160} : (platDraft.valid ? ccColor3B{140, 225, 255} : ccColor3B{215, 215, 215}));
        m_mainLayer->addChild(compLabel);

        std::string pracLine;
        if (m_completion) {
            pracLine = "Dry-Run Verify fast-checks your Saved Completion; + Queue batches exports for later.";
        } else if (m_practice) {
            if (isPlat || (m_practice->flags & kReplayFlagPlatformer)) {
                pracLine = fmt::format(
                    "Dry-Run Clip: Platformer {} ({} inputs, {} splices) — Ready to verify!",
                    formatDurationMinSec(m_practice->durationSeconds),
                    m_practice->inputs.size(),
                    m_practice->checkpoints.size()
                );
            } else {
                pracLine = fmt::format(
                    "Dry-Run Clip: {}% Normal 0% run ({:.1f}s, {} clicks) — Ready to verify!",
                    m_practice->maxPercent,
                    m_practice->durationSeconds,
                    m_practice->inputs.size()
                );
            }
        } else if (isPlat) {
            pracLine = "Platformer checkpoints & plat save auto-stitch seamlessly (failed retries dropped).";
        } else {
            pracLine = "Dry-Run Clip: Play >= 8% in Normal Mode (from 0%) to enable fast verification.";
        }
        auto* pracLabel = CCLabelBMFont::create(pracLine.c_str(), "chatFont.fnt");
        pracLabel->limitLabelWidth(380.f, 0.66f, 0.35f);
        pracLabel->setPosition({size.width / 2.f, 118.f});
        pracLabel->setColor((m_completion || m_practice) ? ccColor3B{255, 225, 120} : ccColor3B{175, 175, 175});
        m_mainLayer->addChild(pracLabel);

        // Row 1: Per-level actions
        auto* row1 = CCMenu::create();
        row1->setPosition({size.width / 2.f, 76.f});
        row1->setContentSize({392.f, 42.f});
        row1->setLayout(RowLayout::create()->setGap(10.f)->setAutoScale(true));

        auto* exportSpr = ButtonSprite::create("Export Video", "goldFont.fnt", m_completion ? "GJ_button_01.png" : "GJ_button_04.png", 0.76f);
        auto* exportBtn = CCMenuItemSpriteExtra::create(exportSpr, this, menu_selector(DashReplayPopup::onExport));
        row1->addChild(exportBtn);

        m_queueBtnSpr = ButtonSprite::create("+ Queue", "goldFont.fnt", m_completion ? "GJ_button_02.png" : "GJ_button_04.png", 0.76f);
        auto* queueBtn = CCMenuItemSpriteExtra::create(m_queueBtnSpr, this, menu_selector(DashReplayPopup::onToggleQueue));
        row1->addChild(queueBtn);

        bool canVerify = m_completion.has_value() || m_practice.has_value();
        auto* verifySpr = ButtonSprite::create("Dry-Run Verify", "goldFont.fnt", canVerify ? "GJ_button_02.png" : "GJ_button_04.png", 0.76f);
        auto* verifyBtn = CCMenuItemSpriteExtra::create(verifySpr, this, menu_selector(DashReplayPopup::onVerify));
        row1->addChild(verifyBtn);

        row1->updateLayout();
        m_mainLayer->addChild(row1);

        // Row 2: Batch queue manager & Exports folder
        auto* row2 = CCMenu::create();
        row2->setPosition({size.width / 2.f, 32.f});
        row2->setContentSize({392.f, 40.f});
        row2->setLayout(RowLayout::create()->setGap(12.f)->setAutoScale(true));

        m_openQueueSpr = ButtonSprite::create("Render Queue (0)", "goldFont.fnt", "GJ_button_03.png", 0.74f);
        auto* openQueueBtn = CCMenuItemSpriteExtra::create(m_openQueueSpr, this, menu_selector(DashReplayPopup::onOpenQueue));
        row2->addChild(openQueueBtn);

        auto* folderSpr = ButtonSprite::create("Exports Folder", "goldFont.fnt", "GJ_button_05.png", 0.74f);
        auto* folderBtn = CCMenuItemSpriteExtra::create(folderSpr, this, menu_selector(DashReplayPopup::onOpenFolder));
        row2->addChild(folderBtn);

        row2->updateLayout();
        m_mainLayer->addChild(row2);

        refreshQueueButtons();
        return true;
    }

    void refreshQueueButtons() {
        auto& mgr = ReplayManager::get();
        bool queued = m_level && mgr.isLevelQueued(m_level->m_levelID.value(), m_level->m_levelName);
        if (m_queueBtnSpr) {
            if (!m_completion) {
                m_queueBtnSpr->setString("+ Queue");
                m_queueBtnSpr->updateBGImage("GJ_button_04.png");
            } else if (queued) {
                m_queueBtnSpr->setString("Queued");
                m_queueBtnSpr->updateBGImage("GJ_button_01.png");
            } else {
                m_queueBtnSpr->setString("+ Queue");
                m_queueBtnSpr->updateBGImage("GJ_button_02.png");
            }
        }
        if (m_openQueueSpr) {
            size_t count = mgr.renderQueueSize();
            m_openQueueSpr->setString(fmt::format("Render Queue ({})", count).c_str());
            m_openQueueSpr->updateBGImage(count > 0 ? "GJ_button_01.png" : "GJ_button_05.png");
        }
    }

    void onToggleQueue(CCObject*) {
        if (!m_completion) {
            FLAlertLayer::create("DashReplay", "No saved completion for this level yet.\nBeat the level in Normal Mode first!", "OK")->show();
            return;
        }
        if (m_level->m_levelString.empty()) {
            FLAlertLayer::create("DashReplay", "Please download the level first before adding it to the Render Queue.", "OK")->show();
            return;
        }
        auto& mgr = ReplayManager::get();
        int32_t lid = m_level->m_levelID.value();
        if (mgr.isLevelQueued(lid, m_level->m_levelName)) {
            mgr.dequeueLevel(lid, m_level->m_levelName);
        } else {
            mgr.enqueueLevel(m_level, *m_completion);
        }
        refreshQueueButtons();
    }

    void onOpenQueue(CCObject*) {
        Ref<DashReplayPopup> selfRef = this;
        if (auto* qp = RenderQueuePopup::create([selfRef]() {
            if (selfRef) selfRef->refreshQueueButtons();
        })) {
            qp->show();
        }
    }

    void onExport(CCObject*) {
        if (m_submitted) return;
        if (OfflineRenderer::get().isBusy() || ReplayManager::get().hasPendingTask() || ReplayManager::get().isQueueRunning()) {
            FLAlertLayer::create("DashReplay", "A previous export or render queue is still active.\nPlease wait a few seconds and try again.", "OK")->show();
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
        if (OfflineRenderer::get().isBusy() || ReplayManager::get().hasPendingTask() || ReplayManager::get().isQueueRunning()) {
            FLAlertLayer::create("DashReplay", "An export or render queue is currently active. Please wait a moment and try again.", "OK")->show();
            return;
        }
        if (m_levelInfo && m_levelInfo->m_isBusy) {
            FLAlertLayer::create("DashReplay", "Level page is still loading. Please wait a moment and try again.", "OK")->show();
            return;
        }
        std::optional<ReplayData> target = m_completion ? m_completion : m_practice;
        if (!target) {
            FLAlertLayer::create("DashReplay",
                m_level->isPlatformer()
                    ? "Play at least 5 seconds in Normal Mode first so DashReplay has a Platformer segment to verify."
                    : "Play at least 8% in Normal Mode (from 0%) first so DashReplay has a segment to verify.",
                "OK")->show();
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

    void visit() {
        auto* pl = PlayLayer::get();
        auto& mgr = ReplayManager::get();
        auto& renderer = OfflineRenderer::get();
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this &&
            mgr.mode() == ManagerMode::Rendering &&
            !pl->m_isPaused &&
            !renderer.isInFboVisit() &&
            renderer.canBlitToScreen() &&
            renderer.blitLastFrameToScreen()) {
            return;
        }
        GJBaseGameLayer::visit();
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
    struct Fields {
        bool m_suppressPersistentSave = false;
    };

    void resetLevel() {
        auto& mgr = ReplayManager::get();
        if (mgr.isInSilentCheckpointSync()) {
            PlayLayer::resetLevel();
            return;
        }
        if (mgr.hasPendingTask() || mgr.isReplaying()) {
            m_fields->m_suppressPersistentSave = true;
        }
        mgr.onPlayLayerBeforeReset(this);
        PlayLayer::resetLevel();
        mgr.onPlayLayerReset(this);
        if (mgr.isReplaying()) {
            m_fields->m_suppressPersistentSave = true;
        }
    }

    void resetLevelFromStart() {
        ReplayManager::get().onPlayLayerResetFromStart(this);
        PlayLayer::resetLevelFromStart();
    }

    void processCheckpoints() {
        auto* prevCP = this->getLastCheckpoint();
        auto* activating = this->m_activatedCheckpoint;
        PlayLayer::processCheckpoints();
        ReplayManager::get().onPlayLayerProcessCheckpoints(this, prevCP, activating);
    }

    void loadPersistentCheckpoint(std::string& save) {
        auto& mgr = ReplayManager::get();
        if (mgr.shouldSkipPersistentCheckpointLoad(this)) {
            m_fields->m_suppressPersistentSave = true;
            return;
        }
        mgr.onPlayLayerBeforeLoadPersistentCheckpoint(this, save);
        PlayLayer::loadPersistentCheckpoint(save);
        mgr.onPlayLayerAfterLoadPersistentCheckpoint(this);
    }

    void writePersistentSave() {
        if (m_fields->m_suppressPersistentSave || ReplayManager::get().isReplaying() || ReplayManager::get().hasPendingTask()) {
            // Never overwrite or wipe the player's live plat save during Dry-Run Verify or Export Video!
            return;
        }
        PlayLayer::writePersistentSave();
        ReplayManager::get().onPlayLayerWritePersistentSave(this);
    }

    void togglePracticeMode(bool practiceMode) {
        PlayLayer::togglePracticeMode(practiceMode);
        ReplayManager::get().onTogglePracticeMode(practiceMode);
    }

    void levelComplete() {
        auto& mgr = ReplayManager::get();
        bool wasVerifying = (mgr.mode() == ManagerMode::Verifying);
        bool wasRendering = (mgr.mode() == ManagerMode::Rendering);
        mgr.onPlayLayerComplete(this);
        if (wasVerifying) {
            // Do not trigger real completion popup/rewards during Dry-Run Verify
            return;
        }
        if (wasRendering && m_level && m_level->isPlatformer()) {
            // Preserve any active plat save on m_level during offline export (PlayLayer::levelComplete clears it)
            std::string savedPlat = m_level->m_platformerSave;
            std::string savedReplay = m_level->m_platformerSaveReplay;
            int savedVer = m_level->m_platformerSaveLevelVersion;
            int savedFmt = m_level->m_platformerSaveFormatVersion;
            PlayLayer::levelComplete();
            if (!savedPlat.empty()) {
                m_level->m_platformerSave = std::move(savedPlat);
                m_level->m_platformerSaveReplay = std::move(savedReplay);
                m_level->m_platformerSaveLevelVersion = savedVer;
                m_level->m_platformerSaveFormatVersion = savedFmt;
            }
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
        auto& mgr = ReplayManager::get();
        mgr.onPlayLayerBeforeQuit(this);
        PlayLayer::onQuit();
        mgr.onPlayLayerAfterQuit(this);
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

// ============================================================================
// UI Integration: MenuLayer (Render Queue Shortcut + Live Count Badge)
// ============================================================================

class $modify(DRMenuLayer, MenuLayer) {
    struct Fields {
        CCLabelBMFont* m_queueBadge = nullptr;
    };

    bool init() {
        if (!MenuLayer::init()) return false;

        auto* menu = this->getChildByID("right-side-menu");
        if (!menu) menu = this->getChildByID("bottom-menu");
        if (menu) {
            auto* iconSpr = CCSprite::createWithSpriteFrameName("GJ_playBtn2_001.png");
            if (!iconSpr) iconSpr = CCSprite::createWithSpriteFrameName("GJ_videoBtn_001.png");
            if (iconSpr) iconSpr->setScale(0.42f);

            auto* circle = CircleButtonSprite::create(
                iconSpr ? static_cast<CCNode*>(iconSpr) : static_cast<CCNode*>(CCLabelBMFont::create("Q", "bigFont.fnt")),
                CircleBaseColor::DarkPurple,
                CircleBaseSize::Medium
            );

            auto* badge = CCLabelBMFont::create("Q", "bigFont.fnt");
            badge->setScale(0.28f);
            badge->setPosition({circle->getContentSize().width / 2.f, 7.f});
            circle->addChild(badge, 5);
            m_fields->m_queueBadge = badge;

            auto* btn = CCMenuItemSpriteExtra::create(circle, this, menu_selector(DRMenuLayer::onOpenRenderQueue));
            btn->setID("dashreplay-queue-button"_spr);
            menu->addChild(btn);
            menu->updateLayout();
            ReplayManager::get().registerMenuBadge(badge);
            refreshBadge();
        }
        return true;
    }

    void onEnterTransitionDidFinish() {
        MenuLayer::onEnterTransitionDidFinish();
        refreshBadge();
        ReplayManager::get().showPendingAlertIfReady();
    }

    void refreshBadge() {
        if (!m_fields->m_queueBadge) return;
        size_t count = ReplayManager::get().renderQueueSize();
        if (count > 0) {
            m_fields->m_queueBadge->setString(fmt::format("Q:{}", count).c_str());
            m_fields->m_queueBadge->setColor({110, 255, 140});
        } else {
            m_fields->m_queueBadge->setString("Q");
            m_fields->m_queueBadge->setColor({220, 220, 220});
        }
    }

    void onOpenRenderQueue(CCObject*) {
        Ref<DRMenuLayer> selfRef = this;
        if (auto* qp = RenderQueuePopup::create([selfRef]() {
            if (selfRef) selfRef->refreshBadge();
        })) {
            qp->show();
        }
    }
};

// ============================================================================
// UI Integration: EndLevelLayer (1-Click "+ Queue" Right After Beating a Level)
// ============================================================================

class $modify(DREndLevelLayer, EndLevelLayer) {
    struct Fields {
        ButtonSprite* m_queueSpr = nullptr;
        Ref<GJGameLevel> m_level;
    };

    void customSetup() {
        EndLevelLayer::customSetup();

        // Never pollute EndLevelLayer during offline rendering or dry-run verification!
        auto& mgr = ReplayManager::get();
        if (mgr.mode() != ManagerMode::Recording || !mgr.lastAttemptSavedCompletion()) {
            return;
        }
        auto* pl = PlayLayer::get();
        if (!pl || !pl->m_level || !m_mainLayer) return;

        m_fields->m_level = pl->m_level;
        bool queued = mgr.isLevelQueued(pl->m_level->m_levelID.value(), pl->m_level->m_levelName);

        auto* spr = ButtonSprite::create(
            queued ? "In Queue (Remove)" : "+ Render Queue",
            "goldFont.fnt",
            queued ? "GJ_button_01.png" : "GJ_button_02.png",
            0.70f
        );
        spr->setScale(0.74f);
        m_fields->m_queueSpr = spr;

        auto* btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(DREndLevelLayer::onToggleEndQueue));
        btn->setID("dashreplay-end-queue-button"_spr);

        auto winSize = CCDirector::sharedDirector()->getWinSize();
        auto* menu = CCMenu::create();
        menu->setPosition({winSize.width / 2.f, winSize.height / 2.f - 134.f});
        menu->addChild(btn);
        m_mainLayer->addChild(menu, 10);
        // Ensure our menu's touch priority sits above GJDropDownLayer's modal touch swallow
        handleTouchPriority(this);
    }

    void onToggleEndQueue(CCObject*) {
        auto* level = m_fields->m_level.data();
        if (!level || !m_fields->m_queueSpr) return;
        auto& mgr = ReplayManager::get();
        int32_t lid = level->m_levelID.value();

        if (mgr.isLevelQueued(lid, level->m_levelName)) {
            mgr.dequeueLevel(lid, level->m_levelName);
            m_fields->m_queueSpr->setString("+ Render Queue");
            m_fields->m_queueSpr->updateBGImage("GJ_button_02.png");
            geode::Notification::create("Removed from Render Queue", geode::NotificationIcon::Info, 1.4f)->show();
        } else {
            auto compPath = getCompletionReplayPath(lid, level->m_levelName);
            auto replay = loadReplayFromFile(compPath);
            if (replay && mgr.enqueueLevel(level, *replay)) {
                m_fields->m_queueSpr->setString("In Queue (Remove)");
                m_fields->m_queueSpr->updateBGImage("GJ_button_01.png");
                geode::Notification::create("Added to Render Queue!", geode::NotificationIcon::Success, 1.4f)->show();
            }
        }
    }
};
