#pragma once

#include <Geode/Geode.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

using namespace geode::prelude;

// One input event. `frame` is GJGameState::m_currentProgress read at the entry of
// GJBaseGameLayer::processCommands, so recording and playback use the same clock.
struct Action {
    uint32_t frame = 0;
    uint8_t button = 1; // 1 = jump, 2/3 = platformer left/right
    bool down = false;
    bool p1 = true;
    uint32_t seq = 0; // original order, breaks ties between events on the same frame
};

// A jump press paired with its release. The optimizer slides the whole pair later.
struct Click {
    static constexpr uint32_t NONE = std::numeric_limits<uint32_t>::max();

    uint32_t press = 0;
    uint32_t release = NONE;
    uint32_t pressSeq = 0;
    uint32_t releaseSeq = 0;
    uint32_t maxDelay = 0;
    uint32_t delay = 0;
    int hits = 0; // how many times verification blamed this click
    bool p1 = true;
    uint8_t button = 1;

    uint32_t endFrame(uint32_t d) const {
        return (release == NONE ? press : release) + d;
    }
};

enum class Mode {
    Idle,       // normal play; records clicks in practice mode
    Playing,    // replaying `play`
    Optimizing, // optimizer owns the game loop
};

class Optimizer {
public:
    enum class Phase {
        Idle,
        Init,
        Advance,
        AdvanceRun,
        Search,
        TrialRun,
        VerifyLoad,
        VerifyRun,
        Done,
        Failed,
    };

    // `frame0` is a checkpoint taken at the very start of the level.
    void start(std::vector<Action> macro, CheckpointObject* frame0);
    void cancel();

    bool active() const;
    Phase phase() const { return m_phase; }
    std::string statusText() const;
    std::string const& error() const { return m_error; }
    std::vector<Action> const& result() const { return m_result; }
    size_t clickCount() const { return m_clicks.size(); }
    double averageDelay() const;

    // Runs for at most `budget`. `step` advances the real game by one physics tick.
    void tick(std::function<void(float)> const& step, std::chrono::milliseconds budget);

private:
    enum class Run { Pending, Reached, Died, Completed };

    Run runUntil(std::function<void(float)> const& step, uint32_t endFrame,
                 std::function<bool()> const& expired);
    std::vector<Action> schedule(int overrideClick, uint32_t overrideDelay) const;
    bool restore(CheckpointObject* cp, uint32_t expectFrame, std::vector<Action> sched);
    CheckpointObject* snapshot();
    void replaceBase(CheckpointObject* cp);
    void beginSearch();
    void finish(std::vector<Action> macro);
    void fail(std::string msg);
    void releaseAll();

    Phase m_phase = Phase::Idle;
    std::string m_error;

    std::vector<Action> m_macro;  // the input macro
    std::vector<Action> m_others; // actions that are not optimizable jump clicks
    std::vector<Click> m_clicks;
    std::vector<Action> m_result;

    CheckpointObject* m_base0 = nullptr; // frame 0
    CheckpointObject* m_base = nullptr;  // just before the click being searched
    uint32_t m_base0Frame = 0;
    uint32_t m_baseFrame = 0;

    size_t m_cur = 0;
    uint32_t m_lo = 0;
    uint32_t m_hi = 0;
    uint32_t m_mid = 0;
    uint32_t m_runEnd = 0;

    uint32_t m_maxDelay = 60;
    uint32_t m_lookahead = 90;
    uint32_t m_lastFrameOfMacro = 0;

    int m_repairs = 0;
    uint32_t m_lastFailFrame = 0;
    int m_timeouts = 0;
    int m_trials = 0;
    uint32_t m_stall = 0;
    bool m_triedStart = false;
    bool m_baselineOk = false;
};

class Bot {
public:
    static Bot& get();

    Mode mode = Mode::Idle;

    // Recording (practice mode)
    std::vector<Action> rec;
    bool recValid = false;

    // The macro that "Play" and "Optimize" work on.
    std::vector<Action> play;
    bool playOptimized = false;

    bool pendingOptimize = false;
    bool practiceFinish = false; // the level was just beaten in practice mode (the game switches practice off itself)
    std::string recNote; // shown on the end screen: what happened to the recording
    bool injecting = false;
    size_t injectedCount = 0; // diagnostics: actions injected since the schedule was set

    // Frame bookkeeping, written by the processCommands hook.
    uint32_t frame = 0;
    uint32_t lastDone = 0;
    bool stepped = false;

    // Simulation flags, written by the destroyPlayer / levelComplete hooks.
    bool simDied = false;
    bool simDone = false;
    uint32_t diedFrame = 0;
    std::string deathInfo;   // what killed the player in the simulation, for error messages

    // The snapshot of the level start is taken a few frames after the reset has fully settled.
    bool optPendingStart = false;
    int optWait = 0;

    Optimizer opt;
    int levelID = 0;

    // Scheduled playback.
    void setSchedule(std::vector<Action> sched, uint32_t startFrame);
    size_t scheduleSize() const { return m_sched.size(); }
    void inject(GJBaseGameLayer* gl, uint32_t frame);
    void syncHeld(GJBaseGameLayer* gl, uint32_t frame);
    void clearSimFlags();

    // Recording.
    void record(uint32_t frame, uint8_t button, bool down, bool p1);
    void truncateFrom(uint32_t frame);
    void reconcile(GJBaseGameLayer* gl, uint32_t frame);

    // Persistence (stored in the mod's save data).
    void saveMacro();
    void loadMacro();
    static std::string serialize(std::vector<Action> const& m);
    static std::vector<Action> deserialize(std::string const& s);

    void mute();
    void unmute();

private:
    std::vector<Action> m_sched;
    size_t m_idx = 0;
    bool m_muted = false;
    float m_music = 1.f;
    float m_sfx = 1.f;
};
