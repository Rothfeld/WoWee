#pragma once

#include "game/world_packets.hpp"
#include "core/coordinates.hpp"
#include "game/opcode_table.hpp"
#include "network/packet.hpp"
#include <glm/glm.hpp>
#include <chrono>
#include <optional>
#include <deque>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wowee {
namespace game {

class GameHandler;
struct GameHandlerTestAccess;

class MovementHandler {
    friend struct GameHandlerTestAccess;
public:
    using PacketHandler = std::function<void(network::Packet&)>;
    using DispatchTable = std::unordered_map<LogicalOpcode, PacketHandler>;

    explicit MovementHandler(GameHandler& owner);

    void registerOpcodes(DispatchTable& table);

    // --- Public API (delegated from GameHandler) ---

    void sendMovement(Opcode opcode);
    // Answers the last SMSG_NEW_WORLD once its world is ready; no-op when none waits.
    void sendPendingWorldportAck();
    void clearPendingWorldportAck() { worldportAckPending_ = false; }
    void setPosition(float x, float y, float z);
    void setOrientation(float orientation);
    void setMovementPitch(float radians) { movementInfo.pitch = radians; }
    void dismount();

    // Follow target (moved from GameHandler)
    static constexpr float kFollowStopDistance = 2.65f;
    static constexpr float kFollowResumeDistance = 3.75f;
    void followTarget(uint64_t guid = 0);
    void cancelFollow();
    // Per-frame movement toward the followed target's live position, called
    // from GameHandler::update() alongside the existing followRenderPos_
    // refresh. A no-op when no follow target is set. Recomputes the target
    // position fresh every call (from the live entity, not a stored point),
    // so it doesn't need the long-distance Z-interpolation guard the
    // headless client's single-shot /movement/goto needs - there's never a
    // large stale remaining distance to interpolate across.
    void updateFollowMovement(float deltaTime);

    // Area trigger detection
    void loadAreaTriggerDbc();
    void checkAreaTriggers();

    // Transport attachment
    void setTransportAttachment(uint64_t childGuid, ObjectType type, uint64_t transportGuid,
                                const glm::vec3& localOffset, bool hasLocalOrientation,
                                float localOrientation,
                                bool offsetNeedsTransportResolution = false);
    void clearTransportAttachment(uint64_t childGuid);
    void updateAttachedTransportChildren(float deltaTime);

    // Movement info accessors
    [[nodiscard]] const MovementInfo& getMovementInfo() const { return movementInfo; }
    MovementInfo& getMovementInfoMut() { return movementInfo; }

    // Speed accessors
    [[nodiscard]] float getServerRunSpeed() const { return serverRunSpeed_; }
    [[nodiscard]] float getServerWalkSpeed() const { return serverWalkSpeed_; }
    [[nodiscard]] float getServerSwimSpeed() const { return serverSwimSpeed_; }
    [[nodiscard]] float getServerSwimBackSpeed() const { return serverSwimBackSpeed_; }
    [[nodiscard]] float getServerFlightSpeed() const { return serverFlightSpeed_; }
    [[nodiscard]] float getServerFlightBackSpeed() const { return serverFlightBackSpeed_; }
    [[nodiscard]] float getServerRunBackSpeed() const { return serverRunBackSpeed_; }
    [[nodiscard]] float getServerTurnRate() const { return serverTurnRate_; }

    // CREATE_OBJECT/LIVING carries the authoritative speed table on login.
    // Apply it to the same cache used by camera movement and later force-speed
    // packets so reconnecting while mounted retains the server-provided speed.
    void applyServerMovementSpeeds(float walk, float run, float runBack,
                                   float swim, float swimBack, float flight,
                                   float flightBack, float turn, float pitch);

    // Movement flag queries
    [[nodiscard]] bool isPlayerRooted() const { return movementInfo.isPlayerRooted(); }
    [[nodiscard]] bool isGravityDisabled() const { return movementInfo.isGravityDisabled(); }
    [[nodiscard]] bool isFeatherFalling() const { return movementInfo.isFeatherFalling(); }
    [[nodiscard]] bool isWaterWalking() const { return movementInfo.isWaterWalking(); }
    [[nodiscard]] bool isPlayerFlying() const { return movementInfo.isPlayerFlying(); }
    [[nodiscard]] bool isHovering() const { return movementInfo.isHovering(); }
    [[nodiscard]] bool isSwimming() const { return movementInfo.isSwimming(); }

