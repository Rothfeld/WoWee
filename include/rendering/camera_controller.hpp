#pragma once

#include "rendering/camera.hpp"
#include "rendering/camera_shake.hpp"
#include "rendering/animation/ground_direction.hpp"
#include "core/input.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <functional>
#include <optional>
#include <utility>

namespace wowee {
namespace rendering {

class TerrainManager;
class WMORenderer;
class M2Renderer;
class WaterRenderer;

class CameraController {
public:
    CameraController(Camera* camera);

    void update(float deltaTime);
    void processMouseMotion(const SDL_MouseMotionEvent& event);
    void processMouseButton(const SDL_MouseButtonEvent& event);
    void releaseMouseCapture();

    void setMovementSpeed(float speed) { movementSpeed = speed; }
    /// cameraYawMoveSpeed and cameraPitchMoveSpeed. Build 8606 turns the view
    /// by speed/800 degrees of yaw and speed/600 of pitch per pixel of mouse
    /// movement, whatever the window size (1280x720 and 800x600 measured
    /// equal); mouseSpeed does not enter. SetCVar has already refused what the
    /// original refuses.
    void setYawMoveSpeed(float speed) { yawMoveSpeed_ = speed; }
    void setPitchMoveSpeed(float speed) { pitchMoveSpeed_ = speed; }
    [[nodiscard]] float yawDegreesPerPixel() const { return yawMoveSpeed_ / kYawMoveSpeedPerDegree; }
    [[nodiscard]] float pitchDegreesPerPixel() const { return pitchMoveSpeed_ / kPitchMoveSpeedPerDegree; }
    /// GetCVar's answers with nothing set, and the range SetCVar accepts for
    /// both (0.0999 and 360.001 are refused, 0.1 and 360 kept).
    static constexpr float kDefaultYawMoveSpeed = 180.0f;
    static constexpr float kDefaultPitchMoveSpeed = 90.0f;
    static constexpr double kMoveSpeedMin = 0.1;  // double: "0.1" parses to it exactly
    static constexpr double kMoveSpeedMax = 360.0;
    void setInvertMouse(bool invert) { invertMouse = invert; }
    [[nodiscard]] bool isInvertMouse() const { return invertMouse; }
    /// How far back the camera may be pulled: the original client's
    /// cameraDistanceMax times cameraDistanceMaxFactor, never past
    /// kDistanceCeiling. Defaults are what GetCVar answers on build 8606 with
    /// neither CVar set: 15 and 1. Lowering either does not pull the camera
    /// in; the next zoom does, which is when the original applies it too.
    /// Evidence: _experiments/20261117T202346.492175Z.camera_max_distance.
    void setDistanceMax(float yards) {
        assert(yards >= 0.0f && yards <= kDistanceCeiling);
        distanceMax_ = yards;
    }
    /// SetView/SaveView/ResetView/NextView/PrevView (build 8606): five
    /// views of distance and pitch, keeping the current horizontal camera yaw.
    /// Defaults measured on 2.4.3: 1 first person (0 yd, 0 deg), 2 5.55/-10,
    /// 3 5.55/-20, 4 13.88/-30, 5 13.88/-10. NextView/PrevView step without
    /// wrapping; ResetView of the current view applies it at once.
    void setView(int view);
    void saveView(int view);
    void resetView(int view);
    void nextView() { setView(std::min(currentView_ + 1, kViewCount)); }
    void prevView() { setView(std::max(currentView_ - 1, 1)); }
    /// Scripted camera motion from MoveView{Right,Left,Up,Down,In,Out}{Start,Stop}
    /// and FlipCameraYaw(degrees).
    void applyScriptedViewMotion(const std::string& op, float value);
    [[nodiscard]] int currentView() const { return currentView_; }
    /// Saved views 2-5 persist as native's Config.wtf CVars cameraDistanceA-D,
    /// cameraPitchA-D (positive = looking down) and cameraYawA-D. Told on every
    /// SaveView/ResetView; a stored view is put back with loadSavedView.
    void setViewSavedCallback(std::function<void(int view, float distance, float pitch)> cb) {
        viewSavedCallback_ = std::move(cb);
    }
    void loadSavedView(int view, float distance, float pitch) {
        assert(view >= 2 && view <= kViewCount);
        views_[view] = {distance, pitch};
    }
    void setDistanceMaxFactor(float factor) {
        assert(factor >= 0.0f);
        distanceMaxFactor_ = factor;
    }
    [[nodiscard]] float maxZoomDistance() const {
        return std::min(distanceMax_ * distanceMaxFactor_, kDistanceCeiling);
    }
    /// cameraDistanceMoveSpeed: yards a second a zoom travels (default 8.33).
    void setDistanceMoveSpeed(float yardsPerSecond) {
        assert(yardsPerSecond > 0.0f);
        distanceMoveSpeed_ = yardsPerSecond;
    }
    /// Zoom distance before collision: where the wheel has taken the camera.
    [[nodiscard]] float zoomDistance() const { return currentDistance; }
    /// The geometry limit after collision recovery; see kCollisionEaseSeconds.
    /// obstruction is where geometry stops the camera this frame, or nullopt.
    float easedCollisionLimit(std::optional<float> obstruction, float deltaTime);
    /// The original's cameraDistanceMax accepts 0 to 50 and SetCVar leaves
    /// the old value for anything else; a product of the two CVars past 50
    /// (20 x 3, 30 x 2, 50 x 2) stopped the camera at 50 yards.
    static constexpr float kDistanceCeiling = 50.0f;
    /// Collision recovery. Geometry between pivot and camera pulls the camera
    /// in on the frame it appears; once it clears, the camera eases back to
    /// the zoom distance over this many seconds along half a cosine, whatever
    /// the distance to cover (1.28 and 5.28 yards both took 1.98 s in the
    /// Shattrath bank) and whatever cameraDistanceSmoothSpeed says.
    static constexpr float kCollisionEaseSeconds = 2.0f;
    void setEnabled(bool enabled) { this->enabled = enabled; }
    void setTerrainManager(TerrainManager* tm) { terrainManager = tm; }
    void setWMORenderer(WMORenderer* wmo) { wmoRenderer = wmo; }
    void setM2Renderer(M2Renderer* m2) { m2Renderer = m2; }
    void setWaterRenderer(WaterRenderer* wr) { waterRenderer = wr; }

    /// Holds the view still while something else owns the finger that is
    /// moving the mouse. The on-screen stick is that something: SDL reports the
    /// first finger as a held left button wherever it goes, and without this
    /// the camera spins every time the player walks.
    void setRotationSuppressed(bool suppressed) { rotationSuppressed_ = suppressed; }

    /// Turns the view by a drag this controller never saw as a mouse.
    ///
    /// SDL reports only the first finger as a mouse, so with a thumb on the
    /// movement stick a second finger dragging to look produces nothing at all.
    /// The touch controls read that finger themselves and hand the movement
    /// here, in the same pixels and through the same look speeds and limits a
    /// mouse drag goes through.
    void applyLookDelta(float dxPixels, float dyPixels);
    /// Turns the view by angles rather than pixels: a controller stick, whose
    /// rate is its own setting in degrees a second.
    void applyLookDegrees(float yawDegrees, float pitchDegrees);

    /// While a finger is steering, the character faces where the view does -
    /// what holding the right mouse button means on a desktop.
    void setSteering(bool steering) { steering_ = steering; }

    void processMouseWheel(float delta);
    void setFollowTarget(glm::vec3* target);
    /// Camera pitch on the first entry into the world (build 8606 fresh View 2: -10 deg).
    static constexpr float kStartPitch = -10.0f;
    [[nodiscard]] bool hasEnteredWorld() const { return enteredWorld_; }
    void markEnteredWorld() { enteredWorld_ = true; }
    void setDefaultSpawn(const glm::vec3& position, float yawDeg, float pitchDeg);

    void reset();
    void resetAngles();
    void teleportTo(const glm::vec3& pos);
    void setOnlineMode(bool online) { onlineMode = online; }

    // Last known safe position (grounded, not falling)
    [[nodiscard]] bool hasLastSafePosition() const { return hasLastSafe_; }
    [[nodiscard]] const glm::vec3& getLastSafePosition() const { return lastSafePos_; }
    [[nodiscard]] float getContinuousFallTime() const { return continuousFallTime_; }

    // Auto-unstuck callback (triggered when falling too long)
    using AutoUnstuckCallback = std::function<void()>;
    void setAutoUnstuckCallback(AutoUnstuckCallback cb) { autoUnstuckCallback_ = std::move(cb); }
    void startIntroPan(float durationSec = 2.8f, float orbitDegrees = 140.0f);
    [[nodiscard]] bool isIntroActive() const { return introActive; }
    [[nodiscard]] bool isIdleOrbit() const { return idleOrbit_; }
    void setIdleOrbitEnabled(bool enabled) {
        idleOrbitEnabled_ = enabled;
        if (!enabled && idleOrbit_) {
            introActive = false;
            idleOrbit_ = false;
            idleTimer_ = 0.0f;
        }
    }
    [[nodiscard]] bool isIdleOrbitEnabled() const { return idleOrbitEnabled_; }

