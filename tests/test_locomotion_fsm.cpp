// LocomotionFSM unit tests
#include <catch_amalgamated.hpp>
#include <cmath>
#include "rendering/animation/locomotion_fsm.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/animation/creature_locomotion.hpp"
#include "rendering/animation/sample_time.hpp"

using namespace wowee::rendering;
namespace anim = wowee::rendering::anim;

// Helper: create a capability set with basic locomotion resolved
static AnimCapabilitySet makeLocoCaps() {
    AnimCapabilitySet caps;
    caps.resolvedStand = anim::STAND;
    caps.resolvedWalk = anim::WALK;
    caps.resolvedRun = anim::RUN;
    caps.resolvedSprint = anim::SPRINT;
    caps.resolvedWalkBackwards = anim::WALK_BACKWARDS;
    caps.resolvedJumpStart = anim::JUMP_START;
    caps.resolvedJump = anim::JUMP;
    caps.resolvedJumpEnd = anim::JUMP_END;
    caps.resolvedSwimIdle = anim::SWIM_IDLE;
    caps.resolvedSwim = anim::SWIM;
    caps.hasStand = true;
    caps.hasWalk = true;
    caps.hasRun = true;
    caps.hasSprint = true;
    caps.hasWalkBackwards = true;
    caps.hasJump = true;
    caps.hasSwim = true;
    return caps;
}

static LocomotionFSM::Input idle() {
    LocomotionFSM::Input in;
    in.deltaTime = 0.016f;
    return in;
}

TEST_CASE("LocomotionFSM: IDLE → WALK on move start (non-sprinting)", "[locomotion]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();

    auto in = idle();
    in.moving = true;
    auto out = fsm.resolve(in, caps);

    REQUIRE(out.valid);
    REQUIRE(out.animId == anim::WALK);
    REQUIRE(out.loop == true);
    CHECK(fsm.getState() == LocomotionFSM::State::WALK);
}

TEST_CASE("LocomotionFSM: IDLE → RUN on move start (sprinting)", "[locomotion]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();

    auto in = idle();
    in.moving = true;
    in.sprinting = true;
    auto out = fsm.resolve(in, caps);

    REQUIRE(out.valid);
    REQUIRE(out.animId == anim::RUN);
    CHECK(fsm.getState() == LocomotionFSM::State::RUN);
}

TEST_CASE("LocomotionFSM: WALK and RUN transition to IDLE immediately on move stop", "[locomotion]") {
    auto caps = makeLocoCaps();
    constexpr float dt60 = 1.0f / 60.0f;

    // WALK -> IDLE on exact release frame
    {
        LocomotionFSM fsm;
        auto in = idle();
        in.deltaTime = dt60;
        in.moving = true;
        in.movingForward = true;
        REQUIRE(fsm.resolve(in, caps).animId == anim::WALK);
        CHECK(fsm.getState() == LocomotionFSM::State::WALK);

        in.moving = false;
        in.movingForward = false;
        auto out = fsm.resolve(in, caps);
        CHECK(fsm.getState() == LocomotionFSM::State::IDLE);
        CHECK(out.animId == anim::STAND);
    }

    // RUN -> IDLE on exact release frame (W -> Stop and Q/E -> Stop)
    for (bool strafe : {false, true}) {
        LocomotionFSM fsm;
        auto in = idle();
        in.deltaTime = dt60;
        in.moving = true;
        in.sprinting = true;
        in.movingForward = !strafe;
        in.strafeLeft = strafe;
        REQUIRE(fsm.resolve(in, caps).animId == anim::RUN);
        CHECK(fsm.getState() == LocomotionFSM::State::RUN);

        in.moving = false;
        in.sprinting = false;
        in.movingForward = false;
        in.strafeLeft = false;
        auto out = fsm.resolve(in, caps);
        CHECK(fsm.getState() == LocomotionFSM::State::IDLE);
        CHECK(out.animId == anim::STAND);
    }

    // WALK_BACKWARDS -> IDLE on exact release frame (S -> Stop)
    {
        LocomotionFSM fsm;
        auto in = idle();
        in.deltaTime = dt60;
        in.moving = true;
        in.movingBackward = true;
        REQUIRE(fsm.resolve(in, caps).animId == anim::WALK_BACKWARDS);

        in.moving = false;
        in.movingBackward = false;
        auto out = fsm.resolve(in, caps);
        CHECK(fsm.getState() == LocomotionFSM::State::IDLE);
        CHECK(out.animId == anim::STAND);
    }
}

TEST_CASE("LocomotionFSM: direction reversals transition directly without IDLE flash", "[locomotion]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    constexpr float dt60 = 1.0f / 60.0f;

    // W (RUN) -> S (WALK_BACKWARDS) -> W (RUN)
    auto in = idle();
    in.deltaTime = dt60;
    in.moving = true;
    in.sprinting = true;
    in.movingForward = true;
    REQUIRE(fsm.resolve(in, caps).animId == anim::RUN);
    CHECK(fsm.getState() == LocomotionFSM::State::RUN);

    in.movingForward = false;
    in.movingBackward = true;
    in.sprinting = false;
    auto rev = fsm.resolve(in, caps);
    CHECK(fsm.getState() == LocomotionFSM::State::WALK);
    CHECK(rev.animId == anim::WALK_BACKWARDS);

    in.movingBackward = false;
    in.movingForward = true;
    in.sprinting = true;
    auto fwd = fsm.resolve(in, caps);
    CHECK(fsm.getState() == LocomotionFSM::State::RUN);
    CHECK(fwd.animId == anim::RUN);

    // Q -> E strafe reversal stays RUN
    in.movingForward = false;
    in.strafeLeft = true;
    CHECK(fsm.resolve(in, caps).animId == anim::RUN);
    in.strafeLeft = false;
    in.strafeRight = true;
    CHECK(fsm.resolve(in, caps).animId == anim::RUN);
    CHECK(fsm.getState() == LocomotionFSM::State::RUN);
}

TEST_CASE("LocomotionFSM: WALK → JUMP_START on jump", "[locomotion]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();

    // Start walking
    auto in = idle();
    in.moving = true;
    fsm.resolve(in, caps);

    // Jump
    in.jumping = true;
    in.grounded = false;
    auto out = fsm.resolve(in, caps);

    REQUIRE(out.valid);
    REQUIRE(out.animId == anim::JUMP_START);
    CHECK(fsm.getState() == LocomotionFSM::State::JUMP_START);
}

TEST_CASE("LocomotionFSM: SWIM_IDLE → SWIM on move start while swimming", "[locomotion]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();

    // Enter swim idle
    auto in = idle();
    in.swimming = true;
    fsm.resolve(in, caps);
    CHECK(fsm.getState() == LocomotionFSM::State::SWIM_IDLE);

    // Start swimming
    in.moving = true;
    auto out = fsm.resolve(in, caps);

    REQUIRE(out.valid);
    REQUIRE(out.animId == anim::SWIM);
    CHECK(fsm.getState() == LocomotionFSM::State::SWIM);
}