    // Taxi / Flight Paths
    [[nodiscard]] bool isTaxiWindowOpen() const { return taxiWindowOpen_; }
    void closeTaxi();
    void activateTaxi(uint32_t destNodeId);
    [[nodiscard]] bool isOnTaxiFlight() const { return onTaxiFlight_; }

    /// True while a locally-initiated dismount is waiting on the server to
    /// agree. The player's mount field keeps its old value for a few frames
    /// after the request, and taking that at face value re-mounts them.
    [[nodiscard]] bool isDismountPending() const { return dismountGraceRemaining_ > 0.0f; }
    void clearDismountPending() { dismountGraceRemaining_ = 0.0f; }
    [[nodiscard]] bool isTaxiMountActive() const { return taxiMountActive_; }
    [[nodiscard]] bool isTaxiActivationPending() const { return taxiActivatePending_; }
    void forceClearTaxiAndMovementState();
    [[nodiscard]] const std::string& getTaxiDestName() const { return taxiDestName_; }
    [[nodiscard]] const ShowTaxiNodesData& getTaxiData() const { return currentTaxiData_; }
    [[nodiscard]] uint32_t getTaxiCurrentNode() const { return currentTaxiData_.nearestNode; }

    struct TaxiNode {
        uint32_t id = 0;
        uint32_t mapId = 0;
        float x = 0, y = 0, z = 0;
        uint32_t displayMapId = 0;
        float displayX = 0, displayY = 0;
        std::string name;
        uint32_t mountDisplayIdAlliance = 0;
        uint32_t mountDisplayIdHorde = 0;
    };
    struct TaxiPathEdge {
        uint32_t pathId = 0;
        uint32_t fromNode = 0, toNode = 0;
        uint32_t cost = 0;
    };
    struct TaxiPathNode {
        uint32_t id = 0;
        uint32_t pathId = 0;
        uint32_t nodeIndex = 0;
        uint32_t mapId = 0;
        float x = 0, y = 0, z = 0;
    };

    [[nodiscard]] const std::unordered_map<uint32_t, TaxiNode>& getTaxiNodes() const { return taxiNodes_; }

    /// Drops what was read out of the taxi DBCs, so the next ask reloads them.
    ///
    /// Called when the active expansion changes. GameHandler::resetDbcCaches
    /// cleared copies of its own for this, and getTaxiNodes forwards here - so
    /// switching expansion left the previous one's flight points in place and
    /// nothing said so.
    void resetTaxiDbcCache() {
        taxiNodes_.clear();
        taxiPathEdges_.clear();
        taxiPathNodes_.clear();
        taxiDbcLoaded_ = false;
    }
    // WotLK 3.3.5a TaxiNodes.dbc has 384 entries; the known-taxi bitmask
    // is 12 × uint32 = 384 bits. Node IDs outside this range are invalid.
    static constexpr uint32_t kMaxTaxiNodeId = 384;
    [[nodiscard]] bool isKnownTaxiNode(uint32_t nodeId) const {
        if (nodeId == 0 || nodeId > kMaxTaxiNodeId) return false;
        uint32_t idx = nodeId - 1;
        return (knownTaxiMask_[idx / 32] & (1u << (idx % 32))) != 0;
    }
    [[nodiscard]] uint32_t getTaxiCostTo(uint32_t destNodeId) const;
    /// True when the taxi cost map has a route from the current node to dest.
    [[nodiscard]] bool hasTaxiRouteTo(uint32_t destNodeId) const;
    /// Node-id hop chain current → dest (inclusive); empty if unreachable.
    [[nodiscard]] std::vector<uint32_t> getTaxiRouteTo(uint32_t destNodeId) const;
    [[nodiscard]] bool taxiNpcHasRoutes(uint64_t guid) const {
        auto it = taxiNpcHasRoutes_.find(guid);
        return it != taxiNpcHasRoutes_.end() && it->second;
    }