    [[nodiscard]] float getMovementSpeed() const { return movementSpeed; }
    [[nodiscard]] float getGroundLocomotionSpeed() const { return groundLocomotionSpeed_; }
    [[nodiscard]] const glm::vec3& getDefaultPosition() const { return defaultPosition; }
    [[nodiscard]] bool isMoving() const;
    [[nodiscard]] float getYaw() const { return yaw; }
    /// The orbit set outright, without easing: a session replay puts the camera where its recording had it.
    void setOrbit(float yawDegrees, float pitchDegrees, float distance) {
        yaw = yawDegrees;
        pitch = pitchDegrees;
        userTargetDistance = distance;
        currentDistance = distance;
    }
    [[nodiscard]] float getPitch() const { return pitch; }
    [[nodiscard]] float getFacingYaw() const { return facingYaw; }
    [[nodiscard]] float getTravelYaw() const { return travelYaw_; }
    // The lower body turns onto getTravelYaw: strafing, not backing up, on the
    // ground by the held keys, in the air by the momentum the keys gave it.
    [[nodiscard]] bool legsFollowTravel() const { return legsFollowTravel_; }
    /// Target relative lower-body yaw offset in [-pi/2, +pi/2] radians (see groundDirection).
    [[nodiscard]] float getTargetLegYawOffsetRad() const { return targetLegYawOffsetRad_; }
    [[nodiscard]] bool isThirdPerson() const { return thirdPerson; }
    [[nodiscard]] bool isFirstPersonView() const { return thirdPerson && (userTargetDistance <= FIRST_PERSON_DISTANCE); }
    [[nodiscard]] bool shouldHidePlayer() const { return playerCameraOpacity_ <= 0.0f; }
    [[nodiscard]] bool isGrounded() const { return grounded; }
    [[nodiscard]] float getAirborneSeconds() const { return airborneSeconds_; }
    /// Seconds into the last frame's physics at which the character touched
    /// ground after being airborne, and where (render coordinates); empty
    /// when the frame had no touchdown.
    [[nodiscard]] std::optional<float> getTouchdownSeconds() const { return touchdownSeconds_; }
    [[nodiscard]] const glm::vec3& getTouchdownPosition() const { return touchdownPosition_; }
    [[nodiscard]] const glm::vec3& getAirborneHorizontalVelocity() const { return airborneHorizontalVelocity_; }
    [[nodiscard]] bool isJumping() const { return !grounded && verticalVelocity > 0.0f; }
    // A swimming character is not grounded and is not rising, but it is not
    // falling either - treating it as falling made leaving the water register as
    // a hard landing.
    [[nodiscard]] bool isFalling() const { return !grounded && !swimming && verticalVelocity <= 0.0f; }

    // Call every frame while riding a transport that forces Z to a locked value
    // externally (e.g. the Deeprun Tram, which has no real floor mid-tunnel).
    // Without this, gravity keeps integrating verticalVelocity every frame since
    // grounded never goes true on a moving M2 deck, even though the position
    // itself is being overwritten and looks static - the huge fall speed that
    // silently built up over the whole ride would then unleash all at once the
    // instant the external Z lock releases at disembark, clipping the player
    // through the floor.
    void suppressVerticalPhysics() { verticalVelocity = 0.0f; grounded = true; }
    [[nodiscard]] bool isJumpKeyPressed() const { return jumpBufferTimer > 0.0f; }
    [[nodiscard]] bool isSprinting() const;
    [[nodiscard]] bool isMovingForward() const { return moveForwardActive; }
    [[nodiscard]] bool isMovingBackward() const { return moveBackwardActive; }
    [[nodiscard]] bool isStrafingLeft() const { return strafeLeftActive; }
    [[nodiscard]] bool isStrafingRight() const { return strafeRightActive; }
    [[nodiscard]] bool isTurningLeft() const { return turningLeftActive; }
    [[nodiscard]] bool isTurningRight() const { return turningRightActive; }
    [[nodiscard]] bool isAutoRunning() const { return autoRunning; }
    [[nodiscard]] bool isRightMouseHeld() const { return rightMouseDown; }
    [[nodiscard]] bool wasViewDraggedOnLastRelease() const { return lastReleaseWasViewDrag_; }

    /// Whether the character takes the camera's yaw as its facing this frame.
    ///
    /// Build 8606 turns the character to the camera from its mouse-move
    /// handler, right after the move has turned the view (Wow.exe 0x534010
    /// rotates the camera, then 0x53ac60 sets the facing while the right
    /// button is held), and from the press that leaves both buttons held
    /// (0x533370, mouse-run). Pressing the right button alone does not turn
    /// the character: a right-click on a unit beside or behind the player
    /// leaves the facing the server judges melee and spells by where it was.
    /// `viewDragged` is the mouse having turned the view during this hold;
    /// `touchSteering` is a finger steering, the touch equivalent of a drag.
    [[nodiscard]] static bool cameraDrivesFacing(bool rightHeld, bool viewDragged,
                                                 bool mouseRun, bool touchSteering,
                                                 bool seatedInChair) {
        if (seatedInChair) return false;
        return (rightHeld && viewDragged) || mouseRun || touchSteering;
    }
    [[nodiscard]] bool isSitting() const { return sitting; }
    [[nodiscard]] bool isSwimming() const { return swimming; }
    // The network state can reset at login/teleport without a physics transition.
    void setReportedSwimming(bool reported) { wasSwimming = reported; }
    [[nodiscard]] bool isInsideWMO() const { return cachedInsideWMO; }
    [[nodiscard]] bool isInsideInteriorWMO() const { return cachedInsideInteriorWMO; }
    void setGrounded(bool g) { grounded = g; }
    void setSitting(bool s) { sitting = s; }
    /// What the server says the character is doing: standing, sitting, seated
    /// in a chair, asleep, kneeling. UnitStandStateType.
    ///
    /// Sitting in something is a position this client does not compute - the
    /// server put the character in the chair - so grounding stands down for it.
    ///
    /// Both flags, from the one number: 1-6 is sitting or asleep and 8 is
    /// kneeling, all of which movement cancels, and 2 and 4-6 are the seats a
    /// chair puts a character in.
    void applyServerStandState(uint8_t standState) {
        sitting = (standState >= 1 && standState <= 6) || standState == 8;
        seatedInChair_ = standState == 2 || (standState >= 4 && standState <= 6);
    }
    [[nodiscard]] bool isSeatedInChair() const { return seatedInChair_; }

    /// Look the character in the face, close in, for the barber shop.
    ///
    /// The barber's preview is the character themselves - the interface asks
    /// for no camera at all, because on the real client this is the client's
    /// job. Without it the camera stays where it was, behind the character or
    /// pointed at a wall, and cycling styles changes something nobody can see:
    /// reported, twice, as there being no preview.
    ///
    /// The player's own view is put back when the chair is left.
    void setBarberShopView(bool on) {
        if (on == barberView_) return;
        barberView_ = on;
        if (on) {
            savedBarberYaw_ = yaw;
            savedBarberPitch_ = pitch;
            savedBarberDistance_ = userTargetDistance;
            savedBarberPivot_ = pivotHeight_;
            // Round to the front: the camera yaw is the character's facing, so
            // half a turn from it is looking back at them.
            yaw = facingYaw + 180.0f;
            // Slightly above level, so the face is in view rather than the top
            // of the head, and close enough for hair to be worth choosing.
            pitch = 8.0f;
            userTargetDistance = 2.4f;
            pivotHeight_ = 1.7f;
        } else {
            yaw = savedBarberYaw_;
            pitch = savedBarberPitch_;
            userTargetDistance = savedBarberDistance_;
            pivotHeight_ = savedBarberPivot_;
        }
    }
    [[nodiscard]] bool isBarberShopView() const { return barberView_; }
    /// Ignore the slope limit, so any face can be walked straight up.
    ///
    /// For reaching a place to look at it, not for playing. Off by default and
    /// never saved: it is a thing you turn on for a minute.
    void setIgnoreSlopeLimit(bool ignore) { ignoreSlopeLimit_ = ignore; }
    [[nodiscard]] bool ignoresSlopeLimit() const { return ignoreSlopeLimit_; }
    [[nodiscard]] bool isOnTaxi() const { return externalFollow_; }
    [[nodiscard]] const glm::vec3* getFollowTarget() const { return followTarget; }
    glm::vec3* getFollowTargetMutable() { return followTarget; }

    // Movement callback for sending opcodes to server
    using MovementCallback = std::function<void(uint32_t opcode)>;
    void setMovementCallback(MovementCallback cb) { movementCallback = std::move(cb); }

    // Pre-intent and post-intent facing sync callbacks so movementInfo carries
    // this frame's authoritative heading before START_*/STOP_*/SET_FACING go out.
    using PreIntentFacingSyncCallback = std::function<void(float facingYawDeg)>;
    void setPreIntentFacingSyncCallback(PreIntentFacingSyncCallback cb) {
        preIntentFacingSyncCallback_ = std::move(cb);
    }
    using PostIntentFacingSyncCallback = std::function<void(float deltaTime)>;
    void setPostIntentFacingSyncCallback(PostIntentFacingSyncCallback cb) {
        postIntentFacingSyncCallback_ = std::move(cb);
    }

    // Callback invoked when the player stands up via local input (space/X/movement key
    // while server-sitting), so the caller can send CMSG_STAND_STATE_CHANGE(0).
    using StandUpCallback = std::function<void()>;
    void setStandUpCallback(StandUpCallback cb) { standUpCallback_ = std::move(cb); }

