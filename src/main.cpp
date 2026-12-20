#include "Bot.hpp"

#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/Notification.hpp>

namespace {
    bool isPlayInstance(GJBaseGameLayer* gl) {
        auto* pl = PlayLayer::get();
        return pl && static_cast<GJBaseGameLayer*>(pl) == gl;
    }

    void toast(std::string const& text, NotificationIcon icon = NotificationIcon::Info) {
        Notification::create(text, icon, 2.5f)->show();
    }

    void showStatus(PlayLayer* pl, std::string const& text) {
        if (!pl) return;
        auto* node = pl->getChildByID("status-label"_spr);
        auto* label = typeinfo_cast<CCLabelBMFont*>(node);
        if (!label) {
            auto winSize = CCDirector::get()->getWinSize();
            label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
            label->setID("status-label"_spr);
            label->setScale(0.5f);
            label->setPosition({winSize.width / 2, winSize.height - 30.f});
            pl->addChild(label, 1000);
        }
        label->setString(text.c_str());
    }

    void hideStatus(PlayLayer* pl) {
        if (pl) pl->removeChildByID("status-label"_spr);
    }

    void startOptimizer(PlayLayer* pl) {
        auto& bot = Bot::get();
        bot.pendingOptimize = false;

        if (bot.play.empty()) {
            toast("No macro to optimize", NotificationIcon::Warning);
            return;
        }
        // "Replay" on the end screen leaves practice mode, so switch it back on.
        if (!pl->m_isPracticeMode) pl->togglePracticeMode(true);
        if (!pl->m_isPracticeMode) {
            toast("Could not turn on practice mode", NotificationIcon::Warning);
            return;
        }
        // The snapshot of the level start is taken a few frames later (see update),
        // once the reset has fully settled.
        bot.mode = Mode::Optimizing;
        bot.clearSimFlags();
        bot.mute();
        bot.optPendingStart = true;
        bot.optWait = 3;
        showStatus(pl, "Preparing...");
    }

    void finishOptimizer() {
        auto& bot = Bot::get();
        bool ok = bot.opt.phase() == Optimizer::Phase::Done;
        std::string message;

        if (ok) {
            bot.play = bot.opt.result();
            bot.playOptimized = true;
            bot.saveMacro();
            message = fmt::format(
                "Done. {} clicks were moved later, by {:.1f} frames on average.\n"
                "Open the pause menu and press \"Play bot\" to run it.",
                bot.opt.clickCount(), bot.opt.averageDelay()
            );
        }
        else {
            message = bot.opt.error().empty() ? "Optimization was cancelled." : bot.opt.error();
        }

        bot.mode = Mode::Idle;
        bot.unmute();
        hideStatus(PlayLayer::get());
        bot.opt.cancel();

        // Leave the update loop before touching the level.
        Loader::get()->queueInMainThread([ok, message]() {
            if (auto* pl = PlayLayer::get()) pl->resetLevelFromStart();
            FLAlertLayer::create(
                "Late Click Bot", message, "OK"
            )->show();
            (void)ok;
        });
    }
}

// --------------------------------------------------------------------------
// Game loop, input and recording
// --------------------------------------------------------------------------

class $modify(BotBaseLayer, GJBaseGameLayer) {
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (!isPlayInstance(this)) {
            GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
            return;
        }

        auto& bot = Bot::get();
        uint32_t f = m_gameState.m_currentProgress;
        bot.frame = f;

        // Inputs are normally injected in processQueuedButtons, at the exact tick the game
        // applies real clicks. This only catches anything that was somehow left behind.
        if ((bot.mode == Mode::Playing || bot.mode == Mode::Optimizing) && f > 0) {
            bot.inject(this, f - 1);
        }

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);

        bot.lastDone = f;
        bot.stepped = true;
    }

    // The game applies queued clicks here, once per physics tick. Recording and injecting at
    // this exact point keeps both on the same clock, even when one frame runs several ticks.
    void processQueuedButtons(float dt, bool clearInputQueue) {
        if (!isPlayInstance(this)) {
            GJBaseGameLayer::processQueuedButtons(dt, clearInputQueue);
            return;
        }

        auto& bot = Bot::get();
        uint32_t f = m_gameState.m_currentProgress;
        bot.frame = f;
        if (bot.mode == Mode::Playing || bot.mode == Mode::Optimizing) {
            bot.inject(this, f);
        }

        GJBaseGameLayer::processQueuedButtons(dt, clearInputQueue);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (!isPlayInstance(this)) {
            GJBaseGameLayer::handleButton(down, button, isPlayer1);
            return;
        }

        auto& bot = Bot::get();
        if (bot.mode != Mode::Idle) {
            // While the bot is playing or optimizing it owns the controls.
            if (!bot.injecting) return;
        }
        else if (!bot.injecting && bot.recValid && Mod::get()->getSettingValue<bool>("auto-record")) {
            bot.record(m_gameState.m_currentProgress, static_cast<uint8_t>(button), down, isPlayer1);
        }

        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void update(float dt) {
        auto& bot = Bot::get();
        if (bot.mode != Mode::Optimizing || !isPlayInstance(this)) {
            GJBaseGameLayer::update(dt);
            return;
        }

        if (bot.optPendingStart) {
            if (--bot.optWait > 0) return;
            bot.optPendingStart = false;
            auto* pl = PlayLayer::get();
            auto* cp = pl ? pl->createCheckpoint() : nullptr;
            if (!cp) {
                bot.mode = Mode::Idle;
                bot.unmute();
                hideStatus(pl);
                toast("Could not take a snapshot of the level", NotificationIcon::Error);
                return;
            }
            cp->retain();
            bot.opt.start(bot.play, cp);
            return;
        }

        auto budget = std::chrono::milliseconds(Mod::get()->getSettingValue<int64_t>("budget-ms"));
        bot.opt.tick([this](float step) { GJBaseGameLayer::update(step); }, budget);

        if (bot.opt.active()) {
            showStatus(PlayLayer::get(), bot.opt.statusText());
        }
        else {
            finishOptimizer();
        }
    }
};