TEST_CASE("LocomotionFSM: backward walking resolves WALK_BACKWARDS", "[locomotion]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();

    auto in = idle();
    in.moving = true;
    in.movingBackward = true;
    auto out = fsm.resolve(in, caps);

    REQUIRE(out.valid);
    // Should use WALK_BACKWARDS when available
    CHECK(out.animId == anim::WALK_BACKWARDS);
}

TEST_CASE("LocomotionFSM: STAY when WALK_BACKWARDS missing from caps", "[locomotion]") {
    LocomotionFSM fsm;
    AnimCapabilitySet caps;
    caps.resolvedStand = anim::STAND;
    caps.resolvedWalk = anim::WALK;
    caps.hasStand = true;
    caps.hasWalk = true;
    // No WALK_BACKWARDS in caps

    auto in = idle();
    in.moving = true;
    in.movingBackward = true;
    auto out = fsm.resolve(in, caps);

    // Should still resolve something - falls back to walk
    REQUIRE(out.valid);
}

TEST_CASE("LocomotionFSM: reset restores IDLE", "[locomotion]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();

    auto in = idle();
    in.moving = true;
    fsm.resolve(in, caps);
    CHECK(fsm.getState() == LocomotionFSM::State::WALK);

    fsm.reset();
    CHECK(fsm.getState() == LocomotionFSM::State::IDLE);
}

TEST_CASE("Moving landings resolve directly to stride without a transient landing pose", "[locomotion]") {
    auto caps = makeLocoCaps();
    for (auto airborne : {LocomotionFSM::State::JUMP_START, LocomotionFSM::State::JUMP_MID}) {
        for (bool running : {false, true}) {
            LocomotionFSM fsm;
            fsm.setState(airborne);
            auto in = idle();
            in.moving = true;
            in.sprinting = running;
            fsm.resolve(in, caps);
            CHECK(fsm.getState() == (running ? LocomotionFSM::State::RUN : LocomotionFSM::State::WALK));
        }
        LocomotionFSM fsm;
        fsm.setState(airborne);
        fsm.resolve(idle(), caps);
        CHECK(fsm.getState() == LocomotionFSM::State::JUMP_END);
    }
}

TEST_CASE("LocomotionFSM: running jump with mid-air stop lands in JUMP_END", "[locomotion]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();

    // Run, jump, release W right before landing: must land in JUMP_END, not RUN.
    auto in = idle();
    in.moving = true;
    in.sprinting = true;
    in.movingForward = true;
    REQUIRE(fsm.resolve(in, caps).animId == anim::RUN);

    in.grounded = false;
    in.jumping = true;
    REQUIRE(fsm.resolve(in, caps).animId == anim::JUMP_START);

    in.moving = false;
    in.sprinting = false;
    in.movingForward = false;
    in.jumping = false;
    in.grounded = true;
    auto land = fsm.resolve(in, caps);
    CHECK(fsm.getState() == LocomotionFSM::State::JUMP_END);
    CHECK(land.animId == anim::JUMP_END);
}

TEST_CASE("LocomotionFSM: swim stop transitions immediately to SWIM_IDLE without forward flash", "[locomotion][swim]") {
    auto caps = makeLocoCaps();
    caps.resolvedSwimBackwards = anim::SWIM_BACKWARDS;
    caps.resolvedSwimLeft = anim::SWIM_LEFT;
    caps.resolvedSwimRight = anim::SWIM_RIGHT;
    for (auto direction : {anim::SWIM, anim::SWIM_BACKWARDS, anim::SWIM_LEFT, anim::SWIM_RIGHT}) {
        LocomotionFSM fsm;
        auto in = idle();
        in.swimming = true;
        in.moving = true;
        in.movingBackward = direction == anim::SWIM_BACKWARDS;
        in.strafeLeft = direction == anim::SWIM_LEFT;
        in.strafeRight = direction == anim::SWIM_RIGHT;
        REQUIRE(fsm.resolve(in, caps).animId == direction);
        in.moving = in.movingBackward = in.strafeLeft = in.strafeRight = false;
        CHECK(fsm.resolve(in, caps).animId == anim::SWIM_IDLE);
        CHECK(fsm.getState() == LocomotionFSM::State::SWIM_IDLE);
        in.moving = true;
        CHECK(fsm.resolve(in, caps).animId == anim::SWIM);
    }
}

// ── Turning in place ─────────────────────────────────────────────────────────
// Build 8606 shuffles a standing character's feet while it turns, by keyboard
// or mouse-look, and keeps stepping for a cycle after the turn stops
// (_experiments/20261118T1952.turn_shuffle).

static LocomotionFSM::Input turning(int direction, uint32_t currentAnimId, float timeMs) {
    auto in = idle();
    in.turnDirection = direction;
    in.haveAnimState = true;
    in.currentAnimId = currentAnimId;
    in.currentAnimTime = timeMs;
    in.currentAnimDuration = 500.0f;
    return in;
}

TEST_CASE("LocomotionFSM: turning left in place plays ShuffleLeft", "[locomotion][turn]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    auto out = fsm.resolve(turning(1, anim::STAND, 0.0f), caps);
    REQUIRE(out.valid);
    CHECK(out.animId == anim::SHUFFLE_LEFT);
    CHECK(out.loop);
    CHECK(fsm.getState() == LocomotionFSM::State::TURN);
}

TEST_CASE("LocomotionFSM: turning right in place plays ShuffleRight", "[locomotion][turn]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    auto out = fsm.resolve(turning(-1, anim::STAND, 0.0f), caps);
    CHECK(out.animId == anim::SHUFFLE_RIGHT);
}

TEST_CASE("LocomotionFSM: shuffle steps one more cycle after the turn stops", "[locomotion][turn]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    fsm.resolve(turning(1, anim::STAND, 0.0f), caps);
    fsm.resolve(turning(1, anim::SHUFFLE_LEFT, 100.0f), caps);
    // Turn released mid-cycle: the shuffle keeps playing.
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_LEFT, 200.0f), caps).animId == anim::SHUFFLE_LEFT);
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_LEFT, 480.0f), caps).animId == anim::SHUFFLE_LEFT);
    // That cycle had a turn in it: one more.
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_LEFT, 10.0f), caps).animId == anim::SHUFFLE_LEFT);
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_LEFT, 450.0f), caps).animId == anim::SHUFFLE_LEFT);
    // A whole cycle without a turn: back to Stand.
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_LEFT, 5.0f), caps).animId == anim::STAND);
    CHECK(fsm.getState() == LocomotionFSM::State::IDLE);
}