    // Callback invoked when the player sits down via local input (X key).
    using SitDownCallback = std::function<void()>;
    void setSitDownCallback(SitDownCallback cb) { sitDownCallback_ = std::move(cb); }

    // Callback invoked when auto-follow is cancelled by user movement input.
    using AutoFollowCancelCallback = std::function<void()>;
    void setAutoFollowCancelCallback(AutoFollowCancelCallback cb) { autoFollowCancelCallback_ = std::move(cb); }

    void setUseWoWSpeed(bool use) { useWoWSpeed = use; }
    void setRunSpeedOverride(float speed) { runSpeedOverride_ = speed; }
    void setWalkSpeedOverride(float speed) { walkSpeedOverride_ = speed; }
    void setSwimSpeedOverride(float speed) { swimSpeedOverride_ = speed; }
    void setSwimmingDepth(float depth) { assert(depth > 0.0f); swimSurfaceOffset_ = depth; }
    void setSwimBackSpeedOverride(float speed) { swimBackSpeedOverride_ = speed; }
    void setFlightSpeedOverride(float speed) { flightSpeedOverride_ = speed; }
    void setFlightBackSpeedOverride(float speed) { flightBackSpeedOverride_ = speed; }
    void setRunBackSpeedOverride(float speed) { runBackSpeedOverride_ = speed; }
    // Server turn rate in rad/s (SMSG_FORCE_TURN_RATE_CHANGE); 0 = use WOW_TURN_SPEED default
    void setTurnRateOverride(float rateRadS) { turnRateOverride_ = rateRadS; }
    void setMovementRooted(bool rooted) { movementRooted_ = rooted; }
    [[nodiscard]] bool isMovementRooted() const { return movementRooted_; }
    void setGravityDisabled(bool disabled) { gravityDisabled_ = disabled; }
    void setFeatherFallActive(bool active) { featherFallActive_ = active; }
    void setWaterWalkActive(bool active) { waterWalkActive_ = active; }
    /// Permission to fly - a flying mount where flight is allowed, or .gm fly.
    /// Not the same as being in the air: see isFlightAirborne.
    void setFlyingActive(bool active);
    [[nodiscard]] bool isFlyingActive() const { return flyingActive_; }
    /// In the air on it. Space takes off, and touching real ground without
    /// climbing lands - after which the mount runs, falls and jumps like any
    /// other until it takes off again. Flight physics, the flight animations
    /// and the FLYING movement flag all follow this rather than permission.
    [[nodiscard]] bool isFlightAirborne() const { return flyingActive_ && flightAirborne_; }
    /// Arrive airborne where flight is allowed: native, with .gm fly on,
    /// hangs at a .tele destination in mid-air even when it left from the
    /// ground. Touching ground there lands as usual.
    void arriveAirborneIfFlying() { flightAirborne_ = flyingActive_; }
    /// The pitch the player is flying at, in radians: the camera's while it
    /// steers, and held when it does not. What the mount tilts to and what
    /// the server is told.
    [[nodiscard]] float getFlightPitchRad() const { return glm::radians(flightPitchDeg_); }
    [[nodiscard]] float getSwimPitchRad() const { return glm::radians(swimPitchDeg_); }
    [[nodiscard]] bool isAscending() const { return wasAscending_; }
    [[nodiscard]] bool isDescending() const { return wasDescending_; }
    void setHoverActive(bool active) { hoverActive_ = active; }
    void setMounted(bool m) { mounted_ = m; }
    void setIntoxication(float amount) { intoxication_ = std::clamp(amount, 0.0f, 1.0f); }
    void setMountHeightOffset(float offset) { mountHeightOffset_ = offset; }
    void setExternalFollow(bool enabled) { externalFollow_ = enabled; }
    [[nodiscard]] bool isExternalFollow() const { return externalFollow_; }
    /// Where the orbit camera looks from instead of the followed character:
    /// the unit named by PLAYER_FARSIGHT (a possessed unit), or nothing.
    void setViewTarget(std::optional<glm::vec3> target) { viewTarget_ = target; }
    void setExternalMoving(bool moving) { externalMoving_ = moving; }
    /// The server holds or propels the character (SMSG_CLIENT_CONTROL_UPDATE
    /// allowMove=0: confuse, fear, charm; or an authoritative SMSG_MONSTER_MOVE
    /// spline such as Charge / Intercept). Keys and mouse steering no longer
    /// move or turn it; its position and facing are placed from the server's
    /// spline each frame. moving/run/speed describe that spline for locomotion.
    void setServerControlled(bool controlled, bool moving, bool run, float speed = 0.0f) {
        if (controlled && !serverControlled_) {
            // The server takes the body: a flight of its own (jump, fall,
            // knockback) ends here, and no landing is owed for it.
            knockbackActive_ = false;
            preserveAirborneMomentum_ = false;
            jumpReported_ = false;
        }
        serverControlled_ = controlled;
        serverDrivenMoving_ = controlled && moving;
        serverDrivenRun_ = controlled && moving && run;
        serverDrivenSpeed_ = (controlled && moving) ? speed : 0.0f;
    }
    [[nodiscard]] bool isServerControlled() const { return serverControlled_; }
    void setFacingYaw(float newFacing);  // For taxi/scripted/teleport facing updates
    void addCameraYaw(float deltaDeg) { yaw += deltaDeg; }
    /// Rotate both camera orbit yaw and character facing yaw in lockstep with a
    /// turning transport (build 8606 stores passenger camera & facing yaw in
    /// transport-local coordinates while MOVEFLAG_ONTRANSPORT is active).
    void applyTransportYawDelta(float deltaYawDeg);
    /// Atomically set camera yaw and character facing yaw (e.g. when restoring
    /// transport-local facing + LMB camera orbit across SMSG_NEW_WORLD).
    void setCameraAndFacingYaw(float cameraYawDeg, float characterFacingYawDeg);
    void clearMovementInputs();
    void suppressMovementFor(float seconds) { movementSuppressTimer_ = seconds; }
    void suspendGravityFor(float seconds) {
        if (seconds <= 0.0f) {
            gravitySuspendTimer_ = 0.0f;
        } else {
            gravitySuspendTimer_ = std::max(gravitySuspendTimer_, seconds);
        }
    }

    /// Where the server says the player is, on entering a world.
    ///
    /// Nothing under them has streamed in yet, so for a moment the heightfield
    /// is the only floor there is - and over a WMO that runs underground it
    /// lies well above where they actually stand. Logging out in the Undercity
    /// entrance tunnel and back in put the player on its roof. Until the
    /// buildings arrive, no floor far above the position the server gave is
    /// their floor.
    void setEntryFloorAnchor(float renderZ, float seconds) {
        entryFloorAnchorZ_ = renderZ;
        entryFloorAnchorTimer_ = seconds;
    }

    // Auto-follow: walk toward a target position each frame (WoW /follow).
    // The caller updates *targetPos every frame with the followed entity's render position.
    // Uses stop/resume distance hysteresis; cancels on manual WASD input.
    void setAutoFollow(const glm::vec3* targetPos) {
        autoRunning = false;
        autoFollowTarget_ = targetPos;
        autoFollowMoving_ = false;
    }
    void cancelAutoFollow() {
        autoFollowTarget_ = nullptr;
        autoFollowMoving_ = false;
        autoFollowTargetWalking_ = false;
    }
    void setAutoFollowTargetMotion(bool moving, bool walking) {
        autoFollowTargetWalking_ = moving && walking;
    }
    [[nodiscard]] bool isAutoFollowing() const { return autoFollowTarget_ != nullptr; }

    // Trigger mount jump (applies vertical velocity for physics hop)

    /// The server let go of a body it held (control given back, root
    /// lifted) and the body is falling from that instant. True where it
    /// stands on ground, the fall over at once; in the air its landing is
    /// reported when it comes (MSG_MOVE_FALL_LAND).
    bool releaseToFall() {
        if (grounded) return true;
        jumpReported_ = true;
        return false;
    }

    // Apply server-driven knockback impulse.
    // dir: render-space 2D direction unit vector (from vcos/vsin in packet)
    // hspeed: horizontal speed magnitude (units/s)
    // vspeed: raw packet vspeed field (server sends negative for upward launch)
    void applyKnockBack(float vcos, float vsin, float hspeed, float vspeed);

    // Trigger a camera shake effect (e.g. from SMSG_CAMERA_SHAKE).
    // magnitude: peak positional offset in world units
    // frequency: oscillation frequency in Hz
    // duration: shake duration in seconds
    void triggerShake(float magnitude, float frequency, float duration);

    /// Trigger an authored CameraShakes.dbc impulse with distance attenuation [0..1].
    void triggerDbcShake(const CameraShakeEntry& entry, float attenuation = 1.0f);

    /// How much of a shake to actually apply, 0 to 1.
    ///
    /// The client moves the view on its own for spell effects, for
    /// thunderstorms and for drunkenness, and had no control over any of it.
    /// Nothing in 2004 offered one; every game does now, because for some
    /// people it is the difference between playing and feeling ill. Zero stops
    /// it outright - triggerShake drops a magnitude of zero on the floor.
    ///
    /// It does not touch the weave a drunk character walks with. That is what
    /// being drunk does to the character rather than to the picture, and taking
    /// it away would be an advantage rather than a comfort.
    void setShakeScale(float scale) {
        shakeScale_ = scale < 0.0f ? 0.0f : (scale > 1.0f ? 1.0f : scale);
    }
    [[nodiscard]] float shakeScale() const { return shakeScale_; }