    void updateClientTaxi(float deltaTime);
    // Ends the active client-simulated taxi flight. See the definition in
    // movement_handler.cpp for what snapToFinalWaypoint means - callers outside
    // MovementHandler (SMSG_DISMOUNT / UNIT_FIELD_MOUNTDISPLAYID handlers reacting
    // to an authoritative server completion signal) should pass false.
    void finishClientTaxiFlight(bool snapToFinalWaypoint);
    // Remember an early server-side dismount/flag clear. Some cores send the
    // completion signal well before our local spline endpoint and do not repeat
    // it, so updateClientTaxi() consumes it once the player reaches the landing
    // zone instead of waiting for the exact final waypoint.
    void deferServerTaxiCompletion();
    // Server cores can clear taxi flags/dismount before the client spline reaches
    // its final waypoint. Only treat those signals as authoritative near arrival.
    [[nodiscard]] bool isNearTaxiDestination(float maxDistance = 24.0f) const;
    uint32_t nextMovementTimestampMs();
    [[nodiscard]] uint32_t currentMovementClockMs() const { return movementClockNowMs(); }
    void sanitizeMovementForTaxi();

    // Heartbeat / movement timing (for GameHandler::update())
    float& timeSinceLastMoveHeartbeatRef() { return timeSinceLastMoveHeartbeat_; }
    [[nodiscard]] float getMoveHeartbeatInterval() const { return moveHeartbeatInterval_; }
    [[nodiscard]] bool isServerMovementAllowed() const { return serverMovementAllowed_; }
    /// True while an authoritative SMSG_MONSTER_MOVE spline is actively driving
    /// the local player (including control=1 splines such as Warrior Charge/Intercept).
    [[nodiscard]] bool isPlayerServerSplineActive() const;
    /// Advances facing-target tracking on active server splines and settles local
    /// movementInfo / sent-state bookkeeping when a player server spline finishes.
    void syncPlayerServerSpline();
    /// Returns true once on the frame a local player server spline completes,
    /// providing the spline flags so the renderer can commit grounded Z.
    [[nodiscard]] bool consumePlayerServerSplineLanding(uint32_t& outSplineFlags);
    /// Updates movementInfo and last-sent state to the authoritative spline
    /// endpoint (with settled ground Z) without emitting a wire movement packet.
    void commitServerSplineArrival(const glm::vec3& canonicalPos, float canonicalYaw);
    /// A unit other than the player whose movement this client was handed
    /// (SMSG_CLIENT_CONTROL_UPDATE allow=1), or 0.
    [[nodiscard]] uint64_t clientControlledUnit() const { return clientControlledUnit_; }
    /// Whether the player is in the air on a flying mount, as the movement
    /// code worked it out - which sets and clears FLYING, the flag the server
    /// reads flight from. Only while flight is allowed: a FLYING the server
    /// set by itself is left alone.
    void setFlightAirborne(bool airborne);
    /// Where the last movement packet that went out put the player, in
    /// canonical coordinates - which is where the server has them - and false
    /// before any has.
    [[nodiscard]] bool lastSentPosition(glm::vec3& out) const {
        if (!hasSentMovement_) return false;
        out = lastSentPos_;
        return true;
    }
    void setServerMovementAllowed(bool v) { serverMovementAllowed_ = v; }
    uint32_t& monsterMovePacketsThisTickRef() { return monsterMovePacketsThisTick_; }
    uint32_t& monsterMovePacketsDroppedThisTickRef() { return monsterMovePacketsDroppedThisTick_; }

    // Movement clock / fall state setters (formerly accessed via friend)
    void resetMovementClock() {
        movementClockStart_ = std::chrono::steady_clock::now();
        stepClockMode_ = false;
        stepClockMs_ = 0;
        lastMovementTimestampMs_ = 0;
        lastPacketTimeMs_ = 0;
        sample_.reset();
        previousSample_.reset();
        playerServerSplinePendingSettle_ = false;
        playerServerSplineJustLanded_ = false;
        playerServerSplineFlags_ = 0;
        playerServerSplineFacingTarget_ = 0;
    }
    void setStepClockMode(bool enabled);
    void advanceStepClockMs(uint32_t dtMs);

