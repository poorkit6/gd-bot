#include "Bot.hpp"

#include <algorithm>
#include <sstream>

namespace {
    constexpr uint32_t MARGIN = 4; // snapshot this many frames before a click
    constexpr float TICK = 1.f / 240.f;

    void sortActions(std::vector<Action>& v) {
        std::stable_sort(v.begin(), v.end(), [](Action const& a, Action const& b) {
            if (a.frame != b.frame) return a.frame < b.frame;
            return a.seq < b.seq;
        });
    }
}

// ---------------------------------------------------------------- Bot

Bot& Bot::get() {
    static Bot instance;
    return instance;
}

void Bot::clearSimFlags() {
    simDied = false;
    simDone = false;
    diedFrame = 0;
    stepped = false;
    lastDone = 0;
}

void Bot::setSchedule(std::vector<Action> sched, uint32_t startFrame) {
    m_sched = std::move(sched);
    m_idx = 0;
    injectedCount = 0;
    while (m_idx < m_sched.size() && m_sched[m_idx].frame < startFrame) ++m_idx;
}

void Bot::inject(GJBaseGameLayer* gl, uint32_t f) {
    while (m_idx < m_sched.size() && m_sched[m_idx].frame <= f) {
        auto const a = m_sched[m_idx++];
        ++injectedCount;
        injecting = true;
        gl->handleButton(a.down, a.button, a.p1);
        injecting = false;
    }
}

// After loading a checkpoint the game does not know which buttons the macro is holding.
// Set the flag directly (a real handleButton call would trigger a fresh jump).
void Bot::syncHeld(GJBaseGameLayer* gl, uint32_t) {
    bool held[2] = {false, false};
    for (size_t i = 0; i < m_idx && i < m_sched.size(); ++i) {
        auto const& a = m_sched[i];
        if (a.button == 1) held[a.p1 ? 0 : 1] = a.down;
    }
    if (gl->m_player1) gl->m_player1->m_holdingButtons[1] = held[0];
    if (gl->m_player2) gl->m_player2->m_holdingButtons[1] = held[1];
    gl->m_queuedButtons.clear();
}

void Bot::record(uint32_t f, uint8_t button, bool down, bool p1) {
    Action a;
    a.frame = f;
    a.button = button;
    a.down = down;
    a.p1 = p1;
    a.seq = static_cast<uint32_t>(rec.size());
    rec.push_back(a);
}

void Bot::truncateFrom(uint32_t f) {
    std::erase_if(rec, [f](Action const& a) { return a.frame >= f; });
}

// After respawning from a checkpoint, make the recording agree with whether the
// player is actually holding jump on that frame.
void Bot::reconcile(GJBaseGameLayer* gl, uint32_t f) {
    for (int who = 0; who < 2; ++who) {
        bool p1 = who == 0;
        auto* player = p1 ? gl->m_player1 : gl->m_player2;
        if (!player) continue;
        bool desired = false;
        for (auto const& a : rec) {
            if (a.frame < f && a.button == 1 && a.p1 == p1) desired = a.down;
        }
        bool actual = player->m_holdingButtons[1];
        if (desired != actual) record(f, 1, actual, p1);
    }
}

std::string Bot::serialize(std::vector<Action> const& m) {
    std::ostringstream out;
    for (auto const& a : m) {
        out << a.frame << ' ' << int(a.button) << ' ' << (a.down ? 1 : 0) << ' ' << (a.p1 ? 1 : 0) << '\n';
    }
    return out.str();
}

std::vector<Action> Bot::deserialize(std::string const& s) {
    std::vector<Action> out;
    std::istringstream in(s);
    uint32_t frame;
    int button, down, p1;
    while (in >> frame >> button >> down >> p1) {
        Action a;
        a.frame = frame;
        a.button = static_cast<uint8_t>(button);
        a.down = down != 0;
        a.p1 = p1 != 0;
        a.seq = static_cast<uint32_t>(out.size());
        out.push_back(a);
    }
    return out;
}