    // For first-person player hiding
    void setCharacterRenderer(class CharacterRenderer* cr, uint32_t playerId) {
        characterRenderer = cr;
        playerInstanceId = playerId;
    }

private:
    unsigned movementTraceWmoContacts_ = 0;
    unsigned movementTraceM2Contacts_ = 0;
    float playerCameraOpacity_ = 1.0f;
    Camera* camera;
    TerrainManager* terrainManager = nullptr;
    /// One frame's input and physics setup, handed to whichever camera mode is
    /// running.
    ///
    /// update() reads the keyboard, works out the speed and the axes, and then
    /// splits into two branches - the third-person camera that moves a character
    /// and the free-fly camera that moves itself. The branches were fifteen
    /// hundred lines and two hundred lines of one function, and this is what
    /// they both need from the part before the split.
    struct FrameInput {
        float physicsDeltaTime = 0.0f;
        float gravity = 0.0f;
        float jumpVel = 0.0f;
        float speed = 0.0f;
        glm::vec3 forward{0.0f};      ///< movement axes, flattened onto XY
        glm::vec3 right{0.0f};
        glm::vec3 forward3D{0.0f};    ///< the camera's own forward, with pitch
        glm::vec3 flightForward{0.0f};   ///< where W flies: the facing, at the flight pitch
        glm::vec3 swimForward{0.0f};     ///< character facing and retained swim pitch
        glm::vec3 movement{0.0f};     ///< the horizontal move this frame; the modes adjust it
        bool nowForward = false;
        bool nowBackward = false;
        bool nowStrafeLeft = false;
        bool nowStrafeRight = false;
        bool nowTurnLeft = false;
        bool nowTurnRight = false;
        bool nowJump = false;
        bool startedJump = false;    ///< successful physics takeoff this frame
        bool spaceHeld = false;       ///< held, not pressed: rising in water and in flight
        bool xDown = false;
        bool uiWantsKeyboard = false;
    };

    /// The camera that orbits a character and moves it: collision, grounding,
    /// swimming, zoom, and the pullback that keeps the camera out of walls.
    void updateThirdPersonCamera(float deltaTime, FrameInput& f);

    /// The camera that flies itself, used when nothing is being followed.
    void updateFreeFlyCamera(float deltaTime, FrameInput& f);

    /// Where the followed character wants to be this frame: the movement
    /// intent and the swept wall collision. The floor is not consulted yet.
    glm::vec3 moveFollowedCharacter(float deltaTime, FrameInput& f, glm::vec3& prevTargetPos);
    // On foot: move the body from `start` toward `target` among terrain, WMO
    // and doodad triangles; sets grounded, bodyPerched_ and the step base.
    glm::vec3 moveBodyOnFoot(const glm::vec3& start, const glm::vec3& target, float stepSeconds);
    // One part of that move, no longer than the body's radius.
    glm::vec3 moveBodyOnFootOnce(const glm::vec3& start, const glm::vec3& target, float stepSeconds, bool wholeMove);

    /// What the floor queries answer directly under the character: the floor
    /// that was chosen, and the three surfaces that were offered. The recovery
    /// probes need to know which existed at all, not just which one won.
    struct FloorSample {
        std::optional<float> floor;
        std::optional<float> terrain;
        std::optional<float> wmo;
        std::optional<float> m2;
    };

    /// Ask terrain, WMO and doodads where the floor is - two of them on other
    /// threads - or answer from the cache when the character has barely moved.
    FloorSample sampleFloorUnderFeet(const glm::vec3& targetPos, float stepUpBudget);

    /// Put the character on the floor and publish where it ended up - the
    /// expensive half, with the floor queries and the cache that skips them.
    void groundFollowedCharacter(float deltaTime, FrameInput& f, glm::vec3& targetPos,
                                 const glm::vec3& prevTargetPos);

    /// Where the camera sits relative to the character it follows: pivot, zoom,
    /// the pullback that keeps it out of walls, and the first-person threshold.
    void updateOrbitCamera(float deltaTime, FrameInput& f, const glm::vec3& targetPos);
    void advanceScriptedViewMotion(float deltaTime);
    [[nodiscard]] bool hasScriptedViewMotion() const { return scriptedView_.active(); }

    /// Move from `from` to `to` in small steps, letting the walls push back.
    ///
    /// A single long move tunnels through thin geometry, so it is broken into
    /// steps of 20cm inside a building and 35cm outside, capped at eight. An
    /// upward Z correction is kept - that is a ramp - and a downward one is
    /// dropped, because a wall must never pull the character into the floor.
    ///
    /// Written out three times, for walking, for swimming, and for the free-fly
    /// camera, with the step sizes and the cap repeated in each.
    /// `includeDoodads` adds M2 collision, which the free-fly camera does not use.
    glm::vec3 sweepAgainstWalls(const glm::vec3& from, const glm::vec3& to, bool includeDoodads);

    WMORenderer* wmoRenderer = nullptr;
    M2Renderer* m2Renderer = nullptr;
    WaterRenderer* waterRenderer = nullptr;
    CharacterRenderer* characterRenderer = nullptr;
    uint32_t playerInstanceId = 0;

    // Stored rotation (avoids lossy forward-vector round-trip)
    static constexpr int kViewCount = 5;
    struct SavedView { float distance; float pitch; };
    static constexpr SavedView kDefaultViews[kViewCount + 1] = {
        {0.0f, 0.0f}, {0.0f, 0.0f}, {5.55f, -10.0f}, {5.55f, -20.0f}, {13.88f, -30.0f}, {13.88f, -10.0f}};
    SavedView views_[kViewCount + 1] = {
        {0.0f, 0.0f}, {0.0f, 0.0f}, {5.55f, -10.0f}, {5.55f, -20.0f}, {13.88f, -30.0f}, {13.88f, -10.0f}};
    // Native cameraView is 1 (view 2) in a fresh session.
    int currentView_ = 2;
    // Orbit pitch held while the camera rests on the floor (see
    // updateOrbitCamera); the view pitch keeps turning.
    std::optional<float> floorContactPitch_;
    std::function<void(int view, float distance, float pitch)> viewSavedCallback_;
    float yaw = 180.0f;
    float pitch = -30.0f;
    float facingYaw = 180.0f;  // Character-facing yaw (can differ from camera yaw)
    float travelYaw_ = 180.0f; // Heading of actual movement vector (see getTravelYaw)
    // Build 8606 preserves the character-relative horizontal orbit angle
    // (yaw - facingYaw) across both same-map (MSG_MOVE_TELEPORT_ACK) and
    // cross-map (SMSG_NEW_WORLD) teleports.
    float spawnOrbitYawOffsetDeg_ = 0.0f;
    float teleportOrbitYawOffsetDeg_ = 0.0f;
    bool preserveOrbitYawOnNextFacing_ = false;
    bool legsFollowTravel_ = false;
    std::optional<GroundDirection> airborneLegDir_;
    float targetLegYawOffsetRad_ = 0.0f;

    // Movement settings
    float groundLocomotionSpeed_ = 0.0f;
    float movementSpeed = 50.0f;
    float sprintMultiplier = 3.0f;
    float slowMultiplier = 0.3f;

    // Mouse settings
    float yawMoveSpeed_ = kDefaultYawMoveSpeed;
    float pitchMoveSpeed_ = kDefaultPitchMoveSpeed;
    ScriptedViewMotion scriptedView_;
    static constexpr float kYawMoveSpeedPerDegree = 800.0f;
    static constexpr float kPitchMoveSpeedPerDegree = 600.0f;
    bool invertMouse = false;
    bool mouseButtonDown = false;
    glm::vec2 mouseCapturePosition_{0.0f};
    bool leftMouseDown = false;
    bool rightMouseDown = false;
    // Camera rotation only begins once the mouse moves past a small dead-zone while a
    // button is held. This keeps a click (to select an NPC) from nudging the view on
    // tiny hand jitter - which made NPCs appear to shift out from under the cursor.
    bool rotateArmed_ = false;
    bool lastReleaseWasViewDrag_ = false;
    /// Where the cursor has got to since the press, as a net offset.
    ///
    /// Summed signed rather than as |dx|+|dy| per event: the old measure was
    /// the length of the path the cursor took, so a trackpad click that
    /// jittered a few pixels and came back to where it started still read as
    /// a drag and swung the view. What decides a click elsewhere is the
    /// straight line from press to release, and this is now the same line.
    float dragOffsetX_ = 0.0f;
    float dragOffsetY_ = 0.0f;