    // --- Packet clock of the local physics ---
    //
    // A movement packet says where the player is at the instant in its time
    // field. Other clients extrapolate from it at the speed the flags imply,
    // so a position from one instant stamped with another reads as a speed
    // change, and every heartbeat corrects it: at a few frames per second the
    // character jerks back and forth. Native stamps every packet with the
    // instant its position belongs to and sends heartbeats exactly 500 ms
    // after the previous movement packet, positions consistent to the
    // millisecond (7.00 yards per 500 ms running).
    //
    // A frame integrates physics over the time since the previous frame
    // began, so the state the frame produces belongs to the instant that
    // frame began. beginFrame takes that instant from the same moment the
    // frame delta is taken.
    void beginFrame();
    [[nodiscard]] uint32_t frameStartMs() const { return frameStartMs_; }
    [[nodiscard]] uint32_t previousFrameStartMs() const { return previousFrameStartMs_; }
    /// movementInfo's position and orientation are the physics state at timeMs.
    void recordPhysicsSample(uint32_t timeMs);
    /// Heartbeats due since the last movement packet, each at its due instant
    /// with the position the physics passed through then. None while
    /// standing or only turning: native sends none then.
    void sendDueHeartbeats();
    /// Whether this frame's heartbeats come from sendDueHeartbeats rather
    /// than the timer in GameHandler::update.
    [[nodiscard]] bool samplesHeartbeats() const;
    /// Facing (canonical) in the last movement packet sent, any opcode.
    [[nodiscard]] std::optional<float> lastSentOrientation() const {
        if (!hasSentMovement_) return std::nullopt;
        return lastSentOrientation_;
    }
    /// Signed facing delta (radians) since the last sent movement packet:
    /// compares transport-local orientation while riding a WMO transport, and
    /// world canonical orientation otherwise.
    [[nodiscard]] std::optional<float> unsentFacingDeltaRad() const;
    /// Seeds movementInfo and last-sent world + transport-local facing from an
    /// authoritative server transport state without emitting a wire packet.
    void commitTransportArrival(const glm::vec3& canonicalPos,
                                float canonicalYaw,
                                uint64_t transportGuid,
                                float localTransportO);
    void setFallStartMs(uint32_t ms) { fallStartMs_ = ms; }
    /// Knockback orders received since the last call, each flown or - with
    /// control taken by the server meanwhile - only acknowledged.
    void applyPendingKnockBacks();
    /// The frame loop takes the orders up itself, once the body's latest
    /// physics state has been recorded (Application::applyServerMovementState):
    /// the flight starts from that state at its instant. Without a frame loop
    /// (replay tests) they are taken up when the packets have been handled.
    void setKnockBacksTakenUpByFrame(bool byFrame) { knockBacksTakenUpByFrame_ = byFrame; }
    [[nodiscard]] bool knockBacksTakenUpByFrame() const { return knockBacksTakenUpByFrame_; }
    /// Sends what follows control being given back, once the server's last
    /// spline for the player has ended.
    void releaseHeldBody();

    // Taxi state references for GameHandler update/processing
    bool& onTaxiFlightRef() { return onTaxiFlight_; }
    bool& taxiMountActiveRef() { return taxiMountActive_; }
    bool& taxiActivatePendingRef() { return taxiActivatePending_; }
    float& taxiActivateTimerRef() { return taxiActivateTimer_; }
    bool& taxiClientActiveRef() { return taxiClientActive_; }
    float& taxiLandingCooldownRef() { return taxiLandingCooldown_; }
    float& taxiStartGraceRef() { return taxiStartGrace_; }
    bool& taxiRecoverPendingRef() { return taxiRecoverPending_; }
    uint32_t& taxiRecoverMapIdRef() { return taxiRecoverMapId_; }
    glm::vec3& taxiRecoverPosRef() { return taxiRecoverPos_; }
    std::unordered_map<uint64_t, bool>& taxiNpcHasRoutesRef() { return taxiNpcHasRoutes_; }
    uint32_t* knownTaxiMaskPtr() { return knownTaxiMask_; }
    bool& taxiMaskInitializedRef() { return taxiMaskInitialized_; }
    uint64_t& taxiNpcGuidRef() { return taxiNpcGuid_; }
    [[nodiscard]] uint64_t getTaxiNpcGuid() const { return taxiNpcGuid_; }

    // Other-player movement timing (for cleanup on despawn etc.)
    std::unordered_map<uint64_t, uint32_t>& otherPlayerMoveTimeMsRef() { return otherPlayerMoveTimeMs_; }
    std::unordered_map<uint64_t, float>& otherPlayerSmoothedIntervalMsRef() { return otherPlayerSmoothedIntervalMs_; }