TEST_CASE("LocomotionFSM: mouse-look turning in steps keeps one shuffle going", "[locomotion][turn]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    fsm.resolve(turning(-1, anim::STAND, 0.0f), caps);
    float t = 0.0f;
    // Facing changes on one frame in ten; frames in between have no turn.
    for (int frame = 1; frame < 200; ++frame) {
        t = std::fmod(t + 16.0f, 500.0f);
        const auto out = fsm.resolve(turning(frame % 10 == 0 ? -1 : 0, anim::SHUFFLE_RIGHT, t), caps);
        REQUIRE(out.animId == anim::SHUFFLE_RIGHT);
    }
}

TEST_CASE("LocomotionFSM: a one-frame turn still plays a whole shuffle", "[locomotion][turn]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    fsm.resolve(turning(-1, anim::STAND, 0.0f), caps);
    // The renderer has not started the shuffle yet.
    CHECK(fsm.resolve(turning(0, anim::STAND, 900.0f), caps).animId == anim::SHUFFLE_RIGHT);
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_RIGHT, 0.0f), caps).animId == anim::SHUFFLE_RIGHT);
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_RIGHT, 300.0f), caps).animId == anim::SHUFFLE_RIGHT);
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_RIGHT, 20.0f), caps).animId == anim::SHUFFLE_RIGHT);
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_RIGHT, 400.0f), caps).animId == anim::SHUFFLE_RIGHT);
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_RIGHT, 10.0f), caps).animId == anim::STAND);
}

TEST_CASE("LocomotionFSM: reversing the turn switches the shuffle", "[locomotion][turn]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    fsm.resolve(turning(1, anim::STAND, 0.0f), caps);
    fsm.resolve(turning(1, anim::SHUFFLE_LEFT, 100.0f), caps);
    CHECK(fsm.resolve(turning(-1, anim::SHUFFLE_LEFT, 200.0f), caps).animId == anim::SHUFFLE_RIGHT);
    // The left shuffle still reported by the renderer does not end the right one.
    CHECK(fsm.resolve(turning(0, anim::SHUFFLE_LEFT, 10.0f), caps).animId == anim::SHUFFLE_RIGHT);
}

TEST_CASE("LocomotionFSM: moving ends the turn at once", "[locomotion][turn]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    fsm.resolve(turning(1, anim::STAND, 0.0f), caps);
    auto in = turning(1, anim::SHUFFLE_LEFT, 100.0f);
    in.moving = true;
    in.sprinting = true;
    CHECK(fsm.resolve(in, caps).animId == anim::RUN);
}

TEST_CASE("LocomotionFSM: no shuffle while swimming or airborne", "[locomotion][turn]") {
    auto caps = makeLocoCaps();
    {
        LocomotionFSM fsm;
        auto in = turning(1, anim::STAND, 0.0f);
        in.swimming = true;
        CHECK(fsm.resolve(in, caps).animId == anim::SWIM_IDLE);
    }
    {
        LocomotionFSM fsm;
        auto in = turning(1, anim::STAND, 0.0f);
        in.grounded = false;
        CHECK(fsm.resolve(in, caps).animId == anim::JUMP);
    }
}

TEST_CASE("TurnBodyLag: standing keyboard turn leads with camera and catches up smoothly", "[locomotion][turn]") {
    using namespace wowee::rendering;
    constexpr float dt = 1.0f / 60.0f;
    constexpr float turnSpeedDegPerSec = 180.0f;

    // Starting a left turn (+180 deg/s): camera/logical facing rotates first,
    // visual body lags behind (negative offset) and settles near ~55 deg.
    float lag = 0.0f;
    for (int i = 0; i < 4; ++i) { // ~67ms
        lag = stepTurnBodyLagDeg(lag, turnSpeedDegPerSec * dt, dt, true);
    }
    CHECK(lag < -8.0f);
    CHECK(lag > -14.0f);
    CHECK(turnBodyCatchupDirection(lag) == 1);

    for (int i = 0; i < 90; ++i) { // 1.5s steady hold
        lag = stepTurnBodyLagDeg(lag, turnSpeedDegPerSec * dt, dt, true);
    }
    CHECK(lag < -50.0f);
    CHECK(lag >= -kMaxTurnBodyLagDeg);
    CHECK(turnBodyCatchupDirection(lag) == 1);

    // Releasing the turn key: body smoothly catches up toward 0 over ~0.6s
    // while continuing to request ShuffleLeft (+1) until nearly aligned.
    for (int i = 0; i < 6; ++i) { // 100ms after release
        lag = stepTurnBodyLagDeg(lag, 0.0f, dt, true);
    }
    CHECK(lag < -35.0f);
    CHECK(turnBodyCatchupDirection(lag) == 1);

    for (int i = 0; i < 36; ++i) { // 700ms total after release
        lag = stepTurnBodyLagDeg(lag, 0.0f, dt, true);
    }
    CHECK(std::abs(lag) < 8.0f);

    for (int i = 0; i < 60; ++i) {
        lag = stepTurnBodyLagDeg(lag, 0.0f, dt, true);
    }
    CHECK(lag == 0.0f);
    CHECK(turnBodyCatchupDirection(lag) == 0);

    // Right turn (-180 deg/s) produces symmetric positive lag and catchup -1.
    float rightLag = 0.0f;
    for (int i = 0; i < 30; ++i) {
        rightLag = stepTurnBodyLagDeg(rightLag, -turnSpeedDegPerSec * dt, dt, true);
    }
    CHECK(rightLag > 35.0f);
    CHECK(turnBodyCatchupDirection(rightLag) == -1);

    // Moving decays any residual lag rapidly without accumulating more.
    float moveLag = rightLag;
    for (int i = 0; i < 12; ++i) { // 200ms
        moveLag = stepTurnBodyLagDeg(moveLag, -turnSpeedDegPerSec * dt, dt, false);
    }
    CHECK(std::abs(moveLag) < 2.0f);

    // Non-positive or non-finite dt preserves clamped lag safely.
    CHECK(stepTurnBodyLagDeg(25.0f, 10.0f, 0.0f, true) == Catch::Approx(25.0f));
    CHECK(stepTurnBodyLagDeg(90.0f, 10.0f, -0.1f, true) == Catch::Approx(kMaxTurnBodyLagDeg));
}