    // Third-person orbit camera (WoW-style)
    bool thirdPerson = false;
    /// Where a new process starts: build 8606 entered the world 5.55 yards
    /// back at -10 degrees (kStartPitch, matching SetView(2)). Logging out and
    /// back in, and teleports, keep whatever the camera had, as they do here.
    static constexpr float kStartDistance = 5.55f;
    float userTargetDistance = kStartDistance;  // What the player wants (scroll wheel)
    float currentDistance = kStartDistance;     // Distance the zoom has reached
    float collisionDistance = kStartDistance;   // Max allowed by collision
    bool externalFollow_ = false;
    std::optional<glm::vec3> viewTarget_;
    // Build 8606 zooms continuously to 0 (0.48, 0.25, 0.14, 0.02, 0.00 yd).
    static constexpr float MIN_DISTANCE = 0.0f;
    // At or under this the camera sits at the eyes (first person).
    static constexpr float FIRST_PERSON_DISTANCE = 0.1f;
    // Native leaves 0.111 yd between the camera and the WMO surface its ray
    // hits, along the ray, at every angle (Shattrath Terrace wall,
    // incidence cos 0.6-0.97); WoWee kept 0.54.
    static constexpr float CAMERA_WALL_STANDOFF = 0.111f;
    float distanceMax_ = 15.0f;          // cameraDistanceMax default
    float distanceMaxFactor_ = 1.0f;     // cameraDistanceMaxFactor default
    float distanceMoveSpeed_ = 8.33f;    // cameraDistanceMoveSpeed default
    /// Yards of zoom still to travel; negative is in. CameraZoomIn(n) and
    /// CameraZoomOut(n) add n in their own direction and replace a zoom the
    /// other way: on the original, Out(2) then In(1) ends 1 yard in.
    float zoomPending_ = 0.0f;
    /// Spend zoomPending_ on userTargetDistance and move currentDistance
    /// toward it, both at distanceMoveSpeed_. A frame moves its whole step
    /// even past what was pending, as the original's does (CameraZoomIn(0.25)
    /// moved 0.43 yards at about 20 frames a second).
    void advanceZoom(float deltaTime);
    float collisionEaseFrom_ = 0.0f;
    float collisionEaseTime_ = kCollisionEaseSeconds;
    static constexpr float CAM_SMOOTH_SPEED_DEFAULT = 30.0f;
    float camSmoothSpeed_ = CAM_SMOOTH_SPEED_DEFAULT;  // User-configurable camera smoothing (higher = tighter)
    // When true the camera keeps its exponential lerp even while actively
    // dragging or keyboard-turning - the pre-snap "floaty follow" feel.
    // When false (default), rotation input moves the camera 1:1.
    bool smoothCameraFollow_ = false;
public:
    void setCameraSmoothSpeed(float speed) { camSmoothSpeed_ = std::clamp(speed, 5.0f, 100.0f); }
    [[nodiscard]] float getCameraSmoothSpeed() const { return camSmoothSpeed_; }
    void setSmoothCameraFollow(bool smooth) { smoothCameraFollow_ = smooth; }
    [[nodiscard]] bool isSmoothCameraFollow() const { return smoothCameraFollow_; }
    void setPivotHeight(float h) { pivotHeight_ = std::clamp(h, 0.0f, 3.0f); }
    [[nodiscard]] float getPivotHeight() const { return pivotHeight_; }

    /// Where the camera looks, on the character it is following.
    ///
    /// pivotHeight_ is a distance in metres, and a metre is a different part
    /// of a gnome than it is of a tauren: at a fixed 1.6 the camera orbited a
    /// point above a short character's head and zoomed into thin air.
    ///
    /// Scaling it by total height was not enough. Measured against the head
    /// bone afterwards, it put the pivot between 81% and 92% of the way up to
    /// the head for every race in the game - and at 126% for a gnome female
    /// and 132% for a gnome male, a quarter of a metre above the bone, on a
    /// character 1.3 tall. A gnome's head and hair are 40% of its height
    /// where everyone else's are 15%, so its box says nothing about where its
    /// face is. The setting is read as a proportion of the head bone it was
    /// chosen against and applied to the head bone of whoever is being
    /// followed. Height stays as the fallback, for a skeleton with no head
    /// bone in it.
    ///
    /// Static and given the setting, so the arithmetic can be checked against
    /// the measured models without standing a camera up.
    [[nodiscard]] static float pivotHeightFor(float setting, float characterHeight,
                                              float headBoneZ) {
        if (headBoneZ > 0.01f) {
            return std::clamp(headBoneZ * (setting / kPivotReferenceHeadZ), 0.2f, 3.0f);
        }
        if (characterHeight <= 0.01f) return setting;
        return std::clamp(characterHeight * (setting / kPivotReferenceHeight), 0.2f, 3.0f);
    }

    /// How far the pivot has to rise for the camera to clear the ground.
    ///
    /// The camera sits behind the character along the look direction, so on a
    /// slope it can end up inside the hill; raising the pivot raises it with
    /// it. All four arguments are in world Z except the direction, which is
    /// the vertical part of the unit vector from pivot to camera.
    ///
    /// Measured at the camera rather than at the pivot, and against a small
    /// clearance rather than a fixed height above the terrain. The rule was
    /// "keep the pivot two metres above the ground under the camera", which
    /// is an absolute height and therefore undoes any attempt to put the
    /// pivot on the character by exactly the amount that attempt moved it: on
    /// flat ground a gnome's 0.65 was lifted by 1.35 and a human's 1.60 by
    /// 0.40, and both ended up at 2.00 above the feet. It made no difference
    /// which character was being followed, which is what made three separate
    /// fixes to the pivot itself change nothing on screen.
    ///
    /// Static and given everything it uses, so the rule can be checked
    /// against a gnome on flat ground without standing a world up.
    [[nodiscard]] static float terrainPivotLift(float pivotZ, float camDirZ, float distance,
                                                float terrainZAtCamera) {
        constexpr float kMinCamClearance = 0.6f;
        constexpr float kMaxLift = 1.4f;
        const float camZ = pivotZ + camDirZ * distance;
        const float clearance = camZ - terrainZAtCamera;
        if (clearance >= kMinCamClearance) return 0.0f;
        return std::clamp(kMinCamClearance - clearance, 0.0f, kMaxLift);
    }

    /// The original's pivot over the feet, from the followed model's
    /// CreatureModelData CollisionHeight H: H - 0.167 on foot and
    /// H / 2 - 0.167 above the mount's seat. Build 8606, pair 22, Nagrand,
    /// camera 13.81 yd out at 9.1 degrees: human male 1.864 (H 2.031), blood
    /// elf male the same (same H, other model), human female 1.746, night elf
    /// male 2.271, draenei male 2.374, dwarf male 1.431; on a horse (seat
    /// 1.866) 2.715 / 2.656 / 2.918 / 2.970 / 2.503, on a gryphon (1.568) 0.298
    /// lower for every race. Within 0.01 for all of those. Gnome male 0.877
    /// and tauren female 1.958 fit on foot; tauren male (H 1.653, display
    /// 1.35) does not: 1.827 on foot, 3.004 on a horse; scaled races ride
    /// 0.12-0.48 higher than this. Evidence:
    /// _experiments/20261118T160000Z.player_scale (fit.py). The setting
    /// moves the pivot in proportion, the default being the original's.
    [[nodiscard]] static float nativePivotHeight(float setting, float collisionHeight, bool mounted) {
        const float body = mounted ? collisionHeight * 0.5f : collisionHeight;
        return std::max(0.2f, (body - kNativePivotDrop) * (setting / PIVOT_HEIGHT_DEFAULT));
    }
    /// CollisionHeight of the followed model (its current display), 0 when
    /// unknown; the head-bone rule then stands in.
    void setFollowedCollisionHeight(float height);

    /// Third-person pitch limits in degrees. Native 2.4.3 (build 8606, pair 13)
    /// allows tilting upward to +89.0 degrees while holding camera position at
    /// ground contact.
    static constexpr float kMinPitch = -88.0f;
    static constexpr float kMaxPitch = 89.0f;

    /// Vertical clearance kept above the terrain heightfield along the camera
    /// ray and at the final camera position: keeps the 0.5-yard near plane out
    /// of terrain triangles on flat ground and steep slopes (up to 45 deg)
    /// while letting the camera sit close to the ground as native 2.4.3 does.
    static constexpr float kTerrainCameraClearance = 0.22f;
    /// Half-width of the cross footprint sampled around the camera XY to catch
    /// ridges/banks without inflating height on smooth hillsides.
    static constexpr float kTerrainCameraFootprint = 0.15f;

    /// Ray-march a terrain heightfield along `pivot -> camDir` up to `maxDist`,
    /// returning the furthest distance that stays at least
    /// `kTerrainCameraClearance` above the surface. `sampleHeight(x, y)` returns
    /// `std::nullopt` for unloaded chunks or terrain holes.
    template <typename HeightFn>
    [[nodiscard]] static float raymarchTerrainLimit(const glm::vec3& pivot,
                                                    const glm::vec3& camDir,
                                                    float maxDist,
                                                    HeightFn&& sampleHeight) {
        if (maxDist <= MIN_DISTANCE) return maxDist;
        // Pivot below the heightfield (caves, WMO basements, underground tunnels):
        // the heightfield is overhead, not a floor under the camera.
        auto pivotH = sampleHeight(pivot.x, pivot.y);
        if (pivotH && pivot.z < *pivotH - 0.2f) return maxDist;

        const int steps = std::clamp(static_cast<int>(std::ceil(maxDist / 0.5f)), 4, 48);
        const float stepLen = maxDist / static_cast<float>(steps);
        float prevT = 0.0f;
        for (int i = 1; i <= steps; ++i) {
            const float t = stepLen * static_cast<float>(i);
            const glm::vec3 p = pivot + camDir * t;
            const auto h = sampleHeight(p.x, p.y);
            if (h && p.z < *h + kTerrainCameraClearance) {
                float lo = prevT;
                float hi = t;
                for (int j = 0; j < 6; ++j) {
                    const float mid = 0.5f * (lo + hi);
                    const glm::vec3 mp = pivot + camDir * mid;
                    const auto mh = sampleHeight(mp.x, mp.y);
                    if (mh && mp.z < *mh + kTerrainCameraClearance) hi = mid; else lo = mid;
                }
                return std::max(MIN_DISTANCE, lo);
            }
            prevT = t;
        }
        return maxDist;
    }