    // Methods also called from GameHandler's registerOpcodeHandlers
    void handleCompressedMoves(network::Packet& packet);
    void handleForceMoveFlagChange(network::Packet& packet, const char* name, Opcode ackOpcode, uint32_t flag, bool set);
    void handleMoveSetCollisionHeight(network::Packet& packet);
    void applyTaxiMountForCurrentNode();

private:
    // --- Packet handlers ---
    void handleMonsterMove(network::Packet& packet);
    void handleMonsterMoveTransport(network::Packet& packet);
    void handleOtherPlayerMovement(network::Packet& packet);
    void handleMoveSetSpeed(network::Packet& packet);
    void handleForceRunSpeedChange(network::Packet& packet);
    network::Packet buildForceAck(Opcode ackOpcode, uint32_t counter);
    void handleForceSpeedChange(network::Packet& packet, const char* name, Opcode ackOpcode, float* speedStorage);
    void handleForceMoveRootState(network::Packet& packet, bool rooted);
    void handleMoveKnockBack(network::Packet& packet);
    struct PendingKnockBack {
        uint32_t counter;
        float vcos;
        float vsin;
        float hspeed;
        float vspeed;
    };
    void applyKnockBack(const PendingKnockBack& order);
    enum class ReleasedFall { None, InAir, OnGround };
    ReleasedFall beginReleasedFall();
    void sendLandingOfSameInstant();
    void handleTeleportAck(network::Packet& packet);
    void handleFlightSplineSync(network::Packet& packet);
    void sendSplineDone(uint32_t splineId);
    void handleNewWorld(network::Packet& packet);
    void handleTransferPending(network::Packet& packet);
    void handleShowTaxiNodes(network::Packet& packet);
    void handleClientControlUpdate(network::Packet& packet);
    void handleActivateTaxiReply(network::Packet& packet);
    void loadTaxiDbc();

    // --- Private helpers ---
    void buildTaxiCostMap();
    void startClientTaxiPath(const std::vector<uint32_t>& pathNodes);
    // Evaluates the same uniform Catmull-Rom curve used to render/pace taxi
    // flight motion, shared between the per-segment arc-length precomputation
    // in startClientTaxiPath() and the per-frame position update.
    static glm::vec3 evalTaxiCatmullRom(const glm::vec3& p0, const glm::vec3& p1,
                                         const glm::vec3& p2, const glm::vec3& p3, float t);
    // Commits a taxi flight already built by startClientTaxiPath(): snaps the player
    // to the path start and sets taxiClientActive_. Only called once
    // SMSG_ACTIVATETAXIREPLY confirms success - see activateTaxi()'s comment.
    void beginTaxiFlightMotion();
    bool restoreWorldTransferFallbackIfNearOrigin(const char* context);

    GameHandler& owner_;

    // --- Movement state ---
    // Reference to GameHandler's movementInfo to avoid desync
    MovementInfo& movementInfo;
    std::chrono::steady_clock::time_point movementClockStart_ = std::chrono::steady_clock::now();
    bool stepClockMode_ = false;
    uint32_t stepClockMs_ = 0;
    uint32_t lastMovementTimestampMs_ = 0;
    bool serverMovementAllowed_ = true;
    bool playerServerSplinePendingSettle_ = false;
    bool playerServerSplineJustLanded_ = false;
    uint32_t playerServerSplineFlags_ = 0;
    uint32_t playerServerSplineId_ = 0;
    uint64_t playerServerSplineFacingTarget_ = 0;
    bool worldportAckPending_ = false;
    uint64_t clientControlledUnit_ = 0;
    uint32_t monsterMovePacketsThisTick_ = 0;
    uint32_t monsterMovePacketsDroppedThisTick_ = 0;

    // Fall/jump tracking
    uint32_t fallStartMs_ = 0;
    std::vector<PendingKnockBack> pendingKnockBacks_;
    // Control came back and the release has not been sent yet; whether it
    // came back while a server spline was still moving the body.
    bool releasePending_ = false;
    bool releaseCutsSpline_ = false;
    // A fall announced by the next movement packet starts at that packet's time.
    bool fallStartsWithNextPacket_ = false;