void Bot::saveMacro() {
    auto* mod = Mod::get();
    mod->setSavedValue<std::string>(fmt::format("macro-{}", levelID), serialize(play));
    mod->setSavedValue<bool>(fmt::format("optimized-{}", levelID), playOptimized);
}

void Bot::loadMacro() {
    auto* mod = Mod::get();
    play = deserialize(mod->getSavedValue<std::string>(fmt::format("macro-{}", levelID), ""));
    playOptimized = mod->getSavedValue<bool>(fmt::format("optimized-{}", levelID), false);
}

void Bot::mute() {
    if (m_muted) return;
    auto* fmod = FMODAudioEngine::sharedEngine();
    m_music = fmod->m_musicVolume;
    m_sfx = fmod->m_sfxVolume;
    fmod->setBackgroundMusicVolume(0.f);
    fmod->setEffectsVolume(0.f);
    m_muted = true;
}

void Bot::unmute() {
    if (!m_muted) return;
    auto* fmod = FMODAudioEngine::sharedEngine();
    fmod->setBackgroundMusicVolume(m_music);
    fmod->setEffectsVolume(m_sfx);
    m_muted = false;
}

// ---------------------------------------------------------------- Optimizer

bool Optimizer::active() const {
    return m_phase != Phase::Idle && m_phase != Phase::Done && m_phase != Phase::Failed;
}

double Optimizer::averageDelay() const {
    if (m_clicks.empty()) return 0.0;
    double sum = 0;
    for (auto const& c : m_clicks) sum += c.delay;
    return sum / static_cast<double>(m_clicks.size());
}

void Optimizer::releaseAll() {
    if (m_base0) m_base0->release();
    if (m_base) m_base->release();
    m_base0 = nullptr;
    m_base = nullptr;
}

void Optimizer::cancel() {
    releaseAll();
    m_phase = Phase::Idle;
}

void Optimizer::fail(std::string msg) {
    m_error = std::move(msg);
    m_phase = Phase::Failed;
    releaseAll();
}

void Optimizer::finish(std::vector<Action> macro) {
    m_result = std::move(macro);
    for (uint32_t i = 0; i < m_result.size(); ++i) m_result[i].seq = i;
    m_phase = Phase::Done;
    releaseAll();
}

void Optimizer::start(std::vector<Action> macro, CheckpointObject* frame0) {
    releaseAll();
    m_error.clear();
    m_clicks.clear();
    m_others.clear();
    m_result.clear();
    m_cur = 0;
    m_repairs = 0;
    m_timeouts = 0;
    m_trials = 0;
    m_stall = 0;
    m_baselineOk = false;
    m_triedStart = false;

    auto* mod = Mod::get();
    m_maxDelay = static_cast<uint32_t>(mod->getSettingValue<int64_t>("max-delay"));
    m_lookahead = static_cast<uint32_t>(mod->getSettingValue<int64_t>("lookahead"));

    m_macro = std::move(macro);
    for (uint32_t i = 0; i < m_macro.size(); ++i) m_macro[i].seq = i;
    sortActions(m_macro);
    m_lastFrameOfMacro = m_macro.empty() ? 0 : m_macro.back().frame;

    std::vector<bool> used(m_macro.size(), false);
    for (size_t i = 0; i < m_macro.size(); ++i) {
        auto const& a = m_macro[i];
        if (!a.down || a.button != 1 || used[i]) continue;
        Click c;
        c.press = a.frame;
        c.pressSeq = a.seq;
        c.p1 = a.p1;
        c.button = a.button;
        used[i] = true;
        for (size_t j = i + 1; j < m_macro.size(); ++j) {
            auto const& b = m_macro[j];
            if (!used[j] && !b.down && b.button == a.button && b.p1 == a.p1) {
                c.release = b.frame;
                c.releaseSeq = b.seq;
                used[j] = true;
                break;
            }
        }
        m_clicks.push_back(c);
    }
    for (size_t i = 0; i < m_macro.size(); ++i) {
        if (!used[i]) m_others.push_back(m_macro[i]);
    }

    // A click may only slide as far as the next press of the same key.
    for (size_t i = 0; i < m_clicks.size(); ++i) {
        auto& c = m_clicks[i];
        uint32_t gap = m_maxDelay;
        for (size_t j = i + 1; j < m_clicks.size(); ++j) {
            auto const& n = m_clicks[j];
            if (n.p1 == c.p1 && n.button == c.button) {
                uint32_t from = c.release == Click::NONE ? c.press : c.release;
                gap = n.press > from ? std::min(gap, n.press - from - 1) : 0;
                break;
            }
        }
        c.maxDelay = gap;
    }

    auto* pl = PlayLayer::get();
    m_base0 = frame0;
    m_base0Frame = pl ? pl->m_gameState.m_currentProgress : 0;
    m_phase = Phase::Init;
}