TEST_CASE("StandingTurn: RMB mouse-look twists upper body first and keeps feet planted within +-60 deg", "[locomotion][turn]") {
    using namespace wowee::rendering;
    constexpr float dt = 1.0f / 60.0f;
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

    // 1. Small/medium RMB turn (+25 deg left): feet stay planted (-25 deg relative
    // to facing -> 0 deg world shift), zero shuffle, SpineLow + Head split +25 deg.
    StandingTurnState state{};
    auto out = stepStandingTurn(state, {
        .logicalDeltaDeg = 25.0f,
        .dt = dt,
        .groundedStationary = true,
        .keyTurning = false,
        .hasSpineLow = true,
    });
    state = out.state;
    CHECK(state.footLagDeg == Catch::Approx(-25.0f));
    CHECK(out.shuffleDirection == 0);
    CHECK(out.spineLowYawRad == Catch::Approx(12.5f * kDegToRad));
    CHECK(out.headYawRad == Catch::Approx(12.5f * kDegToRad));
    CHECK((out.spineLowYawRad + out.headYawRad) == Catch::Approx(25.0f * kDegToRad));

    // Holding stationary after releasing RMB (5 seconds): feet remain planted at -25 deg
    // with zero decay and zero shuffle (matching Native TBC 2.4.3).
    for (int i = 0; i < 300; ++i) {
        out = stepStandingTurn(state, {
            .logicalDeltaDeg = 0.0f,
            .dt = dt,
            .groundedStationary = true,
            .keyTurning = false,
            .hasSpineLow = true,
        });
        state = out.state;
        CHECK(out.shuffleDirection == 0);
    }
    CHECK(state.footLagDeg == Catch::Approx(-25.0f));

    // 2. High-DPI slow RMB creep (0.08 deg/frame at 240 Hz for 200 frames = +16 deg)
    // accumulates smoothly without quantization loss.
    StandingTurnState creep{};
    for (int i = 0; i < 200; ++i) {
        auto cOut = stepStandingTurn(creep, {
            .logicalDeltaDeg = 0.08f,
            .dt = 1.0f / 240.0f,
            .groundedStationary = true,
            .keyTurning = false,
            .hasSpineLow = true,
        });
        creep = cOut.state;
        CHECK(cOut.shuffleDirection == 0);
    }
    CHECK(creep.footLagDeg == Catch::Approx(-16.0f).margin(1e-3f));

    // 3. Advancing RMB turn up to 59.5 deg still does not shuffle; crossing 60 deg
    // pulls feet along at -60 deg and emits ShuffleLeft (+1) only while pushed past 60 deg.
    out = stepStandingTurn(state, {
        .logicalDeltaDeg = 34.5f, // -25 - 34.5 = -59.5 deg
        .dt = dt,
        .groundedStationary = true,
        .keyTurning = false,
        .hasSpineLow = true,
    });
    state = out.state;
    CHECK(state.footLagDeg == Catch::Approx(-59.5f));
    CHECK(out.shuffleDirection == 0);

    out = stepStandingTurn(state, {
        .logicalDeltaDeg = 10.0f, // -59.5 - 10.0 = -69.5 -> clamped to -60.0
        .dt = dt,
        .groundedStationary = true,
        .keyTurning = false,
        .hasSpineLow = true,
    });
    state = out.state;
    CHECK(state.footLagDeg == Catch::Approx(-60.0f));
    CHECK(out.shuffleDirection == 1);
    CHECK(out.spineLowYawRad == Catch::Approx(30.0f * kDegToRad));
    CHECK(out.headYawRad == Catch::Approx(30.0f * kDegToRad));

    // Stopping mouse movement at -60 deg stops requesting new shuffles and retains -60 deg.
    out = stepStandingTurn(state, {
        .logicalDeltaDeg = 0.0f,
        .dt = dt,
        .groundedStationary = true,
        .keyTurning = false,
        .hasSpineLow = true,
    });
    state = out.state;
    CHECK(state.footLagDeg == Catch::Approx(-60.0f));
    CHECK(out.shuffleDirection == 0);

    // Reversing right by -90 deg (-60 - (-90) = +30 deg) untwists through 0 without shuffling;
    // another -35 deg (+30 - (-35) = +65 -> +60) triggers ShuffleRight (-1).
    out = stepStandingTurn(state, {
        .logicalDeltaDeg = -90.0f,
        .dt = dt,
        .groundedStationary = true,
        .keyTurning = false,
        .hasSpineLow = true,
    });
    state = out.state;
    CHECK(state.footLagDeg == Catch::Approx(30.0f));
    CHECK(out.shuffleDirection == 0);

    out = stepStandingTurn(state, {
        .logicalDeltaDeg = -35.0f,
        .dt = dt,
        .groundedStationary = true,
        .keyTurning = false,
        .hasSpineLow = true,
    });
    state = out.state;
    CHECK(state.footLagDeg == Catch::Approx(60.0f));
    CHECK(out.shuffleDirection == -1);

    // 4. Starting translational movement decays residual RMB foot twist rapidly.
    for (int i = 0; i < 15; ++i) {
        out = stepStandingTurn(state, {
            .logicalDeltaDeg = 0.0f,
            .dt = dt,
            .groundedStationary = false,
            .keyTurning = false,
            .hasSpineLow = true,
        });
        state = out.state;
        CHECK(out.shuffleDirection == 0);
    }
    CHECK(std::abs(state.footLagDeg) < 1.0f);

    // 5. Keyboard A tap (+40 deg < 60 deg) shuffles immediately and aligns all the way to 0 after release.
    StandingTurnState keyState{};
    for (int i = 0; i < 12; ++i) { // 200ms @ 180 deg/s = 36 deg
        out = stepStandingTurn(keyState, {
            .logicalDeltaDeg = 180.0f * dt,
            .dt = dt,
            .groundedStationary = true,
            .keyTurning = true,
            .hasSpineLow = true,
        });
        keyState = out.state;
        CHECK(out.shuffleDirection == 1);
    }
    CHECK(keyState.footLagDeg < -20.0f);
    CHECK(keyState.aligningToFacing);

    bool sawCatchupShuffle = false;
    for (int i = 0; i < 90; ++i) {
        out = stepStandingTurn(keyState, {
            .logicalDeltaDeg = 0.0f,
            .dt = dt,
            .groundedStationary = true,
            .keyTurning = false,
            .hasSpineLow = true,
        });
        keyState = out.state;
        if (out.shuffleDirection == 1) sawCatchupShuffle = true;
    }
    CHECK(sawCatchupShuffle);
    CHECK(keyState.footLagDeg == 0.0f);
    CHECK_FALSE(keyState.aligningToFacing);

    // 6. Quadruped models without SpineLow or Head align full body and emit zero bone overrides.
    StandingTurnState quad{};
    out = stepStandingTurn(quad, {
        .logicalDeltaDeg = 20.0f,
        .dt = dt,
        .groundedStationary = true,
        .keyTurning = false,
        .hasSpineLow = false,
    });
    CHECK(out.shuffleDirection == 1);
    CHECK(out.spineLowYawRad == 0.0f);
    CHECK(out.headYawRad == 0.0f);

    // 7. Head-only mounts without SpineLow (e.g. RidingHorse, RidingDireWolf, RidingKodo,
    //    RidingElekk, grounded Gryphon): RMB turns <= 60 deg keep feet planted with zero
    //    shuffle and counter-rotate Head by -1.0 * lag; > 60 deg clamps and shuffles;
    //    key turns lead with Head and keep shuffling until the body finishes catching up.
    {
        StandingTurnState horse{};
        auto hOut = stepStandingTurn(horse, {
            .logicalDeltaDeg = 40.0f,
            .dt = dt,
            .groundedStationary = true,
            .keyTurning = false,
            .hasSpineLow = false,
            .hasHead = true,
        });
        CHECK(hOut.shuffleDirection == 0);
        CHECK(hOut.state.footLagDeg == Catch::Approx(-40.0f));
        CHECK(hOut.spineLowYawRad == 0.0f);
        CHECK(hOut.headYawRad == Catch::Approx(40.0f * kDegToRad));

        // Pushing past 60 deg pulls the body at -60 deg and shuffles left.
        hOut = stepStandingTurn(hOut.state, {
            .logicalDeltaDeg = 35.0f,
            .dt = dt,
            .groundedStationary = true,
            .keyTurning = false,
            .hasSpineLow = false,
            .hasHead = true,
        });
        CHECK(hOut.shuffleDirection == 1);
        CHECK(hOut.state.footLagDeg == Catch::Approx(-60.0f));
        CHECK(hOut.headYawRad == Catch::Approx(60.0f * kDegToRad));

        // Keyboard turn (A) on head-only mount leads with Head and shuffles through catch-up.
        StandingTurnState horseKey{};
        for (int i = 0; i < 30; ++i) {
            hOut = stepStandingTurn(horseKey, {
                .logicalDeltaDeg = 180.0f * dt,
                .dt = dt,
                .groundedStationary = true,
                .keyTurning = true,
                .hasSpineLow = false,
                .hasHead = true,
            });
            horseKey = hOut.state;
        }
        CHECK(hOut.shuffleDirection == 1);
        CHECK(hOut.state.footLagDeg < -30.0f);
        CHECK(hOut.headYawRad > 0.5f);
        CHECK(hOut.state.aligningToFacing);

        bool sawHorseCatchup = false;
        for (int i = 0; i < 120; ++i) {
            hOut = stepStandingTurn(horseKey, {
                .logicalDeltaDeg = 0.0f,
                .dt = dt,
                .groundedStationary = true,
                .keyTurning = false,
                .hasSpineLow = false,
                .hasHead = true,
            });
            horseKey = hOut.state;
            if (hOut.shuffleDirection == 1) sawHorseCatchup = true;
        }
        CHECK(sawHorseCatchup);
        CHECK(horseKey.footLagDeg == 0.0f);
    }
}