    /// Highest terrain height under the camera's near-plane footprint, or
    /// nullopt if the followed character stands below the heightfield.
    template <typename HeightFn>
    [[nodiscard]] static std::optional<float> sampleCameraTerrainFloor(
        float x, float y, const glm::vec3& targetPos, HeightFn&& sampleHeight) {
        auto feetH = sampleHeight(targetPos.x, targetPos.y);
        if (feetH && targetPos.z < *feetH - 0.2f) return std::nullopt;

        std::optional<float> best;
        constexpr float f = kTerrainCameraFootprint;
        for (const auto& [ox, oy] : {std::pair{0.0f, 0.0f},
                                     std::pair{f, 0.0f}, std::pair{-f, 0.0f},
                                     std::pair{0.0f, f}, std::pair{0.0f, -f}}) {
            auto h = sampleHeight(x + ox, y + oy);
            if (h && (!best || *h > *best)) best = h;
        }
        return best;
    }

    /// Keep the camera at least `kTerrainCameraClearance` above `floorH`,
    /// without clamping against the character's feet Z (on a downhill slope
    /// behind the player the camera legitimately sits below the player's feet).
    [[nodiscard]] static glm::vec3 clampCameraAboveFloor(glm::vec3 camPos,
                                                         std::optional<float> floorH) {
        if (floorH && camPos.z < *floorH + kTerrainCameraClearance) {
            camPos.z = *floorH + kTerrainCameraClearance;
        }
        return camPos;
    }

    /// Minimum perpendicular eye clearance (yards) kept from WMO/M2 surfaces
    /// hit by the orbit camera ray, plus extra near-plane corner margin.
    static constexpr float kCameraSphereClearance = 0.095f;
    static constexpr float kCameraNearMargin = 0.015f;
    static constexpr float kCameraWallStandoff = 0.111f;

    /// Ray-direction standoff distance to subtract from a WMO/M2 hit along
    /// `rayDir` (unit vector from pivot toward camera) against a surface with
    /// normal `hitNormal`, keeping both the camera sphere (`kCameraSphereClearance`)
    /// and all four corners of the rendered near plane (`nearPlane`, `vfovDeg`,
    /// `aspect` along `viewFwd`/`viewRight`/`viewUp`) outside the hit plane.
    ///
    /// Against steep walls (`viewFwd · n > 0`), the near plane sits in front of
    /// the eye away from the wall, so this reduces to `kCameraWallStandoff`
    /// (`0.111 yd`, matching build 8606 Shattrath wall probes). Against floors,
    /// ramps, and grazing side walls, it scales perpendicular clearance by
    /// `1 / cos(incidence)` (bounded at `cos >= 0.15` so grazing doorway edges
    /// never collapse zoom to zero).
    [[nodiscard]] static float cameraRayStandoff(const glm::vec3& rayDir,
                                                 const glm::vec3& hitNormal,
                                                 const glm::vec3& viewFwd,
                                                 const glm::vec3& viewRight,
                                                 const glm::vec3& viewUp,
                                                 float nearPlane,
                                                 float vfovDeg,
                                                 float aspect) {
        const float nLenSq = glm::dot(hitNormal, hitNormal);
        if (nLenSq < 1e-8f) {
            return kCameraWallStandoff;
        }
        glm::vec3 n = hitNormal * (1.0f / std::sqrt(nLenSq));
        if (glm::dot(n, rayDir) > 0.0f) {
            n = -n;
        }
        const float cosInc = std::max(glm::dot(n, -rayDir), 0.15f);
        const float hNear = nearPlane * std::tan(glm::radians(vfovDeg) * 0.5f);
        const float wNear = hNear * aspect;
        const float frustumPerp = wNear * std::abs(glm::dot(viewRight, n)) +
                                  hNear * std::abs(glm::dot(viewUp, n)) -
                                  nearPlane * glm::dot(viewFwd, n) +
                                  kCameraNearMargin;
        const float perp = std::max(kCameraSphereClearance, frustumPerp);
        return std::max(kCameraWallStandoff, perp / cosInc);
    }

    struct OrbitPitchContactResult {
        float orbitPitch = 0.0f;
        glm::vec3 camDir{0.0f};
        float rawLimit = 0.0f;
    };

    /// Resolve the camera's orbit pitch and collision distance against the
    /// floor-contact hold (`floorContactPitch`).
    ///
    /// Build 8606 holds the camera position once an obstacle below the pivot
    /// stops the ray while `viewPitch` continues tilting up to +89 deg, and
    /// releases the hold when `viewPitch` returns below it OR when the held
    /// ray clears (e.g. turning yaw onto a downhill slope or zooming in).
    template <typename LimitFn>
    static OrbitPitchContactResult resolveOrbitPitchContact(
        std::optional<float>& floorContactPitch,
        float viewPitch,
        float yawDeg,
        float currentDistance,
        LimitFn&& limitAlongDir) {
        auto dirForPitch = [yawDeg](float pDeg) {
            const float ry = glm::radians(yawDeg);
            const float rp = glm::radians(pDeg);
            return -glm::vec3(std::cos(ry) * std::cos(rp),
                              std::sin(ry) * std::cos(rp),
                              std::sin(rp));
        };

        if (floorContactPitch && viewPitch <= *floorContactPitch) {
            floorContactPitch.reset();
        }
        float orbitPitch = floorContactPitch ? *floorContactPitch : viewPitch;
        glm::vec3 camDir = dirForPitch(orbitPitch);
        float rawLimit = limitAlongDir(camDir);

        // If a previously latched contact pitch is now unobstructed (e.g. the
        // player rotated yaw toward a downhill slope or zoomed in), release it
        // and evaluate the actual view pitch on this same frame.
        if (floorContactPitch && rawLimit >= currentDistance - 0.01f) {
            floorContactPitch.reset();
            orbitPitch = viewPitch;
            camDir = dirForPitch(orbitPitch);
            rawLimit = limitAlongDir(camDir);
        }

        if (!floorContactPitch && rawLimit < currentDistance - 0.01f && camDir.z < 0.0f) {
            floorContactPitch = orbitPitch;
        }

        return {orbitPitch, camDir, rawLimit};
    }

    /// Effective terrain-ray camera limit reported in telemetry and clamped
    /// into orbit zoom: inside locally-lit interior WMOs terrain heightfields
    /// are bypassed, so the limit resets to `currentDistance` rather than
    /// retaining a stale pre-teleport outdoor value.
    [[nodiscard]] static constexpr float resolveCameraTerrainLimit(
            bool insideInteriorWmo, float raymarchedTerrainLimit, float currentDistance) {
        return insideInteriorWmo ? currentDistance : raymarchedTerrainLimit;
    }

    /// The pivot for whoever is being followed right now.
    [[nodiscard]] float followedPivotHeight() const {
        if (followedCollisionHeight_ > 0.0f)
            return nativePivotHeight(pivotHeight_, followedCollisionHeight_, mounted_);
        return pivotHeightFor(pivotHeight_, followedHeight_, followedHeadZ_);
    }

    /// World-space orbit and close-camera self-fade pivot position for `feetPos`.
    [[nodiscard]] static glm::vec3 followedPivotPositionFor(
        const glm::vec3& feetPos, float pivotSetting, float collisionHeight,
        float height, float headZ, bool mounted, float mountHeightOffset) {
        const float basePivot = (collisionHeight > 0.0f)
            ? nativePivotHeight(pivotSetting, collisionHeight, mounted)
            : pivotHeightFor(pivotSetting, height, headZ);
        const float mountedOffset = mounted ? mountHeightOffset : 0.0f;
        return feetPos + glm::vec3(0.0f, 0.0f, basePivot + mountedOffset);
    }