std::string Optimizer::statusText() const {
    switch (m_phase) {
        case Phase::Init:
            return "Preparing...";
        case Phase::VerifyLoad:
        case Phase::VerifyRun:
            if (!m_baselineOk) return "Checking the simulation...";
            return fmt::format(
                "Verifying the full run (fix {}, last failure at {}/{})...",
                m_repairs, m_lastFailFrame, m_lastFrameOfMacro
            );
        case Phase::Done:
            return "Done";
        case Phase::Failed:
            return "Failed";
        default: {
            size_t total = m_clicks.size();
            return fmt::format("Moving clicks later: {}/{}", std::min(m_cur + 1, total), total);
        }
    }
}

std::vector<Action> Optimizer::schedule(int overrideClick, uint32_t overrideDelay) const {
    std::vector<Action> s = m_others;
    s.reserve(m_others.size() + m_clicks.size() * 2);
    for (size_t k = 0; k < m_clicks.size(); ++k) {
        auto const& c = m_clicks[k];
        uint32_t d = static_cast<int>(k) == overrideClick ? overrideDelay : c.delay;
        Action p;
        p.frame = c.press + d;
        p.button = c.button;
        p.down = true;
        p.p1 = c.p1;
        p.seq = c.pressSeq;
        s.push_back(p);
        if (c.release != Click::NONE) {
            Action r = p;
            r.frame = c.release + d;
            r.down = false;
            r.seq = c.releaseSeq;
            s.push_back(r);
        }
    }
    sortActions(s);
    return s;
}

CheckpointObject* Optimizer::snapshot() {
    auto* pl = PlayLayer::get();
    if (!pl) return nullptr;
    auto* cp = pl->createCheckpoint();
    if (!cp) return nullptr;
    cp->retain();
    return cp;
}

void Optimizer::replaceBase(CheckpointObject* cp) {
    if (m_base) m_base->release();
    m_base = cp;
    auto* pl = PlayLayer::get();
    m_baseFrame = pl ? pl->m_gameState.m_currentProgress : 0;
}

bool Optimizer::restore(CheckpointObject* cp, uint32_t expectFrame, std::vector<Action> sched) {
    auto* pl = PlayLayer::get();
    auto& bot = Bot::get();
    if (!pl || !cp) {
        fail("The level is no longer running.");
        return false;
    }
    bot.clearSimFlags();
    bot.deathInfo.clear();
    pl->loadFromCheckpoint(cp);
    uint32_t f = pl->m_gameState.m_currentProgress;
    if (f != expectFrame) {
        fail(fmt::format(
            "Loading a checkpoint did not restore the frame counter (expected {}, got {}). "
            "This GD version needs a different approach.",
            expectFrame, f
        ));
        return false;
    }
    bot.setSchedule(std::move(sched), f);
    bot.syncHeld(pl, f);
    m_stall = 0;
    return true;
}

Optimizer::Run Optimizer::runUntil(
    std::function<void(float)> const& step, uint32_t endFrame, std::function<bool()> const& expired
) {
    auto& bot = Bot::get();
    uint32_t lastSeen = std::numeric_limits<uint32_t>::max();
    while (true) {
        if (bot.simDied) return Run::Died;
        if (bot.simDone) return Run::Completed;
        if (bot.stepped && bot.lastDone >= endFrame) return Run::Reached;
        if (expired()) return Run::Pending;

        step(TICK);

        uint32_t now = bot.stepped ? bot.lastDone : std::numeric_limits<uint32_t>::max();
        if (now == lastSeen) {
            if (++m_stall > 4000) {
                // The game never started stepping. Give it one kick, then give up.
                auto* pl = PlayLayer::get();
                if (pl && !m_triedStart) {
                    m_triedStart = true;
                    m_stall = 0;
                    pl->startGame();
                } else {
                    fail("The game stopped advancing frames while simulating.");
                    return Run::Died;
                }
            }
        }
        else {
            m_stall = 0;
            lastSeen = now;
        }
    }
}