TEST_CASE("LocomotionFSM: speed-driven ground gait selection across 0.5x..10x and Walk/Run modes", "[locomotion][speed]") {
    auto caps = makeLocoCaps();
    constexpr float kWalkStride = 2.5f;
    constexpr float kRunStride = 250.0f / 36.0f;

    auto evalGround = [&](bool runMode, float speed, bool sprintAura = false, bool backward = false) {
        LocomotionFSM fsm;
        auto in = idle();
        in.moving = true;
        in.movingForward = !backward;
        in.movingBackward = backward;
        in.sprinting = runMode && !backward;
        in.sprintAura = sprintAura;
        in.locomotionSpeed = speed;
        in.walkStride = kWalkStride;
        in.runStride = kRunStride;
        return fsm.resolve(in, caps).animId;
    };

    // Run mode across 0.5x..10.0x (base run = 7.0 yd/s)
    CHECK(evalGround(true, 3.50f)  == anim::WALK);   // 0.50x slowed (< 5.00 yd/s)
    CHECK(evalGround(true, 4.90f)  == anim::WALK);   // 0.70x slowed (< 5.00 yd/s)
    CHECK(evalGround(true, 5.04f)  == anim::RUN);    // 0.72x (>= 5.00 yd/s)
    CHECK(evalGround(true, 7.00f)  == anim::RUN);    // 1.00x normal run
    CHECK(evalGround(true, 9.80f)  == anim::RUN);    // 1.40x Aspect/Travel speed
    CHECK(evalGround(true, 10.85f) == anim::RUN);    // 1.55x below Sprint threshold (~10.97 yd/s)
    CHECK(evalGround(true, 11.20f) == anim::SPRINT); // 1.60x above Sprint threshold
    CHECK(evalGround(true, 11.90f) == anim::SPRINT); // 1.70x Rogue Sprint / .modify speed 1.7
    CHECK(evalGround(true, 10.50f, true) == anim::SPRINT); // 1.50x Sprint Rank 1 with sprintAura
    CHECK(evalGround(true, 14.00f) == anim::SPRINT); // 2.00x
    CHECK(evalGround(true, 21.00f) == anim::SPRINT); // 3.00x
    CHECK(evalGround(true, 35.00f) == anim::SPRINT); // 5.00x (.modify speed 5)
    CHECK(evalGround(true, 70.00f) == anim::SPRINT); // 10.0x (.modify speed 10)

    // Walk mode (KP_Divide toggle, base walk = 2.5 yd/s): stays WALK until Sprint threshold
    CHECK(evalGround(false, 1.25f)  == anim::WALK);   // 0.5x walk
    CHECK(evalGround(false, 2.50f)  == anim::WALK);   // 1.0x walk
    CHECK(evalGround(false, 5.00f)  == anim::WALK);   // 2.0x walk
    CHECK(evalGround(false, 7.50f)  == anim::WALK);   // 3.0x walk
    CHECK(evalGround(false, 10.50f) == anim::WALK);   // 4.2x walk (< 10.97 yd/s)
    CHECK(evalGround(false, 11.00f) == anim::SPRINT); // 4.4x walk promotes to Sprint (Native 2.4.3)
    CHECK(evalGround(false, 12.50f) == anim::SPRINT); // 5.0x walk promotes to Sprint

    // Backpedal never promotes to SPRINT even at 5x speed
    CHECK(evalGround(false, 22.50f, false, true) == anim::WALK_BACKWARDS);
}