    // Physics samples for packet timestamps; see beginFrame.
    struct PhysicsSample {
        uint32_t timeMs = 0;
        uint64_t frame = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f, orientation = 0.0f;
    };
    [[nodiscard]] uint32_t movementClockNowMs() const;
    /// The sample movementInfo currently holds, or null when its position
    /// was written by something other than the physics this frame or last.
    [[nodiscard]] const PhysicsSample* currentPhysicsSample() const;
    [[nodiscard]] bool resolveActiveWireTransportLocalO(uint64_t& outGuid, float& outLocalO) const;
    [[nodiscard]] bool shouldSuppressPreWotlkSetFacing(uint32_t movementTime) const;
    bool populateWireTransportInfo();
    uint32_t reserveMovementTimestampMs(uint32_t atMs);
    /// A landing (or water) ends the fall: directions released in the air stop.
    void applyPendingStops();
    std::optional<PhysicsSample> sample_;
    std::optional<PhysicsSample> previousSample_;
    uint64_t frameIndex_ = 0;
    uint32_t frameStartMs_ = 0;
    uint32_t previousFrameStartMs_ = 0;
    /// Time field of the last movement packet sent, any opcode.
    uint32_t lastPacketTimeMs_ = 0;
    /// Time for the packet being sent, set by sendDueHeartbeats.
    std::optional<uint32_t> packetTimeMs_;
    // The next packet carries the time of the one before it (sendLandingOfSameInstant).
    bool sameInstantAsLastPacket_ = false;
    bool knockBacksTakenUpByFrame_ = false;

    // Heartbeat timing
    int heartbeatLogCount_ = 0;  // periodic position audit counter
    uint32_t lastAreaTriggerId_ = 0;
    uint32_t pendingTransportDestinationMap_ = 0xffffffffu;
    uint32_t pendingTransportOriginMap_ = 0xffffffffu;
    uint32_t pendingTransferTransportEntry_ = 0;
    uint32_t postTransferReturnAreaTriggerId_ = 0;
    // Previous checkAreaTriggers() sample for swept-path testing (canonical
    // coords). Mounted speed covers ~3 yd per 0.25s check, enough to straddle
    // small portal boxes when only the instantaneous position is tested.
    glm::vec3 lastAreaTriggerCheckPos_{0.0f};
    uint32_t lastAreaTriggerCheckMapId_ = 0xFFFFFFFFu;
    bool lastAreaTriggerCheckValid_ = false;
    bool postTransferReturnAreaTriggerSawNear_ = false;
    bool pendingAreaTriggerDestinationValid_ = false;
    uint32_t pendingAreaTriggerDestinationMapId_ = 0;
    glm::vec3 pendingAreaTriggerDestinationServerPos_{0.0f};
    float pendingAreaTriggerDestinationServerO_ = 0.0f;
    bool worldTransferFallbackValid_ = false;
    uint32_t worldTransferFallbackMapId_ = 0;
    uint32_t worldTransferFallbackTriggerId_ = 0;
    glm::vec3 worldTransferFallbackCanonicalPos_{0.0f};
    float worldTransferFallbackCanonicalO_ = 0.0f;
    float timeSinceLastMoveHeartbeat_ = 0.0f;
    // Seconds left in which a stale non-zero mount field is not to be believed.
    // Bounded so a dismount the server refuses recovers on its own rather than
    // leaving the player permanently unable to look mounted.
    float dismountGraceRemaining_ = 0.0f;
    float moveHeartbeatInterval_ = 0.5f;
    uint32_t lastHeartbeatSendTimeMs_ = 0;
    float lastHeartbeatX_ = 0.0f;
    float lastHeartbeatY_ = 0.0f;
    float lastHeartbeatZ_ = 0.0f;
    uint32_t lastHeartbeatFlags_ = 0;
    uint64_t lastHeartbeatTransportGuid_ = 0;
    uint32_t lastNonHeartbeatMoveSendTimeMs_ = 0;
    glm::vec3 lastSentPos_{0.0f};
    float lastSentOrientation_ = 0.0f;
    uint64_t lastSentTransportGuid_ = 0;
    float lastSentTransportO_ = 0.0f;
    bool hasSentMovement_ = false;
    /// Why movement is being held back from the server, said once per stretch
    /// of it. See sendMovement.
    const char* movementHeldReason_ = nullptr;
    uint32_t lastFacingSendTimeMs_ = 0;
    float lastFacingSentOrientation_ = 0.0f;
    uint64_t lastFacingSentTransportGuid_ = 0;
    float lastFacingSentTransportO_ = 0.0f;

    // Speed state
    float serverRunSpeed_ = 7.0f;
    float serverWalkSpeed_ = 2.5f;
    float serverRunBackSpeed_ = 4.5f;
    float serverSwimSpeed_ = 4.722f;
    float serverSwimBackSpeed_ = 2.5f;
    float serverFlightSpeed_ = 7.0f;
    float serverFlightBackSpeed_ = 4.5f;
    float serverTurnRate_ = core::coords::PI;
    float serverPitchRate_ = core::coords::PI;