void Optimizer::beginSearch() {
    auto& c = m_clicks[m_cur];
    m_lo = 0;
    m_hi = c.maxDelay;
    if (m_hi == 0) {
        ++m_cur;
        m_phase = Phase::Advance;
    }
    else {
        m_phase = Phase::Search;
    }
}

void Optimizer::tick(std::function<void(float)> const& step, std::chrono::milliseconds budget) {
    auto const t0 = std::chrono::steady_clock::now();
    std::function<bool()> expired = [&]() {
        return std::chrono::steady_clock::now() - t0 >= budget;
    };

    auto* pl = PlayLayer::get();
    if (active() && (!pl || !pl->m_isPracticeMode)) {
        fail("Practice mode was turned off.");
        return;
    }

    while (active()) {
        if (expired()) return;

        switch (m_phase) {
            case Phase::Init: {
                if (!m_base0) {
                    fail("Could not take a snapshot of the level start.");
                    return;
                }
                m_base0->retain();
                m_base = m_base0;
                m_baseFrame = m_base0Frame;
                m_cur = 0;
                // First replay the untouched macro. If that does not finish the level
                // in the simulation, nothing we do afterwards can be trusted.
                m_phase = Phase::VerifyLoad;
                break;
            }

            case Phase::Advance: {
                if (m_cur >= m_clicks.size()) {
                    m_phase = Phase::VerifyLoad;
                    break;
                }
                uint32_t press = m_clicks[m_cur].press;
                uint32_t target = press > MARGIN ? press - MARGIN : 0;
                if (m_baseFrame >= target) {
                    beginSearch();
                    break;
                }
                if (!restore(m_base, m_baseFrame, schedule(-1, 0))) return;
                m_runEnd = target;
                m_phase = Phase::AdvanceRun;
                break;
            }

            case Phase::AdvanceRun: {
                auto r = runUntil(step, m_runEnd, expired);
                if (!active()) return;
                if (r == Run::Pending) return;
                if (r != Run::Reached) {
                    // Could not even reach the next click; stop searching and verify.
                    m_cur = m_clicks.size();
                    m_phase = Phase::VerifyLoad;
                    break;
                }
                auto* cp = snapshot();
                if (!cp) {
                    fail("Could not take a snapshot of the level.");
                    return;
                }
                replaceBase(cp);
                if (m_baseFrame > m_clicks[m_cur].press) {
                    fail("The simulation overshot a click while taking a snapshot.");
                    return;
                }
                beginSearch();
                break;
            }

            case Phase::Search: {
                if (m_lo >= m_hi) {
                    m_clicks[m_cur].delay = m_lo;
                    ++m_cur;
                    m_phase = Phase::Advance;
                    break;
                }
                m_mid = (m_lo + m_hi + 1) / 2;
                if (!restore(m_base, m_baseFrame, schedule(static_cast<int>(m_cur), m_mid))) return;
                auto const& c = m_clicks[m_cur];
                uint32_t end = c.endFrame(m_mid);
                if (m_cur + 1 < m_clicks.size()) end = std::max(end, m_clicks[m_cur + 1].endFrame(0));
                m_runEnd = end + m_lookahead;
                ++m_trials;
                m_phase = Phase::TrialRun;
                break;
            }

            case Phase::TrialRun: {
                auto r = runUntil(step, m_runEnd, expired);
                if (!active()) return;
                if (r == Run::Pending) return;
                if (r == Run::Died) m_hi = m_mid - 1;
                else m_lo = m_mid;
                m_phase = Phase::Search;
                break;
            }

            case Phase::VerifyLoad: {
                if (!restore(m_base0, m_base0Frame, schedule(-1, 0))) return;
                m_phase = Phase::VerifyRun;
                break;
            }

            case Phase::VerifyRun: {
                // A level can run for a long time after the last click, so be generous:
                // 60 seconds past the last input. Completion ends the run much sooner.
                uint32_t limit = m_lastFrameOfMacro + m_maxDelay + 240 * 60;
                auto r = runUntil(step, limit, expired);
                if (!active()) return;
                if (r == Run::Pending) return;

                if (r == Run::Completed) {
                    if (!m_baselineOk) {
                        m_baselineOk = true;
                        m_phase = Phase::Advance;
                        m_cur = 0;
                        break;
                    }
                    finish(schedule(-1, 0));
                    return;
                }

                auto& bot = Bot::get();
                uint32_t deathFrame = r == Run::Died ? bot.diedFrame : limit;

                if (!m_baselineOk && r != Run::Died) {
                    fail(fmt::format(
                        "The player was still alive {} frames after your last input but never reached the end of the level "
                        "in the simulation. Details: injected {}/{} inputs.",
                        limit - m_lastFrameOfMacro, bot.injectedCount, bot.scheduleSize()
                    ));
                    return;
                }
                if (!m_baselineOk) {
                    fail(fmt::format(
                        "Your macro does not finish the level when replayed in the simulation (it failed around frame {}). "
                        "Either the recording is incomplete (for example, the run was not one clean pass from the start), "
                        "or loading checkpoints does not restore the whole game state in this GD version.",
                        deathFrame
                    ) + "\nDetails: " + (bot.deathInfo.empty() ? std::string("none") : bot.deathInfo) +
                        fmt::format("; injected {}/{} inputs", bot.injectedCount, bot.scheduleSize()));
                    return;
                }

                // Alive but never finished: blaming "the last click" cannot fix that, and every
                // retry costs a full run. Say what the player looked like and stop after a few.
                if (r != Run::Died) {
                    ++m_timeouts;
                    auto* pl = PlayLayer::get();
                    std::string state = "no player";
                    if (pl && pl->m_player1) {
                        state = fmt::format(
                            "x={:.0f} y={:.0f} of level length {:.0f}, dead flag {}, end portal {}, simDone {}",
                            pl->m_player1->getPositionX(), pl->m_player1->getPositionY(), pl->m_levelLength,
                            pl->m_player1->m_isDead, pl->m_endPortal ? "yes" : "no", bot.simDone
                        );
                    }
                    log::warn("verify timeout #{}: {}", m_timeouts, state);
                    if (m_timeouts >= 3) {
                        fail(fmt::format(
                            "The shifted run stayed alive for {} frames after the last click but never finished the level "
                            "(this happened {} times in a row, after {} fixes). Details: {}; injected {}/{} inputs.",
                            limit - m_lastFrameOfMacro, m_timeouts, m_repairs, state, bot.injectedCount, bot.scheduleSize()
                        ));
                        return;
                    }
                }
                else {
                    m_timeouts = 0;
                }

                // A delayed click broke the run. Pull the latest delayed click before the
                // failure halfway back towards where you pressed it, then try again.
                int pick = -1;
                uint32_t bestPress = 0;
                for (size_t k = 0; k < m_clicks.size(); ++k) {
                    auto const& c = m_clicks[k];
                    uint32_t shifted = c.press + c.delay;
                    if (c.delay > 0 && shifted <= deathFrame && (pick < 0 || shifted >= bestPress)) {
                        pick = static_cast<int>(k);
                        bestPress = shifted;
                    }
                }
                m_lastFailFrame = deathFrame;
                if (pick < 0 || ++m_repairs > static_cast<int>(3 * m_clicks.size()) + 50) {
                    fail("Could not make the delayed run finish the level.");
                    return;
                }
                // First time a click is blamed, pull it halfway back. The second time,
                // put it back where you pressed it and leave it there.
                auto& blamed = m_clicks[pick];
                if (++blamed.hits == 1) blamed.delay /= 2;
                else blamed.delay = 0;
                m_phase = Phase::VerifyLoad;
                break;
            }

            default:
                return;
        }
    }
}