TEST_CASE("LocomotionFSM: unmounted flight resolves FLY_IDLE and FLY_FORWARD on flying models and SWIM_IDLE/SWIM on humanoids", "[locomotion][flight]") {
    LocomotionFSM fsm;
    auto caps = makeLocoCaps();
    caps.hasFly = true;

    auto in = idle();
    in.flying = true;
    in.grounded = true; // CameraController suppresses fall damage with grounded=true while flying
    auto hoverOut = fsm.resolve(in, caps);
    REQUIRE(hoverOut.valid);
    CHECK(fsm.getState() == LocomotionFSM::State::FLY_IDLE);
    CHECK(hoverOut.animId == anim::FLY_IDLE);
    CHECK(hoverOut.loop);

    in.moving = true;
    in.movingForward = true;
    in.sprinting = true;
    auto flyOut = fsm.resolve(in, caps);
    REQUIRE(flyOut.valid);
    CHECK(fsm.getState() == LocomotionFSM::State::FLY);
    CHECK(flyOut.animId == anim::FLY_FORWARD);
    CHECK(flyOut.loop);

    // Touching down while moving resumes ground stride directly
    in.flying = false;
    auto landOut = fsm.resolve(in, caps);
    REQUIRE(landOut.valid);
    CHECK(fsm.getState() == LocomotionFSM::State::RUN);
    CHECK(landOut.animId == anim::RUN);

    // Humanoid model without Fly (135) (Gravity Lapse / .gm fly) treads air with SWIM_IDLE/SWIM
    LocomotionFSM humFsm;
    auto humCaps = makeLocoCaps();
    humCaps.hasFly = false;
    auto humIn = idle();
    humIn.flying = true;
    humIn.grounded = true;
    auto humIdle = humFsm.resolve(humIn, humCaps);
    REQUIRE(humIdle.valid);
    CHECK(humIdle.animId == anim::SWIM_IDLE);
    humIn.moving = true;
    humIn.movingForward = true;
    auto humMove = humFsm.resolve(humIn, humCaps);
    REQUIRE(humMove.valid);
    CHECK(humMove.animId == anim::SWIM);
}

TEST_CASE("LocomotionFSM: Wisp-like model lacking jump clips skips 1-frame JUMP_START and JUMP_END flashes", "[locomotion][wisp]") {
    LocomotionFSM fsm;
    AnimCapabilitySet wispCaps;
    wispCaps.resolvedWalk = anim::WALK;
    wispCaps.resolvedRun = anim::RUN;
    wispCaps.resolvedWalkBackwards = anim::WALK_BACKWARDS;
    wispCaps.resolvedSwimIdle = anim::SWIM_IDLE;
    wispCaps.resolvedSwim = anim::SWIM;
    wispCaps.resolvedSwimBackwards = anim::SWIM_BACKWARDS;
    // Wisp.m2 lacks JUMP_START (37), JUMP (38), JUMP_END (39), and SPRINT (143).
    wispCaps.resolvedJumpStart = 0;
    wispCaps.resolvedJump = 0;
    wispCaps.resolvedJumpEnd = 0;
    wispCaps.hasSprint = false;

    auto in = idle();
    in.moving = true;
    in.movingForward = true;
    in.sprinting = true;
    in.locomotionSpeed = 10.5f; // Night Elf Wisp Spirit (+50% run speed)
    in.walkStride = 2.5f;
    in.runStride = 6.9444f;
    auto runOut = fsm.resolve(in, wispCaps);
    REQUIRE(runOut.valid);
    CHECK(runOut.animId == anim::RUN);

    // Jumping on a model without JUMP_START goes straight to JUMP_MID on frame 0
    in.grounded = false;
    in.jumping = true;
    auto jumpOut = fsm.resolve(in, wispCaps);
    REQUIRE(jumpOut.valid);
    CHECK(fsm.getState() == LocomotionFSM::State::JUMP_MID);
    CHECK(jumpOut.animId == anim::JUMP);
    CHECK(jumpOut.loop);

    // Stationary landing on a model without JUMP_END goes straight to IDLE on frame 0
    in.grounded = true;
    in.jumping = false;
    in.moving = false;
    in.movingForward = false;
    in.sprinting = false;
    auto landOut = fsm.resolve(in, wispCaps);
    REQUIRE(landOut.valid);
    CHECK(fsm.getState() == LocomotionFSM::State::IDLE);
    CHECK(landOut.animId == anim::STAND);
    CHECK(landOut.loop);
}

TEST_CASE("Wisp stand-in continuity and slope-drop airborne grace prevent animation resets", "[locomotion][wisp]") {
    // Switching between IDs that resolve to the same looping stand-in sequence
    // (e.g. Wisp.m2 Stand 0 <-> ShuffleLeft 11 <-> ShuffleRight 12 <-> Fall 38)
    // must preserve the running sequence clock instead of snapping back to t=0.
    CHECK(preservesPlayingSequenceOnStandIn(
        anim::STAND, anim::SHUFFLE_LEFT, 0, 0, false, false, true, false));
    CHECK(preservesPlayingSequenceOnStandIn(
        anim::SHUFFLE_LEFT, anim::SHUFFLE_RIGHT, 0, 0, false, false, true, false));
    CHECK(preservesPlayingSequenceOnStandIn(
        anim::JUMP, anim::STAND, 0, 0, false, false, true, false));
    CHECK(preservesPlayingSequenceOnStandIn(
        anim::RUN, anim::SPRINT, 4, 4, false, false, true, false));

    // Real sequence changes, reversed playback changes, one-shots, and frozen poses must not preserve.
    CHECK_FALSE(preservesPlayingSequenceOnStandIn(
        anim::STAND, anim::RUN, 0, 4, false, false, true, false));
    CHECK_FALSE(preservesPlayingSequenceOnStandIn(
        anim::WALK, anim::WALK_BACKWARDS, 2, 2, false, true, true, false));
    CHECK_FALSE(preservesPlayingSequenceOnStandIn(
        anim::STAND, anim::JUMP_START, 0, 0, false, false, false, false));
    CHECK_FALSE(preservesPlayingSequenceOnStandIn(
        anim::DEATH, anim::DEAD, 1, 1, false, false, true, true));

    // Brief non-jump slope drops (< 150 ms) stay grounded; explicit jumps and real falls do not.
    CHECK(effectiveAnimationGrounded(true, false, 0.0f));
    CHECK(effectiveAnimationGrounded(false, false, 0.05f));
    CHECK(effectiveAnimationGrounded(false, false, 0.14f));
    CHECK_FALSE(effectiveAnimationGrounded(false, false, 0.15f));
    CHECK_FALSE(effectiveAnimationGrounded(false, true, 0.0f));
    CHECK(effectiveAnimationGrounded(false, true, 0.50f, true));
}