    /// World-space orbit and close-camera self-fade pivot position for `feetPos`,
    /// including any active mount seat offset.
    [[nodiscard]] glm::vec3 followedPivotPosition(const glm::vec3& feetPos) const {
        return followedPivotPositionFor(
            feetPos, pivotHeight_, followedCollisionHeight_,
            followedHeight_, followedHeadZ_, mounted_, mountHeightOffset_);
    }
private:
    static constexpr float PIVOT_HEIGHT_DEFAULT = 1.6f;
    static constexpr float kNativePivotDrop = 0.167f;  // measured, see nativePivotHeight
    float followedCollisionHeight_ = 0.0f;
    /// The height PIVOT_HEIGHT_DEFAULT was chosen against, so the default puts
    /// the pivot exactly where it always did for a character of that size and
    /// only moves it for the ones it was wrong for.
    ///
    /// Measured off the models rather than guessed: a human male stands 2.13
    /// in bind pose, a night elf 2.29, a tauren 2.33, a gnome 1.17. Guessed at
    /// two metres this put every pivot at 80% of height - which lowered a
    /// gnome's, the point of the change, but quietly raised a night elf's from
    /// 1.60 to 1.83. Against the real figure the tall races keep what they had.
    static constexpr float kPivotReferenceHeight = 2.13f;
    /// Where the head bone sits on the character the default was chosen
    /// against - a human male's is at 1.843 - so that camera stays exactly
    /// where it was and only the ones the metre was wrong for move. Against
    /// it a night elf female goes 1.72 -> 1.77, a tauren male 1.75 -> 1.64,
    /// and a gnome male 1.00 -> 0.65.
    static constexpr float kPivotReferenceHeadZ = 1.843f;
    float pivotHeight_ = PIVOT_HEIGHT_DEFAULT;  // User-configurable pivot height
    /// The followed character's height, refreshed as it is followed. Zero
    /// until something has been measured, which reads as the old behaviour.
    float followedHeight_ = 0.0f;
    float collisionHeight_ = 2.0f; // Free-camera body dimensions until a character is assigned.
    float collisionRadius_ = 0.5f;
    float collisionBodyScale_ = 1.0f; // movement::bodyScale of the followed character
    /// The followed character's head bone in model Z, zero until measured or
    /// if its skeleton names no head.
    float followedHeadZ_ = 0.0f;
    static constexpr float CAM_SPHERE_RADIUS = 0.32f;  // Keep camera farther from geometry to avoid clipping-through surfaces
    static constexpr float CAM_EPSILON = 0.22f;        // Extra wall offset to avoid near-plane clipping artifacts
    static constexpr float COLLISION_FOCUS_RADIUS_THIRD_PERSON = 20.0f;  // Reduced for performance
    static constexpr float COLLISION_FOCUS_RADIUS_FREE_FLY = 20.0f;
    static constexpr float MIN_PITCH = kMinPitch;   // Look almost straight down
    static constexpr float MAX_PITCH = kMaxPitch;   // Look almost straight up (Native 2.4.3: +89 deg)
    glm::vec3* followTarget = nullptr;
    glm::vec3 smoothedCamPos = glm::vec3(0.0f);     // For smooth camera movement
    float smoothedCollisionDist_ = -1.0f;           // Applied geometry limit; < 0 = none
    // Last camera ray results by source, for WOWEE_MOVEMENT_TRACE only.
    float traceWmoHit_ = 0.0f;
    float traceM2Hit_ = 0.0f;
    float traceTerrainLimit_ = 0.0f;
    /// How far the camera is currently being lifted clear of, or dropped
    /// below, the water surface. Eased both ways so crossing the water's
    /// edge does not jump the view.
    float waterNudgeZ_ = 0.0f;


    // Gravity / grounding
    float verticalVelocity = 0.0f;
    bool grounded = false;
    // A grounded step this frame left the body on a face that cannot hold
    // it (stepFinishedThisFrame_), so the next frame it may step once more
    // from that rest, onto walkable ground only (stepFromRest_).
    bool stepFinishedThisFrame_ = false;
    bool stepFromRest_ = false;
    // On foot: resting on a face too steep to stand on, reached by a step
    // that leads on to ground (rendering/body_mover.hpp).
    bool bodyPerched_ = false;
    // Held by a slope the sole itself rests on - a face that is not ground,
    // flatter than the body's underside (movement::BodyMove::soleOnSlope) -
    // which is no perch: the body walks on from it.
    bool bodyOnSlope_ = false;
    // Up-facing normal of the building's slope the last walk carried the sole
    // onto from ground; zero when there is none (movement::walkBody).
    glm::vec3 bodyWalkedOntoSlope_{0.0f};
    // The level velocity the keys ask for in this physics step, as it would
    // be on the ground: what a body that lands part way through the step
    // walks on with (moveBodyOnFootOnce).
    glm::vec3 bodyGroundVelocity_{0.0f};
    // walkableStepBaseZ_ was set by moveBodyOnFoot; another movement mode
    // (swimming, flight, a taxi) leaves it stale.
    bool bodyStepBaseKnown_ = false;
    // This physics step was moved and grounded by moveBodyOnFoot.
    bool bodyMoved_ = false;
    glm::vec3 airborneHorizontalVelocity_{0.0f};
    bool preserveAirborneMomentum_ = false;
    // Whether the keys that gave airborneHorizontalVelocity_ were a strafe
    // without backing up, the keys the lower body turned for on the ground.
    bool airborneMomentumStrafe_ = false;
    static constexpr float STAND_EYE_HEIGHT = 1.2f;  // Standing eye height
    static constexpr float CROUCH_EYE_HEIGHT = 0.6f; // Crouching eye height
    float eyeHeight = STAND_EYE_HEIGHT;
    float lastGroundZ = 0.0f;  // Last known ground height (fallback when no terrain)
    float walkableStepBaseZ_ = 0.0f;  // Last walkable sole Z anchoring ungrounded stepFromRest_ lifts
    glm::vec3 lastGroundedPos_{0.0f};  // Last position that had ground under it (void recovery)
    bool hasLastGroundedPos_ = false;
    static constexpr float GRAVITY = -30.0f;
    static constexpr float JUMP_VELOCITY = 15.0f;
    float jumpBufferTimer = 0.0f;   // Time since space was pressed
    float coyoteTimer = 0.0f;       // Time since last grounded
    static constexpr float JUMP_BUFFER_TIME = 0.15f;  // 150ms input buffer
    static constexpr float COYOTE_TIME = 0.10f;        // 100ms grace after leaving ground

    // Cached isInsideWMO result (throttled to avoid per-frame cost)
    bool cachedInsideWMO = false;
    bool cachedInsideInteriorWMO = false;
    int insideStateCheckCounter_ = 0;
    glm::vec3 lastInsideStateCheckPos_ = glm::vec3(0.0f);
    int insideWMOCheckCounter = 0;
    glm::vec3 lastInsideWMOCheckPos = glm::vec3(0.0f);

    // Cached camera WMO floor query (skip if camera moved < 0.3 units)
    glm::vec3 lastCamFloorQueryPos = glm::vec3(0.0f);
    std::optional<float> cachedCamWmoFloor;
    bool hasCachedCamFloor = false;

    // Cached floor height queries (update every 5 frames or 2 unit movement)
    glm::vec3 lastFloorQueryPos = glm::vec3(0.0f);
    std::optional<float> cachedFloorHeight;
    int floorQueryFrameCounter = 0;
    static constexpr float FLOOR_QUERY_DISTANCE_THRESHOLD = 2.0f;  // Increased from 1.0
    static constexpr int FLOOR_QUERY_FRAME_INTERVAL = 5;  // Increased from 3


    // Ray-march the terrain heightfield along pivot→camDir and return the
    // farthest camera distance that keeps clearance above the terrain surface.
    // Returns maxDist when the ray stays clear (or terrain is unavailable).
    [[nodiscard]] float raymarchTerrainCameraLimit(const glm::vec3& pivot, const glm::vec3& camDir,
                                     float maxDist) const;

    // The terrain a camera at (x, y) must stay above, or nothing when the
    // character is under the heightfield (a cave, a tunnel) and the terrain
    // over them is a roof rather than a floor.
    [[nodiscard]] std::optional<float> cameraTerrainFloor(float x, float y,
                                                          const glm::vec3& targetPos) const;

    // Swimming
    bool swimming = false;
    bool wasSwimming = false;
    bool waterJumpAirborne_ = false;
    bool waterJumpCrossedSurface_ = false;
    static constexpr float WATER_JUMP_VELOCITY = 9.1f;
    static constexpr float SWIM_SPEED_FACTOR = 0.67f;
    static constexpr float SWIM_GRAVITY = -5.0f;
    static constexpr float SWIM_BUOYANCY = 8.0f;
    static constexpr float SWIM_SINK_SPEED = -3.0f;
    // How fast vertical motion bleeds off when no swim-up or swim-down key is
    // held. Retail holds depth rather than drifting, so this only arrests the
    // momentum carried in from a jump or a dive.
    static constexpr float SWIM_VERTICAL_DAMPING = 6.0f;
    // Within this distance of the surface a body floats up to it; deeper than
    // this it holds depth. Retail lets a character idle underwater - and drown
    // doing it - so buoyancy cannot reach all the way down.
    static constexpr float SWIM_FLOAT_BAND = 1.3f;
    // Feet-to-waterline depth. TBC supplies the scaled model collision height's
    // liquid threshold; the initial value serves the unassigned free camera.
    float swimSurfaceOffset_ = 1.45f;

    // Movement input suppression (after teleport/portal, ignore held keys)
    float movementSuppressTimer_ = 0.0f;
    // Gravity suspension (after world entry, hold Z until ground detected)
    float gravitySuspendTimer_ = 0.0f;
    float entryFloorAnchorZ_ = 0.0f;
    float entryFloorAnchorTimer_ = 0.0f;

    // State
    bool enabled = true;
    bool sitting = false;
    /// Seated in something rather than on the ground: a chair, a bench, the
    /// barber's chair. Held apart from `sitting` because only this one means
    /// the character's height is the server's to decide.
    bool seatedInChair_ = false;
    bool barberView_ = false;
    float savedBarberYaw_ = 0.0f;
    float savedBarberPitch_ = 0.0f;
    float savedBarberDistance_ = 10.0f;
    float savedBarberPivot_ = 0.0f;
    bool ignoreSlopeLimit_ = false;
    bool walking_ = false; // Persistent TOGGLERUN state; held Ctrl is a temporary override.
    bool sentWalking_ = false; // Walk mode last reported with SET_WALK_MODE / SET_RUN_MODE.
    bool runPace = false;
    bool autoRunning = false;