    // Other-player movement smoothing
    struct RemotePlayerGroundSample {
        uint32_t timeMs = 0;
        uint32_t flags = 0;
        glm::vec3 canonicalPos{0.0f};
    };
    std::unordered_map<uint64_t, uint32_t> otherPlayerMoveTimeMs_;
    std::unordered_map<uint64_t, float>    otherPlayerSmoothedIntervalMs_;
    std::unordered_map<uint64_t, RemotePlayerGroundSample> otherPlayerGroundSamples_;

    // --- Taxi / Flight Path state ---
    std::unordered_map<uint64_t, bool> taxiNpcHasRoutes_;
    std::unordered_map<uint32_t, TaxiNode> taxiNodes_;
    std::vector<TaxiPathEdge> taxiPathEdges_;
    std::unordered_map<uint32_t, std::vector<TaxiPathNode>> taxiPathNodes_;
    bool taxiDbcLoaded_ = false;
    bool taxiWindowOpen_ = false;
    ShowTaxiNodesData currentTaxiData_;
    uint64_t taxiNpcGuid_ = 0;
    /// Triggers already reported as a near miss, so the log says it once.
    std::set<uint32_t> nearMissLogged_;
    bool onTaxiFlight_ = false;
    std::string taxiDestName_;
    // Set in activateTaxi(); used by finishClientTaxiFlight() to snap to the
    // destination TaxiNodes.dbc entry's own registered position rather than
    // taxiClientPath_'s last waypoint (from the separate TaxiPathNode.dbc
    // table) - live-confirmed the two can disagree by 100+ yards, since a
    // taxi path's own waypoint trace doesn't necessarily terminate exactly on
    // the node's registered coordinate the way GM teleports/.gps do.
    uint32_t taxiDestNodeId_ = 0;
    bool taxiMountActive_ = false;
    bool taxiActivatePending_ = false;
    float taxiActivateTimer_ = 0.0f;
    // How long to wait for SMSG_ACTIVATETAXIREPLY before giving up - see
    // updateClientTaxi()'s comment on why a dropped reply needs this now.
    static constexpr float kTaxiActivateReplyTimeoutSeconds = 8.0f;
    bool taxiClientActive_ = false;
    float taxiLandingCooldown_ = 0.0f;
    float taxiStartGrace_ = 0.0f;
    size_t taxiClientIndex_ = 0;
    std::vector<glm::vec3> taxiClientPath_;
    // Arc length of the smooth Catmull-Rom curve actually rendered through each
    // consecutive pair of taxiClientPath_ points - one entry per segment, same
    // indexing as taxiClientIndex_. Pacing (how long each segment takes to
    // traverse at taxiClientSpeed_) uses this instead of the straight-line
    // chord distance between waypoints: the server's own flight spline paces
    // by the curve's real length too, and a smooth curve through a series of
    // waypoints is essentially always shorter than the straight-line polyline
    // connecting the same points (the curve "cuts" corners at turns). Using
    // chord length there made our total flight duration systematically longer
    // than the server's identical-speed (32.0f) spline - unnoticeable on a
    // short hop but live-confirmed to drift ~90 yards short of the true
    // destination on a long multi-waypoint flight (Booty Bay -> Stormwind),
    // by the time the server's own flight ends and clears UNIT_FLAG_TAXI_FLIGHT.
    // Computed once per segment when the path is built (see startClientTaxiPath()).
    std::vector<float> taxiClientSegmentArcLengths_;
    float taxiClientSpeed_ = 32.0f;
    float taxiClientSegmentProgress_ = 0.0f;
    bool taxiServerCompletionPending_ = false;
    bool taxiRecoverPending_ = false;
    uint32_t taxiRecoverMapId_ = 0;
    glm::vec3 taxiRecoverPos_{0.0f};
    uint32_t knownTaxiMask_[12] = {};
    bool taxiMaskInitialized_ = false;
    std::unordered_map<uint32_t, uint32_t> taxiCostMap_;
    // BFS predecessor per node from buildTaxiCostMap; getTaxiRouteTo walks it.
    std::unordered_map<uint32_t, uint32_t> taxiPrevMap_;

    bool followMoveMoving_ = false;  // whether MSG_MOVE_START_FORWARD has been sent for the current follow
};

} // namespace game
} // namespace wowee