TEST_CASE("Animation blend transition preserves pose across same-frame and mid-blend reversals", "[locomotion][blend]") {
    using wowee::rendering::AnimationBlendTransitionInput;
    using wowee::rendering::resolveAnimationBlendTransition;

    // 1. Same-frame round-trip: Channel (124) -> Stand (0) -> Channel (124)
    // before update() advances blendElapsed (e.g. MSG_CHANNEL_UPDATE 0 followed
    // immediately by MSG_CHANNEL_START in the same packet burst).
    {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = 0;  // unrendered Stand
        in.previousAnimId = anim::STAND;
        in.previousTime = 0.0f;
        in.previousLoop = true;
        in.previousBlendSequenceIndex = 42;  // ChannelCastDirected (124)
        in.previousBlendAnimId = anim::CHANNEL_CAST_DIRECTED;
        in.previousBlendTime = 512.0f;
        in.previousBlendDuration = 150.0f;
        in.previousBlendElapsed = 0.0f;
        in.previousBlendLoop = true;
        in.newSequenceIndex = 42;
        in.newAnimId = anim::CHANNEL_CAST_DIRECTED;
        in.newBlendDuration = 150.0f;
        in.newLoop = true;

        const auto out = resolveAnimationBlendTransition(in);
        CHECK(out.resumePreviousBlendPose);
        CHECK(out.blendSequenceIndex == -1);
    }

    // 2. Same-frame redirect: Run (5) -> Stand (0) -> Attack (16) before Stand
    // ever rendered keeps Run as the outgoing blend source.
    {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = 0;
        in.previousAnimId = anim::STAND;
        in.previousTime = 0.0f;
        in.previousLoop = true;
        in.previousBlendSequenceIndex = 5;
        in.previousBlendAnimId = anim::RUN;
        in.previousBlendTime = 240.0f;
        in.previousBlendDuration = 150.0f;
        in.previousBlendElapsed = 0.0f;
        in.previousBlendPlaybackRate = 1.25f;
        in.previousBlendLoop = true;
        in.newSequenceIndex = 16;
        in.newAnimId = anim::ATTACK_UNARMED;
        in.newBlendDuration = 150.0f;
        in.newLoop = false;

        const auto out = resolveAnimationBlendTransition(in);
        CHECK_FALSE(out.resumePreviousBlendPose);
        CHECK(out.blendSequenceIndex == 5);
        CHECK(out.blendAnimationTime == Catch::Approx(240.0f));
        CHECK(out.blendPlaybackRate == Catch::Approx(1.25f));
        CHECK(out.blendElapsed == Catch::Approx(0.0f));
    }

    // 3. Mid-blend reversal: Channel (124) -> Stand (0) advanced 15 ms of 150 ms
    // (10% toward Stand), then reversed back to Channel (124) continues from 90%
    // elapsed so outgoing Stand weight is 10%, not 100%.
    {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = 0;
        in.previousAnimId = anim::STAND;
        in.previousTime = 15.0f;
        in.previousLoop = true;
        in.previousBlendSequenceIndex = 42;
        in.previousBlendAnimId = anim::CHANNEL_CAST_DIRECTED;
        in.previousBlendTime = 600.0f;
        in.previousBlendDuration = 150.0f;
        in.previousBlendElapsed = 15.0f;
        in.previousBlendLoop = true;
        in.newSequenceIndex = 42;
        in.newAnimId = anim::CHANNEL_CAST_DIRECTED;
        in.newBlendDuration = 150.0f;
        in.newLoop = true;

        const auto out = resolveAnimationBlendTransition(in);
        CHECK(out.resumePreviousBlendPose);
        CHECK(out.blendSequenceIndex == 0);
        CHECK(out.blendAnimationTime == Catch::Approx(15.0f));
        CHECK(out.blendElapsed == Catch::Approx(135.0f));
    }

    // 4. Normal transition when no active blend is in flight.
    {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = 0;
        in.previousAnimId = anim::STAND;
        in.previousTime = 300.0f;
        in.previousLoop = true;
        in.newSequenceIndex = 42;
        in.newAnimId = anim::CHANNEL_CAST_DIRECTED;
        in.newBlendDuration = 150.0f;
        in.newLoop = true;

        const auto out = resolveAnimationBlendTransition(in);
        CHECK_FALSE(out.resumePreviousBlendPose);
        CHECK(out.blendSequenceIndex == 0);
        CHECK(out.blendAnimationTime == Catch::Approx(300.0f));
        CHECK(out.blendElapsed == Catch::Approx(0.0f));
    }
}

TEST_CASE("SpellVisualKit one-shot preserves hovering or combat idle return animation", "[locomotion][oneshot]") {
    using wowee::rendering::resolveOneShotResumeAnimation;

    // Looping hover (Illidan hovering in HOVER 193 before PlaySpellVisual 7668 anim 172)
    // resumes HOVER 193 rather than dropping to STAND 0 on the ground.
    CHECK(resolveOneShotResumeAnimation(true, false, anim::HOVER, 0) == anim::HOVER);
    CHECK(resolveOneShotResumeAnimation(true, false, anim::READY_1H, 0) == anim::READY_1H);
    CHECK(resolveOneShotResumeAnimation(true, false, anim::STAND, 0) == anim::STAND);

    // Chained one-shot preserves the active one-shot's scheduled return animation.
    CHECK(resolveOneShotResumeAnimation(false, false, anim::DRUID_CAT_RAKE, anim::HOVER) == anim::HOVER);

    // Frozen pose returns 0 (STAND).
    CHECK(resolveOneShotResumeAnimation(false, true, anim::DEAD, anim::HOVER) == 0);
}