    // Auto-follow target position (WoW /follow). Non-null when following.
    const glm::vec3* autoFollowTarget_ = nullptr;
    bool autoFollowMoving_ = false;
    bool autoFollowTargetWalking_ = false;
    static constexpr float FOLLOW_STOP_DIST   = 2.65f;  // Stop within ~2.65 yd (matches 2.4.3 oracle)
    static constexpr float FOLLOW_RESUME_DIST = 3.75f;  // Resume past ~3.75 yd (prevents start/stop chatter)
    static constexpr float FOLLOW_MAX_DIST    = 40.0f;  // Cancel if > 40 units away

    // Movement state tracking (for sending opcodes on state change)
    bool wasMovingForward = false;
    bool wasMovingBackward = false;
    bool wasStrafingLeft = false;
    bool wasStrafingRight = false;
    bool wasTurningLeft = false;
    bool wasTurningRight = false;
    bool wasJumping = false;
    bool wasFalling = false;
    bool jumpReported_ = false;
    /// How long the player has been off the ground and moving downward.
    ///
    /// A landing is only worth telling the server about if there was a fall.
    /// Riding over uneven ground breaks contact for a frame at a time, and each
    /// of those used to send MSG_MOVE_FALL_LAND - which every other client in
    /// range plays as a landing, so a mounted player crossing a field looked to
    /// everyone else like one landing over and over.
    float airborneSeconds_ = 0.0f;
    // The last physics step walked the body off its ground or stepped it into
    // the air: the fall, and its clock, begin with the next step.
    bool fallBeginsNextStep_ = false;
    std::optional<float> touchdownSeconds_;
    glm::vec3 touchdownPosition_{0.0f};
    // Within one physics step (moveBodyOnFoot), and within one of its parts
    // (moveBodyOnFootOnce: BodyMove::landedAfter, landedAt).
    std::optional<float> stepTouchdownSeconds_;
    glm::vec3 stepTouchdownPosition_{0.0f};
    std::optional<float> partLandedAfter_;
    glm::vec3 partLandedAt_{0.0f};
    bool wasAscending_ = false;   // Space held while flyingActive_
    bool wasDescending_ = false;  // X held while flyingActive_
    /// True while the tile under a position has not finished streaming, which
    /// is when there is no floor to find and gravity must wait for one.
    [[nodiscard]] bool groundNotStreamedYet(float x, float y) const;

    bool rotationSuppressed_ = false;
    bool steering_ = false;
    bool moveForwardActive = false;
    bool moveBackwardActive = false;
    bool strafeLeftActive = false;
    bool strafeRightActive = false;
    bool turningLeftActive = false;
    bool turningRightActive = false;

    // Movement callback
    MovementCallback movementCallback;
    PreIntentFacingSyncCallback preIntentFacingSyncCallback_;
    PostIntentFacingSyncCallback postIntentFacingSyncCallback_;
    StandUpCallback standUpCallback_;
    SitDownCallback sitDownCallback_;
    AutoFollowCancelCallback autoFollowCancelCallback_;

    // Movement speeds
    bool useWoWSpeed = false;
    static constexpr float WOW_RUN_SPEED = 7.0f;     // Normal run (WotLK)
    static constexpr float WOW_WALK_SPEED = 2.5f;    // Walk
    static constexpr float WOW_BACK_SPEED = 4.5f;    // Backpedal
    static constexpr float WOW_TURN_SPEED = 180.0f;  // Keyboard turn deg/sec
    static constexpr float WOW_GRAVITY = -19.29f;
    static constexpr float WOW_JUMP_VELOCITY = 7.96f;

    // Server-driven speed overrides (0 = use hardcoded default)
    float runSpeedOverride_ = 0.0f;
    float walkSpeedOverride_ = 0.0f;
    float swimSpeedOverride_ = 0.0f;
    float swimBackSpeedOverride_ = 0.0f;
    float flightSpeedOverride_ = 0.0f;
    float flightBackSpeedOverride_ = 0.0f;
    float runBackSpeedOverride_ = 0.0f;
    float turnRateOverride_ = 0.0f;  // rad/s; 0 = WOW_TURN_SPEED default (π rad/s)
    // Server-driven root state: when true, block all horizontal movement input.
    bool movementRooted_ = false;
    // Server-driven gravity disable (levitate/hover): skip gravity accumulation.
    bool gravityDisabled_ = false;
    // Server-driven feather fall: cap downward velocity to slow-fall terminal.
    bool featherFallActive_ = false;
    // Server-driven water walk: treat water surface as ground (don't swim).
    bool waterWalkActive_ = false;
    // Player-controlled flight (CAN_FLY + FLYING): 3D movement, no gravity.
    bool flyingActive_ = false;
    bool flightAirborne_ = false;
    bool midAirFlightEngaged_ = false;
    float flightPitchDeg_ = 0.0f;
    float swimPitchDeg_ = 0.0f;
    // Server-driven hover (HOVER flag): float at fixed height above ground.
    bool hoverActive_ = false;
    bool mounted_ = false;
    float mountHeightOffset_ = 0.0f;
    bool externalMoving_ = false;
    bool serverControlled_ = false;
    bool serverDrivenMoving_ = false;
    bool serverDrivenRun_ = false;
    float serverDrivenSpeed_ = 0.0f;

    // Online mode: trust server position, don't prefer outdoors over WMO floors
    bool onlineMode = false;

    // Default spawn position (Goldshire Inn)
    glm::vec3 defaultPosition = glm::vec3(-9464.0f, 62.0f, 200.0f);
    float defaultYaw = 0.0f;
    float defaultPitch = kStartPitch;
    bool enteredWorld_ = false;

    // Spawn intro camera pan
    bool introActive = false;
    float introTimer = 0.0f;
    float introDuration = 0.0f;
    float introStartYaw = 0.0f;
    float introEndYaw = 0.0f;
    float introOrbitDegrees = 0.0f;
    float introStartPitch = -15.0f;
    float introEndPitch = -5.0f;
    float introStartDistance = 12.0f;
    float introEndDistance = 10.0f;

    // Idle camera: triggers intro pan after IDLE_TIMEOUT seconds of no input
    float idleTimer_ = 0.0f;
    bool idleOrbit_ = false;  // true when current intro pan is an idle orbit (loops)
    bool idleOrbitEnabled_ = false;
    static constexpr float IDLE_TIMEOUT = 120.0f; // 2 minutes

    // Last known safe position (saved periodically when grounded on real geometry)
    bool hasLastSafe_ = false;
    glm::vec3 lastSafePos_ = glm::vec3(0.0f);
    float safePosSaveTimer_ = 0.0f;
    bool hasRealGround_ = false; // True only when terrain/WMO/M2 floor is detected
    static constexpr float SAFE_POS_SAVE_INTERVAL = 2.0f; // Save every 2 seconds

    // No-ground timer: after grace period, let the player fall instead of hovering
    float noGroundTimer_ = 0.0f;
    // Edge trigger for the terrain-penetration rescue's log line. It fires every
    // frame of a steep climb, and the interesting event is that it started -
    // above all if it ever starts somewhere it should not, like a crypt.
    bool terrainRescueActive_ = false;
    /// Throttle for the WOWEE_FLOOR_DEBUG trace.
    float floorDebugTimer_ = 0.0f;
    static constexpr float NO_GROUND_GRACE = 0.5f; // 500ms grace for terrain streaming

    // Continuous fall time (for auto-unstuck detection)
    float continuousFallTime_ = 0.0f;
    bool autoUnstuckFired_ = false;
    AutoUnstuckCallback autoUnstuckCallback_;
    static constexpr float AUTO_UNSTUCK_FALL_TIME = 5.0f; // 5 seconds of falling

    // Collision query cache (skip expensive checks if position barely changed)
    glm::vec3 lastCollisionCheckPos_ = glm::vec3(0.0f);
    float cachedFloorHeight_ = 0.0f;
    bool hasCachedFloor_ = false;
    static constexpr float COLLISION_CACHE_DISTANCE = 0.15f;  // Re-check every 15cm

    // In the air from a server knockback (SMSG_MOVE_KNOCK_BACK), until the
    // body is on the ground again. Its velocity is the airborne momentum
    // (airborneHorizontalVelocity_, verticalVelocity).
    bool knockbackActive_ = false;

    // Camera shake state (SMSG_CAMERA_SHAKE + CameraShakes.dbc)
    float shakeElapsed_   = 0.0f;
    float shakeDuration_  = 0.0f;
    float shakeMagnitude_ = 0.0f;
    float shakeFrequency_ = 0.0f;
    float shakeScale_     = 1.0f;  ///< the player's Camera shake setting
    CameraShakeState dbcShakeState_;
    glm::vec3 lastShakeOffset_{0.0f};
    float minAllowedCameraZ_ = -std::numeric_limits<float>::infinity();

    // Server-authored drunkenness (0 sober, 1 smashed).
    float intoxication_ = 0.0f;
    float intoxicationTime_ = 0.0f;
};

} // namespace rendering
} // namespace wowee