// --------------------------------------------------------------------------
// PlayLayer: lifecycle, resets, death and completion
// --------------------------------------------------------------------------

class $modify(BotPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        auto& bot = Bot::get();
        bot.opt.cancel();
        bot.unmute();
        bot.mode = Mode::Idle;
        bot.pendingOptimize = false;
        bot.optPendingStart = false;
        bot.injecting = false;
        bot.practiceFinish = false;
        bot.rec.clear();
        bot.recValid = true; // recording starts with the level, whenever practice mode gets switched on
        bot.levelID = level->m_levelID.value();
        bot.loadMacro();
        return true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();

        auto& bot = Bot::get();
        uint32_t f = m_gameState.m_currentProgress;
        bot.frame = f;

        bot.practiceFinish = false;
        if (bot.mode == Mode::Optimizing) return;

        if (bot.mode == Mode::Playing) {
            bot.setSchedule(bot.play, f);
            bot.syncHeld(this, f);
            return;
        }

        if (bot.pendingOptimize) {
            startOptimizer(this);
            return;
        }

        if (f == 0) {
            // A fresh attempt from the very start: begin a new recording.
            bot.rec.clear();
            bot.recValid = true;
        }
        else if (bot.recValid) {
            // Respawned from a practice checkpoint: forget everything after it.
            bot.truncateFrom(f);
            bot.reconcile(this, f);
        }
    }

    void togglePracticeMode(bool practice) {
        PlayLayer::togglePracticeMode(practice);
        auto& bot = Bot::get();
        // The bot only ever plays in practice mode, so nothing it does can count
        // towards real progress or leaderboards.
        if (!practice && bot.mode == Mode::Playing) bot.mode = Mode::Idle;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        auto& bot = Bot::get();
        if (bot.mode == Mode::Optimizing) {
            // The game's hidden anti-cheat spike reacts to the player "teleporting",
            // which is exactly what loading a checkpoint looks like. It is not a hazard.
            if (object && object == m_anticheatSpike) return;
            if (!bot.simDied) {
                bot.simDied = true;
                bot.diedFrame = bot.frame;
                bot.deathInfo = fmt::format(
                    "frame {} (counter {}), {}, object {}, position ({:.0f}, {:.0f})",
                    bot.frame, m_gameState.m_currentProgress,
                    player == m_player2 ? "player 2" : "player 1",
                    object ? fmt::format("id {}", object->m_objectID) : std::string("none"),
                    player ? player->getPositionX() : 0.f, player ? player->getPositionY() : 0.f
                );
            }
            return; // no death animation, no respawn: the optimizer reloads state itself
        }
        PlayLayer::destroyPlayer(player, object);
    }

    // Touching the end portal starts an animation, and the game only calls levelComplete a
    // little later on a real-time timer. The simulation runs far faster than real time, so it
    // has to treat the start of the animation as the finish.
    void playEndAnimationToPos(CCPoint position) {
        auto& bot = Bot::get();
        if (bot.mode == Mode::Optimizing) {
            bot.simDone = true;
            return;
        }
        PlayLayer::playEndAnimationToPos(position);
    }

    void playPlatformerEndAnimationToPos(CCPoint position, bool instant) {
        auto& bot = Bot::get();
        if (bot.mode == Mode::Optimizing) {
            bot.simDone = true;
            return;
        }
        PlayLayer::playPlatformerEndAnimationToPos(position, instant);
    }

    void levelComplete() {
        auto& bot = Bot::get();
        if (bot.mode == Mode::Optimizing) {
            bot.simDone = true;
            return;
        }

        bot.recNote.clear();
        bot.practiceFinish = m_isPracticeMode;
        if (m_isPracticeMode) {
            if (bot.mode != Mode::Idle) {
                bot.recNote = "the bot was busy, nothing was recorded";
            }
            else if (!Mod::get()->getSettingValue<bool>("auto-record")) {
                bot.recNote = "auto-record is turned off in the mod settings";
            }
            else if (!bot.recValid) {
                bot.recNote = "the recording was interrupted";
            }
            else if (bot.rec.empty()) {
                bot.recNote = "no clicks were recorded";
            }
            else {
                bot.play = bot.rec;
                bot.playOptimized = false;
                bot.saveMacro();
                bot.recNote = fmt::format("recorded {} inputs", bot.play.size());
                toast(fmt::format("Bot: recorded {} inputs", bot.play.size()), NotificationIcon::Success);
            }
        }

        PlayLayer::levelComplete();
    }

    void onQuit() {
        auto& bot = Bot::get();
        bot.opt.cancel();
        bot.unmute();
        bot.mode = Mode::Idle;
        bot.pendingOptimize = false;
        bot.optPendingStart = false;
        PlayLayer::onQuit();
    }
};