// Herb gathering on a Blood Elf Male (BloodElfMale.m2: Loot 50 is sequence
// 133, 500 ms, blend 150 ms; no 188/189 sequences). FSM order from
// _experiments/20261127T230712Z.herb_kneel_standup_anim/wowee_client_snapshot.log:
// Loot -> LootHold (loop) -> LootUp (released at clock 272.241 ms of the
// looping hold) -> Stand (LootUp clock at 500 ms).
TEST_CASE("Loot alias cross-fades start from the pose that was shown", "[locomotion][blend][loot]") {
    using wowee::rendering::AnimationBlendTransitionInput;
    using wowee::rendering::advanceBlendSourceTime;
    using wowee::rendering::animationSampleRate;
    using wowee::rendering::animationSampleTime;
    using wowee::rendering::resolveAnimationBlendTransition;
    constexpr int kLootSeq = 133;
    constexpr int kStandSeq = 50;
    constexpr float kLootMs = 500.0f;

    // Shown time per animation playing sequence 50.
    CHECK(animationSampleTime(anim::LOOT, anim::LOOT, kLootMs, 250.0f, false) == Catch::Approx(250.0f));
    CHECK(animationSampleTime(anim::LOOT_HOLD, anim::LOOT, kLootMs, 272.241f, false) == Catch::Approx(kLootMs));
    CHECK(animationSampleTime(anim::LOOT_UP, anim::LOOT, kLootMs, 0.0f, false) == Catch::Approx(kLootMs));
    CHECK(animationSampleTime(anim::LOOT_UP, anim::LOOT, kLootMs, kLootMs, false) == Catch::Approx(0.0f));
    // Native sequences 188/189 play as authored.
    CHECK(animationSampleTime(anim::LOOT_UP, anim::LOOT_UP, kLootMs, 100.0f, false) == Catch::Approx(100.0f));
    // A backwards stand-in (Walkbackwards -> Walk, 1000 ms) mirrors its clock.
    CHECK(animationSampleTime(anim::WALK_BACKWARDS, anim::WALK, 1000.0f, 300.0f, true) == Catch::Approx(700.0f));

    CHECK(animationSampleRate(anim::LOOT_HOLD, anim::LOOT, false, 1.0f) == Catch::Approx(0.0f));
    CHECK(animationSampleRate(anim::LOOT_UP, anim::LOOT, false, 1.0f) == Catch::Approx(-1.0f));
    CHECK(animationSampleRate(anim::LOOT, anim::LOOT, false, 1.0f) == Catch::Approx(1.0f));
    CHECK(animationSampleRate(anim::WALK_BACKWARDS, anim::WALK, true, 1.25f) == Catch::Approx(-1.25f));

    // LootHold -> LootUp: the outgoing pose is fully knelt and stays there,
    // whatever the looping hold's clock read (was sequence 50 at 272 ms,
    // half risen, drifting with the clock).
    {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = kLootSeq;
        in.previousAnimId = anim::LOOT_HOLD;
        in.previousTime = animationSampleTime(anim::LOOT_HOLD, anim::LOOT, kLootMs, 272.241f, false);
        in.previousPlaybackRate = animationSampleRate(anim::LOOT_HOLD, anim::LOOT, false, 1.0f);
        in.previousLoop = true;
        in.newSequenceIndex = kLootSeq;
        in.newAnimId = anim::LOOT_UP;
        in.newBlendDuration = 150.0f;
        in.newLoop = false;
        const auto out = resolveAnimationBlendTransition(in);
        REQUIRE(out.blendSequenceIndex == kLootSeq);
        CHECK(out.blendAnimationTime == Catch::Approx(kLootMs));
        float t = out.blendAnimationTime;
        for (int frame = 0; frame < 9; ++frame)
            t = advanceBlendSourceTime(t, out.blendPlaybackRate, 16.7f, kLootMs, out.blendAnimationLoop);
        CHECK(t == Catch::Approx(kLootMs));
    }

    // LootUp finished -> Stand: the outgoing pose is upright (sequence 50 at
    // 0 ms). From the clock (500 ms) it was fully knelt, and Stand's blend
    // knelt the character a second time after it had stood up.
    {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = kLootSeq;
        in.previousAnimId = anim::LOOT_UP;
        in.previousTime = animationSampleTime(anim::LOOT_UP, anim::LOOT, kLootMs, kLootMs, false);
        in.previousPlaybackRate = animationSampleRate(anim::LOOT_UP, anim::LOOT, false, 1.0f);
        in.previousLoop = false;
        in.newSequenceIndex = kStandSeq;
        in.newAnimId = anim::STAND;
        in.newBlendDuration = 150.0f;
        in.newLoop = true;
        const auto out = resolveAnimationBlendTransition(in);
        REQUIRE(out.blendSequenceIndex == kLootSeq);
        CHECK(out.blendAnimationTime == Catch::Approx(0.0f));
        CHECK_FALSE(out.blendAnimationLoop);
        // Running further backwards stays on the upright first frame.
        const float t = advanceBlendSourceTime(out.blendAnimationTime, out.blendPlaybackRate, 100.0f,
                                               kLootMs, out.blendAnimationLoop);
        CHECK(t == Catch::Approx(0.0f));
    }

    // LootUp interrupted halfway (clock 200 ms, shown 300 ms) by a run: the
    // source keeps rising while it fades out.
    {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = kLootSeq;
        in.previousAnimId = anim::LOOT_UP;
        in.previousTime = animationSampleTime(anim::LOOT_UP, anim::LOOT, kLootMs, 200.0f, false);
        in.previousPlaybackRate = animationSampleRate(anim::LOOT_UP, anim::LOOT, false, 1.0f);
        in.previousLoop = false;
        in.newSequenceIndex = 53;
        in.newAnimId = anim::RUN;
        in.newBlendDuration = 150.0f;
        in.newLoop = true;
        const auto out = resolveAnimationBlendTransition(in);
        CHECK(out.blendAnimationTime == Catch::Approx(300.0f));
        CHECK(advanceBlendSourceTime(out.blendAnimationTime, out.blendPlaybackRate, 50.0f, kLootMs,
                                     out.blendAnimationLoop) == Catch::Approx(250.0f));
    }
}

TEST_CASE("Blend source time wraps a loop and holds a one-shot in either direction", "[locomotion][blend]") {
    using wowee::rendering::advanceBlendSourceTime;
    CHECK(advanceBlendSourceTime(900.0f, 1.0f, 200.0f, 1000.0f, true) == Catch::Approx(100.0f));
    CHECK(advanceBlendSourceTime(100.0f, -1.0f, 200.0f, 1000.0f, true) == Catch::Approx(900.0f));
    CHECK(advanceBlendSourceTime(900.0f, 1.0f, 200.0f, 1000.0f, false) == Catch::Approx(1000.0f));
    CHECK(advanceBlendSourceTime(100.0f, -1.0f, 200.0f, 1000.0f, false) == Catch::Approx(0.0f));
    CHECK(advanceBlendSourceTime(400.0f, 0.0f, 200.0f, 1000.0f, true) == Catch::Approx(400.0f));
}

TEST_CASE("Mount seat transitions snap without crossfade blend", "[locomotion][blend][mount]") {
    using wowee::rendering::AnimationBlendTransitionInput;
    using wowee::rendering::resolveAnimationBlendTransition;
    namespace anim = wowee::rendering::anim;

    // Entering MOUNT (91) from mount cast (USE_STANDING_LOOP 123 or SPELL_CAST_OMNI 54) snaps immediately.
    for (uint32_t prevAnim : {anim::USE_STANDING_LOOP, anim::SPELL_CAST_OMNI, anim::STAND}) {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = 12;
        in.previousAnimId = prevAnim;
        in.previousTime = 250.0f;
        in.previousLoop = (prevAnim != anim::SPELL_CAST_OMNI);
        in.newSequenceIndex = 91;
        in.newAnimId = anim::MOUNT;
        in.newBlendDuration = 150.0f;
        in.newLoop = true;
        const auto out = resolveAnimationBlendTransition(in);
        CHECK(out.blendSequenceIndex == -1);
        CHECK(out.blendDuration == 0.0f);
    }

    // Leaving MOUNT (91) on dismount to STAND (0) or RUN (5) snaps immediately.
    for (uint32_t nextAnim : {anim::STAND, anim::RUN, anim::FALL}) {
        AnimationBlendTransitionInput in;
        in.previousSequenceIndex = 91;
        in.previousAnimId = anim::MOUNT;
        in.previousTime = 400.0f;
        in.previousLoop = true;
        in.newSequenceIndex = 0;
        in.newAnimId = nextAnim;
        in.newBlendDuration = 150.0f;
        in.newLoop = true;
        const auto out = resolveAnimationBlendTransition(in);
        CHECK(out.blendSequenceIndex == -1);
        CHECK(out.blendDuration == 0.0f);
    }
}