// --------------------------------------------------------------------------
// Buttons (touch friendly, no keybinds needed)
// --------------------------------------------------------------------------

namespace {
    CCMenuItemSpriteExtra* makeButton(char const* text, CCObject* target, SEL_MenuHandler sel) {
        auto* spr = ButtonSprite::create(text, 95, true, "bigFont.fnt", "GJ_button_01.png", 26.f, 0.55f);
        return CCMenuItemSpriteExtra::create(spr, target, sel);
    }
}

class $modify(BotPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto& bot = Bot::get();
        auto winSize = CCDirector::get()->getWinSize();

        auto* menu = CCMenu::create();
        menu->setID("bot-menu"_spr);
        menu->setContentSize({110.f, 150.f});
        menu->setPosition({winSize.width - 70.f, winSize.height / 2 - 20.f});
        menu->setLayout(ColumnLayout::create()->setGap(8.f)->setAxisReverse(true));

        menu->addChild(makeButton("Play bot", this, menu_selector(BotPauseLayer::onBotPlay)));
        menu->addChild(makeButton("Stop", this, menu_selector(BotPauseLayer::onBotStop)));
        menu->addChild(makeButton("Late clicks", this, menu_selector(BotPauseLayer::onBotOptimize)));
        menu->updateLayout();
        this->addChild(menu, 10);

        std::string info = bot.play.empty()
            ? "Bot: no macro yet"
            : fmt::format("Bot: {} inputs{}", bot.play.size(), bot.playOptimized ? " (late)" : " (raw)");
        auto* label = CCLabelBMFont::create(info.c_str(), "bigFont.fnt");
        label->setScale(0.35f);
        label->setPosition({winSize.width - 70.f, winSize.height / 2 + 75.f});
        this->addChild(label, 10);
    }

    void onBotPlay(CCObject*) {
        auto& bot = Bot::get();
        if (bot.play.empty()) {
            toast("No macro yet. Beat the level in practice mode first.", NotificationIcon::Warning);
            return;
        }
        auto* pl = PlayLayer::get();
        if (!pl || !pl->m_isPracticeMode) {
            toast("The bot only plays in practice mode", NotificationIcon::Warning);
            return;
        }
        bot.mode = Mode::Playing;
        this->onRestartFull(nullptr);
    }

    void onBotStop(CCObject*) {
        auto& bot = Bot::get();
        bot.mode = Mode::Idle;
        toast("Bot stopped");
    }

    void onBotOptimize(CCObject*) {
        auto& bot = Bot::get();
        auto* pl = PlayLayer::get();
        if (bot.play.empty()) {
            toast("No macro yet. Beat the level in practice mode first.", NotificationIcon::Warning);
            return;
        }
        if (!pl || !pl->m_isPracticeMode) {
            toast("Turn on practice mode first", NotificationIcon::Warning);
            return;
        }
        bot.mode = Mode::Idle;
        bot.pendingOptimize = true;
        this->onRestartFull(nullptr);
    }
};

class $modify(BotEndLayer, EndLevelLayer) {
    void customSetup() {
        EndLevelLayer::customSetup();

        auto& bot = Bot::get();
        // The game switches practice mode off itself when the level is beaten, so ask
        // whether this finish was in practice mode rather than looking at the mode now.
        if (!m_playLayer || !bot.practiceFinish) return;

        auto winSize = CCDirector::get()->getWinSize();

        // A line that says what the bot did with this run.
        std::string note = "Bot: " + (bot.recNote.empty() ? std::string("ready") : bot.recNote);
        auto* label = CCLabelBMFont::create(note.c_str(), "bigFont.fnt");
        label->setScale(0.35f);
        label->setPosition({winSize.width / 2, 12.f});
        m_mainLayer->addChild(label, 10);

        if (bot.play.empty() || bot.mode != Mode::Idle) return;

        auto* spr = ButtonSprite::create("Late", 60, true, "bigFont.fnt", "GJ_button_01.png", 28.f, 0.6f);
        auto* btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(BotEndLayer::onBotOptimize));
        btn->setID("late-clicks-button"_spr);

        if (m_sideMenu) {
            m_sideMenu->addChild(btn);
            m_sideMenu->updateLayout();
        }
        else {
            auto* menu = CCMenu::create();
            menu->setPosition({winSize.width / 2, 40.f});
            menu->addChild(btn);
            m_mainLayer->addChild(menu, 10);
        }
    }

    void onBotOptimize(CCObject* sender) {
        Bot::get().pendingOptimize = true;
        this->onReplay(sender);
    }
};
