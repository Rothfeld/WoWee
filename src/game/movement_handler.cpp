#include "game/movement_handler.hpp"
#include "game/reputation_standing.hpp"
#include "game/remote_jump.hpp"
#include "game/game_handler.hpp"
#include "game/social_handler.hpp"
#include "game/game_utils.hpp"
#include "game/packet_parsers.hpp"
#include "game/spline_packet.hpp"
#include "game/transport_manager.hpp"
#include "game/entity.hpp"
#include "network/world_socket.hpp"
#include "network/packet.hpp"
#include "core/coordinates.hpp"
#include "core/application.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "core/logger.hpp"
#include <glm/gtx/quaternion.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <zlib.h>
#include <array>
#include <unordered_set>

namespace wowee {
namespace game {

namespace {

struct KnownAreaTriggerDestination {
    uint32_t triggerId;
    uint32_t mapId;
    float serverX;
    float serverY;
    float serverZ;
    float serverO;
};

constexpr KnownAreaTriggerDestination kKnownAreaTriggerDestinations[] = {
    {.triggerId = 2166, .mapId = 0,   .serverX = -4838.95f, .serverY = -1318.46f, .serverZ = 501.868f, .serverO = 1.42372f}, // Deeprun Tram -> Ironforge
    {.triggerId = 2171, .mapId = 0,   .serverX = -8364.57f,   .serverY = 535.981f, .serverZ = 91.7969f, .serverO = 2.24619f}, // Deeprun Tram -> Stormwind
    {.triggerId = 2173, .mapId = 369,    .serverX = 68.3006f, .serverY = 2490.91f, .serverZ = -4.29647f, .serverO = 3.12192f}, // Stormwind -> Deeprun Tram
    {.triggerId = 2175, .mapId = 369,    .serverX = 69.2542f,   .serverY = 10.257f, .serverZ = -4.29664f, .serverO = 3.09832f}, // Ironforge -> Deeprun Tram
};

const KnownAreaTriggerDestination* findKnownAreaTriggerDestination(uint32_t triggerId, uint32_t mapId) {
    for (const auto& dest : kKnownAreaTriggerDestinations) {
        if (dest.triggerId == triggerId && dest.mapId == mapId) return &dest;
    }
    return nullptr;
}

const KnownAreaTriggerDestination* findKnownAreaTriggerDestinationByTrigger(uint32_t triggerId) {
    for (const auto& dest : kKnownAreaTriggerDestinations) {
        if (dest.triggerId == triggerId) return &dest;
    }
    return nullptr;
}

uint32_t findKnownReturnAreaTrigger(uint32_t triggerId) {
    switch (triggerId) {
        case 2166: return 2175; // Deeprun Tram -> Ironforge, return via Ironforge portal
        case 2171: return 2173; // Deeprun Tram -> Stormwind, return via Stormwind portal
        case 2173: return 2171; // Stormwind -> Deeprun Tram, exit on Stormwind side
        case 2175: return 2166; // Ironforge -> Deeprun Tram, exit on Ironforge side
        default: return 0;
    }
}

} // namespace

MovementHandler::MovementHandler(GameHandler& owner)
    : owner_(owner), movementInfo(owner.movementInfoRef()) {}

void MovementHandler::applyServerMovementSpeeds(float walk, float run, float runBack,
                                                 float swim, float swimBack, float flight,
                                                 float flightBack, float turn, float pitch) {
    auto apply = [](float value, float& destination) {
        if (std::isfinite(value) && value > 0.01f && value < 200.0f) {
            destination = value;
        }
    };
    apply(walk, serverWalkSpeed_);
    apply(run, serverRunSpeed_);
    apply(runBack, serverRunBackSpeed_);
    apply(swim, serverSwimSpeed_);
    apply(swimBack, serverSwimBackSpeed_);
    apply(flight, serverFlightSpeed_);
    apply(flightBack, serverFlightBackSpeed_);
    apply(turn, serverTurnRate_);
    apply(pitch, serverPitchRate_);
    LOG_INFO("Movement speeds restored from object update: walk=", serverWalkSpeed_,
             " run=", serverRunSpeed_, " runBack=", serverRunBackSpeed_,
             " swim=", serverSwimSpeed_, " flight=", serverFlightSpeed_);
}

void MovementHandler::registerOpcodes(DispatchTable& table) {
    // Creature movement
    table[Opcode::SMSG_MONSTER_MOVE] = [this](network::Packet& packet) { handleMonsterMove(packet); };
    table[Opcode::SMSG_COMPRESSED_MOVES] = [this](network::Packet& packet) { handleCompressedMoves(packet); };
    table[Opcode::SMSG_MONSTER_MOVE_TRANSPORT] = [this](network::Packet& packet) { handleMonsterMoveTransport(packet); };
    table[Opcode::SMSG_FLIGHT_SPLINE_SYNC] = [this](network::Packet& packet) { handleFlightSplineSync(packet); };

    // Spline move flag transitions (Unit::SetFeatherFall, Unit::SetWaterWalk, levitate)
    for (auto [op, flag, enabled] : {
             std::tuple{Opcode::SMSG_SPLINE_MOVE_FEATHER_FALL, MovementFlags::FEATHER_FALL, true},
             std::tuple{Opcode::SMSG_SPLINE_MOVE_NORMAL_FALL,  MovementFlags::FEATHER_FALL, false},
             std::tuple{Opcode::SMSG_SPLINE_MOVE_WATER_WALK,   MovementFlags::WATER_WALK,   true},
             std::tuple{Opcode::SMSG_SPLINE_MOVE_LAND_WALK,    MovementFlags::WATER_WALK,   false},
             std::tuple{Opcode::SMSG_SPLINE_MOVE_GRAVITY_DISABLE, MovementFlags::LEVITATING, true},
             std::tuple{Opcode::SMSG_SPLINE_MOVE_GRAVITY_ENABLE,  MovementFlags::LEVITATING, false},
         }) {
        table[op] = [this, flag, enabled](network::Packet& packet) {
            if (!packet.hasFullPackedGuid()) return;
            const uint64_t guid = packet.readPackedGuid();
            const uint32_t bit = static_cast<uint32_t>(flag);
            if (guid == owner_.getPlayerGuid()) {
                if (enabled) movementInfo.flags |= bit;
                else movementInfo.flags &= ~bit;
                return;
            }
            if (guid != 0 && owner_.unitMoveFlagsCallbackRef()) {
                owner_.unitMoveFlagsCallbackRef()(guid, enabled ? bit : 0u, bit);
            }
        };
    }

    // Spline move: synth flags (each opcode produces different flags)
    {
        auto makeSynthHandler = [this](uint32_t synthFlags, uint32_t mask) {
            return [this, synthFlags, mask](network::Packet& packet) {
                if (!packet.hasRemaining(1)) return;
                uint64_t guid = packet.readPackedGuid();
                if (guid == 0 || guid == owner_.getPlayerGuid() || !owner_.unitMoveFlagsCallbackRef()) return;
                owner_.unitMoveFlagsCallbackRef()(guid, synthFlags, mask);
            };
        };
        // These are this client's own movement flags, not wire values: the
        // opcode carries no flag word and the handler invents one to describe
        // what the unit is now doing. Naming them keeps them following
        // MovementFlags, which is what every reader compares against.
        constexpr auto asFlag = [](MovementFlags f) { return static_cast<uint32_t>(f); };
        constexpr uint32_t kWalkBit = asFlag(MovementFlags::WALKING);
        constexpr uint32_t kSwimBit = asFlag(MovementFlags::SWIMMING);
        constexpr uint32_t kFlyBits =
            asFlag(MovementFlags::CAN_FLY) | asFlag(MovementFlags::FLYING);

        table[Opcode::SMSG_SPLINE_MOVE_SET_WALK_MODE] =
            makeSynthHandler(kWalkBit, kWalkBit);
        // Unit::SetHover for creatures (Sapphiron's air phase, Dragon Hover).
        constexpr uint32_t kHoverBit = asFlag(MovementFlags::HOVER);
        table[Opcode::SMSG_SPLINE_MOVE_SET_HOVER] = makeSynthHandler(kHoverBit, kHoverBit);
        table[Opcode::SMSG_SPLINE_MOVE_UNSET_HOVER] = makeSynthHandler(0u, kHoverBit);
        // Run mode says the unit is not walking. It says nothing about
        // swimming or flying, and clearing those took the flight animation off
        // anything that started moving.
        table[Opcode::SMSG_SPLINE_MOVE_SET_RUN_MODE]  = makeSynthHandler(0u, kWalkBit);
        // CAN_FLY because that is what the opcode means - AzerothCore sends it
        // from Unit::SetCanFly for units the client does not control - and
        // FLYING because that is the flag the animation reads.
        //
        // It used to synthesise CAN_FLY and DESCENDING. Nothing reads either:
        // the callback these flags reach keys swimming, walking and flying off
        // SWIMMING, WALKING and FLYING, so the opcode landed, was parsed, and
        // changed nothing. A gryphon told to fly kept its ground animation.
        table[Opcode::SMSG_SPLINE_MOVE_SET_FLYING]    = makeSynthHandler(kFlyBits, kFlyBits);
        table[Opcode::SMSG_SPLINE_MOVE_START_SWIM]    = makeSynthHandler(kSwimBit, kSwimBit);
        table[Opcode::SMSG_SPLINE_MOVE_STOP_SWIM]     = makeSynthHandler(0u, kSwimBit);
    }

    // Spline speed: all opcodes share the same PackedGuid+float format, differing
    // only in which member receives the value. Factory avoids 8 copy-pasted lambdas.
    auto makeSplineSpeedHandler = [this](float MovementHandler::* member) {
        return [this, member](network::Packet& packet) {
            if (!packet.hasRemaining(5)) return;
            uint64_t guid = packet.readPackedGuid();
            if (!packet.hasRemaining(4)) return;
            float speed = packet.readFloat();
            if (std::isfinite(speed) && speed > 0.01f && speed < 200.0f) {
                if (guid == owner_.getPlayerGuid()) this->*member = speed;
                if (auto entity = owner_.getEntityManager().getEntity(guid)) {
                    if (member == &MovementHandler::serverRunSpeed_)        entity->groundRunSpeed  = speed;
                    if (member == &MovementHandler::serverWalkSpeed_)       entity->groundWalkSpeed = speed;
                    if (member == &MovementHandler::serverRunBackSpeed_)    entity->groundBackSpeed = speed;
                    if (member == &MovementHandler::serverSwimSpeed_)       entity->swimSpeed       = speed;
                    if (member == &MovementHandler::serverSwimBackSpeed_)   entity->swimBackSpeed   = speed;
                    if (member == &MovementHandler::serverFlightSpeed_)     entity->flightSpeed     = speed;
                    if (member == &MovementHandler::serverFlightBackSpeed_) entity->flightBackSpeed = speed;
                    if (member == &MovementHandler::serverTurnRate_)        entity->turnRate        = speed;
                }
            }
        };
    };
    table[Opcode::SMSG_SPLINE_SET_RUN_SPEED]      = makeSplineSpeedHandler(&MovementHandler::serverRunSpeed_);
    table[Opcode::SMSG_SPLINE_SET_RUN_BACK_SPEED]  = makeSplineSpeedHandler(&MovementHandler::serverRunBackSpeed_);
    table[Opcode::SMSG_SPLINE_SET_SWIM_SPEED]      = makeSplineSpeedHandler(&MovementHandler::serverSwimSpeed_);

    // Force speed changes
    table[Opcode::SMSG_FORCE_RUN_SPEED_CHANGE] = [this](network::Packet& packet) { handleForceRunSpeedChange(packet); };
    table[Opcode::SMSG_FORCE_MOVE_ROOT] = [this](network::Packet& packet) { handleForceMoveRootState(packet, true); };
    table[Opcode::SMSG_FORCE_MOVE_UNROOT] = [this](network::Packet& packet) { handleForceMoveRootState(packet, false); };
    table[Opcode::SMSG_FORCE_WALK_SPEED_CHANGE] = [this](network::Packet& packet) {
        handleForceSpeedChange(packet, "WALK_SPEED", Opcode::CMSG_FORCE_WALK_SPEED_CHANGE_ACK, &serverWalkSpeed_);
    };
    table[Opcode::SMSG_FORCE_RUN_BACK_SPEED_CHANGE] = [this](network::Packet& packet) {
        handleForceSpeedChange(packet, "RUN_BACK_SPEED", Opcode::CMSG_FORCE_RUN_BACK_SPEED_CHANGE_ACK, &serverRunBackSpeed_);
    };
    table[Opcode::SMSG_FORCE_SWIM_SPEED_CHANGE] = [this](network::Packet& packet) {
        handleForceSpeedChange(packet, "SWIM_SPEED", Opcode::CMSG_FORCE_SWIM_SPEED_CHANGE_ACK, &serverSwimSpeed_);
    };
    table[Opcode::SMSG_FORCE_SWIM_BACK_SPEED_CHANGE] = [this](network::Packet& packet) {
        handleForceSpeedChange(packet, "SWIM_BACK_SPEED", Opcode::CMSG_FORCE_SWIM_BACK_SPEED_CHANGE_ACK, &serverSwimBackSpeed_);
    };
    table[Opcode::SMSG_FORCE_FLIGHT_SPEED_CHANGE] = [this](network::Packet& packet) {
        handleForceSpeedChange(packet, "FLIGHT_SPEED", Opcode::CMSG_FORCE_FLIGHT_SPEED_CHANGE_ACK, &serverFlightSpeed_);
    };
    table[Opcode::SMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE] = [this](network::Packet& packet) {
        handleForceSpeedChange(packet, "FLIGHT_BACK_SPEED", Opcode::CMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE_ACK, &serverFlightBackSpeed_);
    };
    table[Opcode::SMSG_FORCE_TURN_RATE_CHANGE] = [this](network::Packet& packet) {
        handleForceSpeedChange(packet, "TURN_RATE", Opcode::CMSG_FORCE_TURN_RATE_CHANGE_ACK, &serverTurnRate_);
    };
    table[Opcode::SMSG_FORCE_PITCH_RATE_CHANGE] = [this](network::Packet& packet) {
        handleForceSpeedChange(packet, "PITCH_RATE", Opcode::CMSG_FORCE_PITCH_RATE_CHANGE_ACK, &serverPitchRate_);
    };

    // Movement flag toggles
    table[Opcode::SMSG_MOVE_SET_CAN_FLY] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "SET_CAN_FLY", Opcode::CMSG_MOVE_SET_CAN_FLY_ACK,
            static_cast<uint32_t>(MovementFlags::CAN_FLY), true);
    };
    table[Opcode::SMSG_MOVE_UNSET_CAN_FLY] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "UNSET_CAN_FLY", Opcode::CMSG_MOVE_SET_CAN_FLY_ACK,
            static_cast<uint32_t>(MovementFlags::CAN_FLY), false);
    };
    table[Opcode::SMSG_MOVE_FEATHER_FALL] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "FEATHER_FALL", Opcode::CMSG_MOVE_FEATHER_FALL_ACK,
            static_cast<uint32_t>(MovementFlags::FEATHER_FALL), true);
    };
    table[Opcode::SMSG_MOVE_WATER_WALK] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "WATER_WALK", Opcode::CMSG_MOVE_WATER_WALK_ACK,
            static_cast<uint32_t>(MovementFlags::WATER_WALK), true);
    };
    table[Opcode::SMSG_MOVE_SET_HOVER] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "SET_HOVER", Opcode::CMSG_MOVE_HOVER_ACK,
            static_cast<uint32_t>(MovementFlags::HOVER), true);
    };
    table[Opcode::SMSG_MOVE_UNSET_HOVER] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "UNSET_HOVER", Opcode::CMSG_MOVE_HOVER_ACK,
            static_cast<uint32_t>(MovementFlags::HOVER), false);
    };
    table[Opcode::SMSG_MOVE_KNOCK_BACK] = [this](network::Packet& packet) { handleMoveKnockBack(packet); };

    // Teleport
    // Observer broadcasts contain MovementInfo directly. Only the mover's
    // acknowledgement request includes an order counter before MovementInfo.
    table[Opcode::MSG_MOVE_TELEPORT] = [this](network::Packet& packet) { handleOtherPlayerMovement(packet); };
    table[Opcode::MSG_MOVE_TELEPORT_ACK] = [this](network::Packet& packet) { handleTeleportAck(packet); };
    table[Opcode::SMSG_NEW_WORLD] = [this](network::Packet& packet) { handleNewWorld(packet); };
    table[Opcode::SMSG_TRANSFER_PENDING] = [this](network::Packet& packet) { handleTransferPending(packet); };

    // Taxi
    table[Opcode::SMSG_SHOWTAXINODES] = [this](network::Packet& packet) { handleShowTaxiNodes(packet); };
    table[Opcode::SMSG_ACTIVATETAXIREPLY] = [this](network::Packet& packet) { handleActivateTaxiReply(packet); };

    // MSG_MOVE_* relay (other player movement)
    for (auto op : { Opcode::MSG_MOVE_START_FORWARD, Opcode::MSG_MOVE_START_BACKWARD,
                     Opcode::MSG_MOVE_STOP, Opcode::MSG_MOVE_START_STRAFE_LEFT,
                     Opcode::MSG_MOVE_START_STRAFE_RIGHT, Opcode::MSG_MOVE_STOP_STRAFE,
                     Opcode::MSG_MOVE_JUMP, Opcode::MSG_MOVE_START_TURN_LEFT,
                     Opcode::MSG_MOVE_START_TURN_RIGHT, Opcode::MSG_MOVE_STOP_TURN,
                     Opcode::MSG_MOVE_SET_FACING, Opcode::MSG_MOVE_FALL_LAND,
                     Opcode::MSG_MOVE_HEARTBEAT, Opcode::MSG_MOVE_START_SWIM,
                     Opcode::MSG_MOVE_STOP_SWIM, Opcode::MSG_MOVE_SET_WALK_MODE,
                     Opcode::MSG_MOVE_SET_RUN_MODE, Opcode::MSG_MOVE_START_PITCH_UP,
                     Opcode::MSG_MOVE_START_PITCH_DOWN, Opcode::MSG_MOVE_STOP_PITCH,
                     Opcode::MSG_MOVE_START_ASCEND, Opcode::MSG_MOVE_STOP_ASCEND,
                     Opcode::MSG_MOVE_START_DESCEND, Opcode::MSG_MOVE_SET_PITCH,
                     Opcode::MSG_MOVE_GRAVITY_CHNG, Opcode::MSG_MOVE_UPDATE_CAN_FLY,
                     Opcode::MSG_MOVE_UPDATE_CAN_TRANSITION_BETWEEN_SWIM_AND_FLY,
                     // The three that were left out of this list while their
                     // siblings were in it. AzerothCore answers a force-move
                     // ack by broadcasting the mover's movement info to
                     // everyone but the mover - MiscHandler's switch turns
                     // CMSG_MOVE_HOVER_ACK into MSG_MOVE_HOVER and so on - so
                     // these carry another player's position and flags at the
                     // moment they start hovering, feather-falling or walking
                     // on water, and dropping them left that player where they
                     // were last seen until their next heartbeat.
                     Opcode::MSG_MOVE_HOVER, Opcode::MSG_MOVE_FEATHER_FALL,
                     Opcode::MSG_MOVE_WATER_WALK,
                     Opcode::MSG_MOVE_ROOT, Opcode::MSG_MOVE_UNROOT,
                     Opcode::MSG_MOVE_KNOCK_BACK }) {
        table[op] = [this](network::Packet& packet) {
            if (owner_.getState() == WorldState::IN_WORLD) handleOtherPlayerMovement(packet);
        };
    }

    // MSG_MOVE_SET_*_SPEED relay
    for (auto op : { Opcode::MSG_MOVE_SET_RUN_SPEED, Opcode::MSG_MOVE_SET_RUN_BACK_SPEED,
                     Opcode::MSG_MOVE_SET_WALK_SPEED, Opcode::MSG_MOVE_SET_SWIM_SPEED,
                     Opcode::MSG_MOVE_SET_SWIM_BACK_SPEED, Opcode::MSG_MOVE_SET_FLIGHT_SPEED,
                     Opcode::MSG_MOVE_SET_FLIGHT_BACK_SPEED, Opcode::MSG_MOVE_SET_TURN_RATE }) {
        table[op] = [this](network::Packet& packet) {
            if (owner_.getState() == WorldState::IN_WORLD) handleMoveSetSpeed(packet);
        };
    }

    // ---- Client control & spline speed/flag changes ----

    // Client control update
    table[Opcode::SMSG_CLIENT_CONTROL_UPDATE] = [this](network::Packet& packet) {
        handleClientControlUpdate(packet);
    };

    // Spline move flag changes for other units (unroot/water_walk)
    // Spline root/unroot. CMaNGOS Unit::SendMoveRoot uses these instead of
    // SMSG_FORCE_MOVE_(UN)ROOT while the server, not the client, moves the
    // unit - including the local player while feared, confused or charmed.
    // Big Bad Wolf (Karazhan): Wide Swipe 30761 stuns (FORCE_MOVE_ROOT),
    // Terrifying Howl 30752 fears before the stun ends, and the stun's end
    // then arrives as SMSG_SPLINE_MOVE_UNROOT for the player's own guid.
    // Ignoring it left the character rooted after the fear until the next
    // forced unroot (39 s on pair 5). No acknowledgement is sent for these.
    for (auto [op, rooted] : {std::pair{Opcode::SMSG_SPLINE_MOVE_ROOT, true},
                              std::pair{Opcode::SMSG_SPLINE_MOVE_UNROOT, false}}) {
        table[op] = [this, rooted](network::Packet& packet) {
            if (!packet.hasRemaining(1)) return;
            const uint64_t guid = packet.readPackedGuid();
            constexpr uint32_t kRoot = static_cast<uint32_t>(MovementFlags::ROOT);
            if (guid != owner_.getPlayerGuid()) {
                // Another unit: kept with its other spline-synthesised flags
                // (unitMoveFlagsCallback), as a create block's flags are.
                if (guid != 0 && owner_.unitMoveFlagsCallbackRef())
                    owner_.unitMoveFlagsCallbackRef()(guid, rooted ? kRoot : 0u, kRoot);
                return;
            }
            LOG_INFO(rooted ? "SMSG_SPLINE_MOVE_ROOT" : "SMSG_SPLINE_MOVE_UNROOT", " for the player");
            if (rooted) movementInfo.flags |= static_cast<uint32_t>(MovementFlags::ROOT);
            else movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::ROOT);
        };
    }
    table[Opcode::SMSG_SPLINE_MOVE_UNSET_FLYING] = [this](network::Packet& packet) {
        // PackedGuid + synthesised move-flags=0 → clears flying animation.
        if (!packet.hasRemaining(1)) return;
        uint64_t guid = packet.readPackedGuid();
        if (guid == 0 || guid == owner_.getPlayerGuid() || !owner_.unitMoveFlagsCallbackRef()) return;
        // Only the flying bits: this opcode says nothing about walking or
        // swimming.
        owner_.unitMoveFlagsCallbackRef()(
            guid, 0u,
            static_cast<uint32_t>(MovementFlags::CAN_FLY) |
                static_cast<uint32_t>(MovementFlags::FLYING));
    };

    // Remaining spline speed opcodes - same factory as above.
    table[Opcode::SMSG_SPLINE_SET_FLIGHT_SPEED]      = makeSplineSpeedHandler(&MovementHandler::serverFlightSpeed_);
    table[Opcode::SMSG_SPLINE_SET_FLIGHT_BACK_SPEED]  = makeSplineSpeedHandler(&MovementHandler::serverFlightBackSpeed_);
    table[Opcode::SMSG_SPLINE_SET_SWIM_BACK_SPEED]    = makeSplineSpeedHandler(&MovementHandler::serverSwimBackSpeed_);
    table[Opcode::SMSG_SPLINE_SET_WALK_SPEED]          = makeSplineSpeedHandler(&MovementHandler::serverWalkSpeed_);
    table[Opcode::SMSG_SPLINE_SET_TURN_RATE]           = makeSplineSpeedHandler(&MovementHandler::serverTurnRate_);
    // Pitch rate not stored locally - consume packet to keep stream aligned.
    table[Opcode::SMSG_SPLINE_SET_PITCH_RATE] = [](network::Packet& packet) { packet.skipAll(); };

    // ---- Player movement flag changes (server-pushed) ----
    table[Opcode::SMSG_MOVE_GRAVITY_DISABLE] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "GRAVITY_DISABLE", Opcode::CMSG_MOVE_GRAVITY_DISABLE_ACK,
            static_cast<uint32_t>(MovementFlags::LEVITATING), true);
    };
    table[Opcode::SMSG_MOVE_GRAVITY_ENABLE] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "GRAVITY_ENABLE", Opcode::CMSG_MOVE_GRAVITY_ENABLE_ACK,
            static_cast<uint32_t>(MovementFlags::LEVITATING), false);
    };
    table[Opcode::SMSG_MOVE_LAND_WALK] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "LAND_WALK", Opcode::CMSG_MOVE_WATER_WALK_ACK,
            static_cast<uint32_t>(MovementFlags::WATER_WALK), false);
    };
    table[Opcode::SMSG_MOVE_NORMAL_FALL] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "NORMAL_FALL", Opcode::CMSG_MOVE_FEATHER_FALL_ACK,
            static_cast<uint32_t>(MovementFlags::FEATHER_FALL), false);
    };
    table[Opcode::SMSG_MOVE_SET_CAN_TRANSITION_BETWEEN_SWIM_AND_FLY] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "SET_CAN_TRANSITION_SWIM_FLY",
            Opcode::CMSG_MOVE_SET_CAN_TRANSITION_BETWEEN_SWIM_AND_FLY_ACK, 0, true);
    };
    table[Opcode::SMSG_MOVE_UNSET_CAN_TRANSITION_BETWEEN_SWIM_AND_FLY] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "UNSET_CAN_TRANSITION_SWIM_FLY",
            Opcode::CMSG_MOVE_SET_CAN_TRANSITION_BETWEEN_SWIM_AND_FLY_ACK, 0, false);
    };
    table[Opcode::SMSG_MOVE_SET_COLLISION_HGT] = [this](network::Packet& packet) {
        handleMoveSetCollisionHeight(packet);
    };
    table[Opcode::SMSG_MOVE_SET_FLIGHT] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "SET_FLIGHT", Opcode::CMSG_MOVE_FLIGHT_ACK,
            static_cast<uint32_t>(MovementFlags::FLYING), true);
    };
    table[Opcode::SMSG_MOVE_UNSET_FLIGHT] = [this](network::Packet& packet) {
        handleForceMoveFlagChange(packet, "UNSET_FLIGHT", Opcode::CMSG_MOVE_FLIGHT_ACK,
            static_cast<uint32_t>(MovementFlags::FLYING), false);
    };
}

// ============================================================
// handleClientControlUpdate
// ============================================================

void MovementHandler::handleClientControlUpdate(network::Packet& packet) {
    // PackedGuid + uint8 allowMovement.
    //
    // Through readPackedGuid rather than the byte loop that used to be written
    // out here. It decoded correctly, but it was a second copy of the packed
    // guid rule, and the layout sweep - which reads the widths a handler asks
    // for - saw a handler taking a uint8 where the server writes a guid and
    // called it a misparse. A second copy of a wire rule costs that twice
    // over: it can drift, and it hides the handler from the check.
    if (!packet.hasFullPackedGuid()) {
        LOG_WARNING("SMSG_CLIENT_CONTROL_UPDATE malformed (truncated packed guid)");
        packet.skipAll();
        return;
    }
    const uint64_t controlGuid = packet.readPackedGuid();
    if (!packet.hasRemaining(1)) {
        LOG_WARNING("SMSG_CLIENT_CONTROL_UPDATE too short: ", packet.getSize(), " bytes");
        return;
    }
    bool allowMovement = (packet.readUInt8() != 0);
    LOG_INFO("SMSG_CLIENT_CONTROL_UPDATE guid=0x", std::hex, controlGuid, std::dec, " allow=", allowMovement ? 1 : 0);
    if (controlGuid != 0 && controlGuid != owner_.getPlayerGuid()) {
        // Unit::TakePossessOf grants the possessed unit to the charmer's
        // client (Player::UpdateClientControl), and takes it back on release.
        if (allowMovement) clientControlledUnit_ = controlGuid;
        else if (clientControlledUnit_ == controlGuid) clientControlledUnit_ = 0;
        return;
    }
    if (controlGuid == 0 || controlGuid == owner_.getPlayerGuid()) {
        bool changed = (serverMovementAllowed_ != allowMovement);
        serverMovementAllowed_ = allowMovement;
        if (changed && !allowMovement) {
            // Force-stop local movement immediately when server revokes control.
            // A fall of the body's own ends with it: the server places the
            // body from here on, and no landing will be reported for it.
            movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::FORWARD) |
                                    static_cast<uint32_t>(MovementFlags::BACKWARD) |
                                    static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
                                    static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
                                    static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
                                    static_cast<uint32_t>(MovementFlags::TURN_RIGHT) |
                                    static_cast<uint32_t>(MovementFlags::FALLING) |
                                    static_cast<uint32_t>(MovementFlags::PENDING_STOP) |
                                    static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP));
            fallStartMs_ = 0;
            movementInfo.jumpVelocity = 0.0f;
            movementInfo.jumpSinAngle = 0.0f;
            movementInfo.jumpCosAngle = 0.0f;
            movementInfo.jumpXYSpeed = 0.0f;
            releasePending_ = false;
            // No stop is sent from here. Build 8606, standing when Incite
            // Chaos' charm (33684) took it, sends no movement packet at all:
            // its knockback acknowledgement of the same instant was relayed by
            // the server and no stop with it (3 runs), nor any in the 0.2 s
            // before the boss' first spline (1 run). A key that was held is
            // stopped by the controller, which the server's control takes the
            // keys from (one MSG_MOVE_STOP); what build 8606 sends then is not
            // visible from outside, the server drops a held body's packets
            // once its spline has begun.
            // _experiments/20261124T231500Z.movement_collision_parity_round25 (kb.py).
            // No chat line: the original client prints nothing when control
            // is taken or given back (paired confuse capture,
            // _experiments/20261117T2245Z.player_control_loss).
            owner_.fireAddonEvent("PLAYER_CONTROL_LOST", {});
        } else if (changed && allowMovement) {
            // The body is let go; see releaseHeldBody, which the frame runs
            // once the server's last spline for it has ended.
            releasePending_ = true;
            auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
            releaseCutsSpline_ = isPlayerServerSplineActive() && self && self->isActivelyMoving();
            owner_.fireAddonEvent("PLAYER_CONTROL_GAINED", {});
        }
    }
}

// ============================================================
// Movement Timestamp
// ============================================================

void MovementHandler::setStepClockMode(bool enabled) {
    if (enabled && !stepClockMode_) {
        stepClockMs_ = std::max(movementClockNowMs(), lastMovementTimestampMs_);
        stepClockMode_ = true;
    } else if (!enabled && stepClockMode_) {
        stepClockMode_ = false;
        movementClockStart_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(stepClockMs_);
    }
}

void MovementHandler::advanceStepClockMs(uint32_t dtMs) {
    if (!stepClockMode_) setStepClockMode(true);
    stepClockMs_ += dtMs;
}

uint32_t MovementHandler::nextMovementTimestampMs() {
    if (stepClockMode_) {
        uint32_t candidate = std::max(stepClockMs_, lastMovementTimestampMs_ + 1U);
        lastMovementTimestampMs_ = candidate;
        return candidate;
    }
    auto now = std::chrono::steady_clock::now();
    uint64_t elapsed = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now - movementClockStart_).count()) + 1ULL;
    if (elapsed > std::numeric_limits<uint32_t>::max()) {
        movementClockStart_ = now;
        elapsed = 1ULL;
    }

    uint32_t candidate = static_cast<uint32_t>(elapsed);
    if (candidate <= lastMovementTimestampMs_) {
        candidate = lastMovementTimestampMs_ + 1U;
        if (candidate == 0) {
            movementClockStart_ = now;
            candidate = 1U;
        }
    }

    lastMovementTimestampMs_ = candidate;
    return candidate;
}

uint32_t MovementHandler::movementClockNowMs() const {
    if (stepClockMode_) return stepClockMs_;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - movementClockStart_).count();
    return static_cast<uint32_t>(elapsed) + 1U;
}

uint32_t MovementHandler::reserveMovementTimestampMs(uint32_t atMs) {
    const uint32_t candidate = std::max(atMs, lastMovementTimestampMs_ + 1U);
    lastMovementTimestampMs_ = candidate;
    return candidate;
}

void MovementHandler::beginFrame() {
    ++frameIndex_;
    previousFrameStartMs_ = frameStartMs_;
    frameStartMs_ = movementClockNowMs();
}

void MovementHandler::recordPhysicsSample(uint32_t timeMs) {
    PhysicsSample sample;
    sample.timeMs = timeMs;
    sample.frame = frameIndex_;
    sample.x = movementInfo.x;
    sample.y = movementInfo.y;
    sample.z = movementInfo.z;
    sample.orientation = movementInfo.orientation;
    // A second sample of the same instant (a landing reported within the
    // frame) replaces the current one; interpolation needs distinct times.
    if (sample_ && sample_->timeMs < timeMs) previousSample_ = sample_;
    else if (sample_ && sample_->timeMs > timeMs) previousSample_.reset();
    sample_ = sample;
}

const MovementHandler::PhysicsSample* MovementHandler::currentPhysicsSample() const {
    if (!sample_ || sample_->frame + 1 < frameIndex_) return nullptr;
    if (sample_->x != movementInfo.x || sample_->y != movementInfo.y ||
        sample_->z != movementInfo.z || sample_->orientation != movementInfo.orientation) {
        return nullptr;
    }
    return &*sample_;
}

bool MovementHandler::samplesHeartbeats() const {
    return sample_ && sample_->frame + 1 >= frameIndex_ &&
           !onTaxiFlight_ && !taxiMountActive_ && !taxiActivatePending_ && !taxiClientActive_;
}

void MovementHandler::applyPendingStops() {
    if (movementInfo.hasFlag(MovementFlags::PENDING_STOP)) {
        movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::FORWARD) |
                                static_cast<uint32_t>(MovementFlags::BACKWARD) |
                                static_cast<uint32_t>(MovementFlags::PENDING_STOP));
    }
    if (movementInfo.hasFlag(MovementFlags::PENDING_STRAFE_STOP)) {
        movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
                                static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
                                static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP));
    }
}

void MovementHandler::sendDueHeartbeats() {
    if (!samplesHeartbeats() || !serverMovementAllowed_ || isPlayerServerSplineActive() ||
        lastPacketTimeMs_ == 0) {
        return;
    }
    // Auto-attack keeps its own cadence in GameHandler::update.
    if (owner_.hasAutoAttackIntent() && isPreWotlk()) return;
    constexpr uint32_t kMoving =
        static_cast<uint32_t>(MovementFlags::FORWARD) |
        static_cast<uint32_t>(MovementFlags::BACKWARD) |
        static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
        static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
        static_cast<uint32_t>(MovementFlags::FALLING) |
        static_cast<uint32_t>(MovementFlags::FALLINGFAR) |
        static_cast<uint32_t>(MovementFlags::ASCENDING) |
        static_cast<uint32_t>(MovementFlags::DESCENDING);
    // Native TBC 2.4.3 (build 8606) never sends MSG_MOVE_HEARTBEAT while
    // stationary, including when standing still or LMB-orbiting on a moving
    // boat/zeppelin (verified across 100.6 s on pair 16 The Bravery and 58 s
    // on :91 Legless in Booty Bay). Server CheckAreaExploreAndOutdoor fires on
    // actual movement/facing/teleport/CMSG_MOVE_CHNG_TRANSPORT packets.
    if ((movementInfo.flags & kMoving) == 0) return;
    const uint32_t intervalMs = static_cast<uint32_t>(std::lround(moveHeartbeatInterval_ * 1000.0f));
    assert(intervalMs > 0);
    const PhysicsSample current = *sample_;
    while (lastPacketTimeMs_ + intervalMs <= current.timeMs) {
        const uint32_t dueMs = lastPacketTimeMs_ + intervalMs;
        PhysicsSample at = current;
        at.timeMs = dueMs;
        if (previousSample_ && dueMs > previousSample_->timeMs) {
            const PhysicsSample& prev = *previousSample_;
            const float t = static_cast<float>(dueMs - prev.timeMs) /
                            static_cast<float>(current.timeMs - prev.timeMs);
            at.x = prev.x + (current.x - prev.x) * t;
            at.y = prev.y + (current.y - prev.y) * t;
            at.z = prev.z + (current.z - prev.z) * t;
            at.orientation = core::coords::normalizeAngleRad(
                prev.orientation + core::coords::normalizeAngleRad(current.orientation - prev.orientation) * t);
        } else {
            // Heartbeats were not running when this one fell due (the
            // samples resumed after a gap): one heartbeat at the current
            // sample, which is a state the physics was in.
            at = current;
        }
        movementInfo.x = at.x;
        movementInfo.y = at.y;
        movementInfo.z = at.z;
        movementInfo.orientation = at.orientation;
        const uint32_t before = lastPacketTimeMs_;
        packetTimeMs_ = at.timeMs;
        sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
        packetTimeMs_.reset();
        if (lastPacketTimeMs_ == before) break;  // held back; said by sendMovement
    }
    movementInfo.x = current.x;
    movementInfo.y = current.y;
    movementInfo.z = current.z;
    movementInfo.orientation = current.orientation;
}

bool MovementHandler::restoreWorldTransferFallbackIfNearOrigin(const char* context) {
    if (!worldTransferFallbackValid_ || owner_.getCurrentMapId() != worldTransferFallbackMapId_) {
        return false;
    }
    if (!isCorruptOriginPosition(owner_.getCurrentMapId(),
                                movementInfo.x, movementInfo.y, movementInfo.z)) {
        return false;
    }

    LOG_WARNING(context,
                ": correcting near-origin map 0 position using area trigger ",
                worldTransferFallbackTriggerId_,
                " fallback canonical=(",
                worldTransferFallbackCanonicalPos_.x, ", ",
                worldTransferFallbackCanonicalPos_.y, ", ",
                worldTransferFallbackCanonicalPos_.z, ")");

    movementInfo.x = worldTransferFallbackCanonicalPos_.x;
    movementInfo.y = worldTransferFallbackCanonicalPos_.y;
    movementInfo.z = worldTransferFallbackCanonicalPos_.z;
    movementInfo.orientation = worldTransferFallbackCanonicalO_;
    movementInfo.transportGuid = 0;
    movementInfo.transportSeat = -1;
    movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::ONTRANSPORT);
    owner_.clearPlayerTransport();

    if (auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        player->setPosition(movementInfo.x, movementInfo.y, movementInfo.z, movementInfo.orientation);
    }

    return true;
}

// ============================================================
// sendMovement
// ============================================================

void MovementHandler::setFlightAirborne(bool airborne) {
    const uint32_t canFly = static_cast<uint32_t>(MovementFlags::CAN_FLY);
    const uint32_t flying = static_cast<uint32_t>(MovementFlags::FLYING);
    // Taking off needs CAN_FLY; coming down does not. SMSG_MOVE_UNSET_CAN_FLY
    // (a flying mount dismissed in the air) clears CAN_FLY first, and FLYING
    // stayed set after it: every heartbeat said 0x2000000 on the ground and
    // the server counted the player as moving.
    if (airborne && !(movementInfo.flags & canFly)) return;
    const bool now = (movementInfo.flags & flying) != 0;
    if (airborne == now) return;
    if (airborne) {
        movementInfo.flags |= flying;
        if (wireOpcode(Opcode::CMSG_MOVE_SET_FLY) != 0xFFFF) {
            sendMovement(Opcode::CMSG_MOVE_SET_FLY);
        }
        return;
    }
    // Landed. When CAN_FLY is still active, CMSG_MOVE_SET_FLY notifies the
    // server that flight ended; otherwise fall back to MSG_MOVE_HEARTBEAT.
    movementInfo.flags &= ~(flying | static_cast<uint32_t>(MovementFlags::ASCENDING) |
                            static_cast<uint32_t>(MovementFlags::DESCENDING));
    if ((movementInfo.flags & canFly) != 0 && wireOpcode(Opcode::CMSG_MOVE_SET_FLY) != 0xFFFF) {
        sendMovement(Opcode::CMSG_MOVE_SET_FLY);
    } else {
        sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
    }
}

bool MovementHandler::shouldSuppressPreWotlkSetFacing(uint32_t movementTime) const {
    if (!isPreWotlk()) return false;
    uint64_t activeWireTransportGuid = 0;
    float currentTransportLocalO = 0.0f;
    const bool onWireTransport =
        resolveActiveWireTransportLocalO(activeWireTransportGuid, currentTransportLocalO);
    float facingDelta = 0.0f;
    if (onWireTransport &&
        ((hasSentMovement_ && lastSentTransportGuid_ == activeWireTransportGuid) ||
         lastFacingSentTransportGuid_ == activeWireTransportGuid)) {
        const float refLocalO =
            (hasSentMovement_ && lastSentTransportGuid_ == activeWireTransportGuid)
                ? lastSentTransportO_
                : lastFacingSentTransportO_;
        facingDelta = core::coords::normalizeAngleRad(
            currentTransportLocalO - refLocalO);
    } else {
        const float referenceOrientation =
            hasSentMovement_ ? lastSentOrientation_ : lastFacingSentOrientation_;
        facingDelta = core::coords::normalizeAngleRad(
            movementInfo.orientation - referenceOrientation);
    }
    if (hasSentMovement_ && std::abs(facingDelta) < 0.005f) {
        return true;
    }
    const uint32_t sinceLastFacingMs =
        lastFacingSendTimeMs_ != 0 && movementTime >= lastFacingSendTimeMs_
            ? (movementTime - lastFacingSendTimeMs_)
            : std::numeric_limits<uint32_t>::max();
    return std::abs(facingDelta) < 0.02f && sinceLastFacingMs < 200U;
}

bool MovementHandler::populateWireTransportInfo() {
    bool includeTransportInWire = owner_.isOnTransport();

    if (includeTransportInWire) {
        bool transportResolved = false;
        if (owner_.getTransportManager() &&
            owner_.getTransportManager()->getTransport(owner_.playerTransportGuidRef()) != nullptr) {
            transportResolved = true;
            glm::vec3 composed = owner_.getTransportManager()->getPlayerWorldPosition(
                owner_.playerTransportGuidRef(), owner_.playerTransportOffsetRef());
            movementInfo.x = composed.x;
            movementInfo.y = composed.y;
            movementInfo.z = composed.z;
        }
        if (!transportResolved) {
            LOG_WARNING("sendMovement: transport 0x", std::hex, owner_.playerTransportGuidRef(),
                        std::dec, " not found - clearing transport state");
            includeTransportInWire = false;
            owner_.clearPlayerTransport();
        }
    }
    if (includeTransportInWire) {
        movementInfo.flags |= static_cast<uint32_t>(MovementFlags::ONTRANSPORT);
        movementInfo.transportGuid = owner_.playerTransportGuidRef();
        movementInfo.transportX = owner_.playerTransportOffsetRef().x;
        movementInfo.transportY = owner_.playerTransportOffsetRef().y;
        movementInfo.transportZ = owner_.playerTransportOffsetRef().z;
        const auto transportPathTimeMs = owner_.getTransportManager()
            ? owner_.getTransportManager()->currentTransportPathTimeMs(movementInfo.transportGuid)
            : std::nullopt;
        movementInfo.transportTime = transportPathTimeMs.value_or(movementInfo.time);
        movementInfo.transportSeat = -1;
        movementInfo.transportTime2 = movementInfo.transportTime;

        float transportYawCanonical = 0.0f;
        if (owner_.getTransportManager()) {
            if (auto* tr = owner_.getTransportManager()->getTransport(owner_.playerTransportGuidRef()); tr) {
                transportYawCanonical = tr->canonicalYawRad();
            }
        }
        movementInfo.transportO =
            core::coords::normalizeAngleRad(movementInfo.orientation - transportYawCanonical);
    } else {
        movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::ONTRANSPORT);
        movementInfo.transportGuid = 0;
        movementInfo.transportSeat = -1;
    }
    return includeTransportInWire;
}

void MovementHandler::sendMovement(Opcode opcode) {
    if (owner_.getState() != WorldState::IN_WORLD) {
        LOG_WARNING("Cannot send movement in state: ", (int)owner_.getState());
        return;
    }

    // While an authoritative server spline (such as Warrior Charge / Intercept)
    // is driving the local player, CMaNGOS drops client MSG_MOVE_* packets until
    // movespline->Finalized(), and Native 2.4.3 remains silent on the wire.
    if (isPlayerServerSplineActive()) {
        timeSinceLastMoveHeartbeat_ = 0.0f;
        return;
    }

    // Block manual movement while taxi is active/mounted, but always allow
    // stop/heartbeat opcodes so stuck states can be recovered.
    bool taxiAllowed =
        (opcode == Opcode::MSG_MOVE_HEARTBEAT) ||
        (opcode == Opcode::MSG_MOVE_STOP) ||
        (opcode == Opcode::MSG_MOVE_STOP_STRAFE) ||
        (opcode == Opcode::MSG_MOVE_STOP_TURN) ||
        (opcode == Opcode::MSG_MOVE_STOP_SWIM);
    // Held back, and said: a packet not sent leaves the server with the last
    // position it was told, while the player walks on here - so every NPC the
    // player then walks up to is out of the server's reach, and refuses in
    // silence. Once per stretch of it, not per packet.
    const char* heldReason = nullptr;
    if (!taxiAllowed) {
        if (!serverMovementAllowed_) heldReason = "the server has not given control of the character";
        else if (onTaxiFlight_) heldReason = "a taxi flight is in progress";
        else if (taxiMountActive_) heldReason = "a taxi mount is on";
        else if (owner_.resurrectPendingRef()) heldReason = "a resurrection is pending";
    }
    if (heldReason) {
        if (heldReason != movementHeldReason_) {
            movementHeldReason_ = heldReason;
            LOG_WARNING("Movement: not sent while ", heldReason,
                        " - the server keeps the last position it was told");
        }
        return;
    }

    // Strictly increasing, non-zero, and the instant the position belongs to
    // (see beginFrame). A position not written by the physics is the
    // player's position now. Restore lastMovementTimestampMs_ if an early
    // filter suppresses the packet so unsent checks never advance the wire clock.
    const uint32_t prevLastMovementTimestampMs = lastMovementTimestampMs_;
    const PhysicsSample* sample = currentPhysicsSample();
    const uint32_t movementTime =
        sameInstantAsLastPacket_ ? lastMovementTimestampMs_
        : packetTimeMs_ ? reserveMovementTimestampMs(*packetTimeMs_)
        : sample ? reserveMovementTimestampMs(sample->timeMs)
                 : nextMovementTimestampMs();
    sameInstantAsLastPacket_ = false;
    bool packetSent = false;
    struct TimestampRollbackGuard {
        uint32_t& slot;
        uint32_t saved;
        const bool& committed;
        ~TimestampRollbackGuard() {
            if (!committed) slot = saved;
        }
    } rollbackTimestamp{lastMovementTimestampMs_, prevLastMovementTimestampMs, packetSent};
    movementInfo.time = movementTime;
    if (fallStartsWithNextPacket_) {
        fallStartMs_ = movementTime;
        fallStartsWithNextPacket_ = false;
    }

    if (opcode == Opcode::MSG_MOVE_SET_FACING &&
        shouldSuppressPreWotlkSetFacing(movementTime)) {
        return;
    }

    // Track movement state transition for PLAYER_STARTED/STOPPED_MOVING events
    const uint32_t kMoveMask = static_cast<uint32_t>(MovementFlags::FORWARD) |
                               static_cast<uint32_t>(MovementFlags::BACKWARD) |
                               static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
                               static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT);
    const bool wasMoving = (movementInfo.flags & kMoveMask) != 0;

    // Cancel any timed non-channel cast, plus food/water restoration, the moment
    // the player starts moving. Other channels retain their normal behavior.
    const bool isPositionalMove =
        opcode == Opcode::MSG_MOVE_START_FORWARD  ||
        opcode == Opcode::MSG_MOVE_START_BACKWARD ||
        opcode == Opcode::MSG_MOVE_START_STRAFE_LEFT  ||
        opcode == Opcode::MSG_MOVE_START_STRAFE_RIGHT ||
        opcode == Opcode::MSG_MOVE_JUMP;
    if (owner_.isRestoring() || (owner_.isCasting() && !owner_.isChanneling())) {
        if (isPositionalMove) {
            owner_.cancelCast();
        }
    }

    // Native 2.4.3 closes world loot (corpses, chests, gather nodes) the instant
    // the player starts any translation, jump, or keyboard turn, while keeping
    // inventory-container loot (clams, lockboxes, quest bags) open while moving.
    if (owner_.isLootWindowOpen()) {
        const bool isLootClosingMove =
            isPositionalMove ||
            opcode == Opcode::MSG_MOVE_START_TURN_LEFT  ||
            opcode == Opcode::MSG_MOVE_START_TURN_RIGHT ||
            opcode == Opcode::MSG_MOVE_START_ASCEND     ||
            opcode == Opcode::MSG_MOVE_START_DESCEND;
        if (isLootClosingMove) {
            const uint64_t lootGuid = owner_.getCurrentLoot().lootGuid;
            if (lootGuid != 0) {
                const auto lootEntity = owner_.getEntityManager().getEntity(lootGuid);
                if (lootEntity && (lootEntity->getType() == ObjectType::UNIT ||
                                   lootEntity->getType() == ObjectType::CORPSE ||
                                   lootEntity->getType() == ObjectType::GAMEOBJECT)) {
                    owner_.closeLoot();
                }
            }
        }
    }

    // Native: the first direction pressed in the air after a standing jump
    // starts a 2.5 yards/s drift that way (packet horizontalSpeed 2.5,
    // angle of that direction); later directions leave it.
    const bool startsDirection =
        opcode == Opcode::MSG_MOVE_START_FORWARD || opcode == Opcode::MSG_MOVE_START_BACKWARD ||
        opcode == Opcode::MSG_MOVE_START_STRAFE_LEFT || opcode == Opcode::MSG_MOVE_START_STRAFE_RIGHT;
    const bool startsAirDrift = startsDirection && movementInfo.hasFlag(MovementFlags::FALLING) &&
                                movementInfo.jumpXYSpeed == 0.0f;

    // Update movement flags based on opcode
    switch (opcode) {
        // In the air a released direction stays set with a pending stop until
        // the landing (native: STOP 0x5001, STOP_STRAFE 0xb008, FALL_LAND 0x0);
        // pressing it again in the air clears the pending stop (START 0x1001).
        case Opcode::MSG_MOVE_START_FORWARD:
            movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::BACKWARD) |
                                    static_cast<uint32_t>(MovementFlags::PENDING_STOP));
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::FORWARD);
            break;
        case Opcode::MSG_MOVE_START_BACKWARD:
            movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::FORWARD) |
                                    static_cast<uint32_t>(MovementFlags::PENDING_STOP));
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::BACKWARD);
            break;
        case Opcode::MSG_MOVE_STOP:
            // A stop with no direction set leaves nothing pending (native,
            // control given back mid-spline: STOP 0x1000).
            if (movementInfo.hasFlag(MovementFlags::FALLING) &&
                (movementInfo.hasFlag(MovementFlags::FORWARD) ||
                 movementInfo.hasFlag(MovementFlags::BACKWARD))) {
                movementInfo.flags |= static_cast<uint32_t>(MovementFlags::PENDING_STOP);
            } else {
                movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::FORWARD) |
                                        static_cast<uint32_t>(MovementFlags::BACKWARD) |
                                        static_cast<uint32_t>(MovementFlags::PENDING_STOP));
            }
            break;
        case Opcode::MSG_MOVE_START_STRAFE_LEFT:
            movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
                                    static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP));
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::STRAFE_LEFT);
            break;
        case Opcode::MSG_MOVE_START_STRAFE_RIGHT:
            movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
                                    static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP));
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT);
            break;
        case Opcode::MSG_MOVE_STOP_STRAFE:
            if (movementInfo.hasFlag(MovementFlags::FALLING)) {
                movementInfo.flags |= static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP);
            } else {
                movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
                                        static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
                                        static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP));
            }
            break;
        case Opcode::MSG_MOVE_JUMP:
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::FALLING);
            fallStartMs_ = movementInfo.time;
            movementInfo.fallTime = 0;
            movementInfo.jumpVelocity = movementInfo.hasFlag(MovementFlags::SWIMMING) ? 9.1f : 7.96f;
            {
                const float facingRad = core::coords::canonicalToServerYaw(movementInfo.orientation);
                const float forward = (movementInfo.hasFlag(MovementFlags::FORWARD) ? 1.0f : 0.0f) -
                                      (movementInfo.hasFlag(MovementFlags::BACKWARD) ? 1.0f : 0.0f);
                const float left = (movementInfo.hasFlag(MovementFlags::STRAFE_LEFT) ? 1.0f : 0.0f) -
                                   (movementInfo.hasFlag(MovementFlags::STRAFE_RIGHT) ? 1.0f : 0.0f);
                const float length = std::hypot(forward, left);
                const float travelAngle = facingRad + (length > 0.0f ? std::atan2(left, forward) : 0.0f);
                movementInfo.jumpCosAngle = std::cos(travelAngle);
                movementInfo.jumpSinAngle = std::sin(travelAngle);
                const bool fromWater = movementInfo.hasFlag(MovementFlags::SWIMMING);
                const float speed = fromWater
                    ? (forward < 0.0f ? serverSwimBackSpeed_ : serverSwimSpeed_)
                    : movementInfo.hasFlag(MovementFlags::WALKING) ? serverWalkSpeed_ :
                    (forward < 0.0f ? serverRunBackSpeed_ : serverRunSpeed_);
                // A stationary water jump keeps the movement-mode speed; a
                // stationary jump from ground says 0 (native: horizontalSpeed
                // 0, facing angle). Directional flags decide travel in XY.
                movementInfo.jumpXYSpeed = (fromWater || length > 0.0f) ? speed : 0.0f;
            }
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::SWIMMING);
            break;
        case Opcode::MSG_MOVE_SET_WALK_MODE:
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::WALKING);
            break;
        case Opcode::MSG_MOVE_SET_RUN_MODE:
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::WALKING);
            break;
        case Opcode::MSG_MOVE_START_TURN_LEFT:
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::TURN_RIGHT);
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::TURN_LEFT);
            break;
        case Opcode::MSG_MOVE_START_TURN_RIGHT:
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::TURN_LEFT);
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::TURN_RIGHT);
            break;
        case Opcode::MSG_MOVE_STOP_TURN:
            movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
                                    static_cast<uint32_t>(MovementFlags::TURN_RIGHT));
            break;
        case Opcode::MSG_MOVE_FALL_LAND:
            // The landing carries the whole fall (native: 825 ms for a
            // standing jump) and later packets keep it until the next fall.
            if (movementInfo.hasFlag(MovementFlags::FALLING) && movementInfo.time >= fallStartMs_) {
                movementInfo.fallTime = movementInfo.time - fallStartMs_;
            }
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::FALLING);
            applyPendingStops();
            fallStartMs_ = 0;
            movementInfo.jumpVelocity = 0.0f;
            movementInfo.jumpSinAngle = 0.0f;
            movementInfo.jumpCosAngle = 0.0f;
            movementInfo.jumpXYSpeed = 0.0f;
            break;
        case Opcode::MSG_MOVE_HEARTBEAT:
            timeSinceLastMoveHeartbeat_ = 0.0f;
            break;
        case Opcode::MSG_MOVE_START_ASCEND:
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::ASCENDING);
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::DESCENDING);
            // A climb with flight allowed is a take-off, and the client is
            // the one that says so: FLYING goes out on this packet, not a
            // frame later. See setFlightAirborne for the landing.
            if (movementInfo.flags & static_cast<uint32_t>(MovementFlags::CAN_FLY)) {
                movementInfo.flags |= static_cast<uint32_t>(MovementFlags::FLYING);
            }
            break;
        case Opcode::MSG_MOVE_STOP_ASCEND:
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::ASCENDING);
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::DESCENDING);
            break;
        case Opcode::MSG_MOVE_START_SWIM:
            // The camera controller has sent this pair on every water entry
            // and exit all along; nothing here listened, so no movement packet
            // this client sends has ever carried SWIMMING. The server reads
            // pitch only when the flag is set, which is why a swimming
            // character looked flat to everyone else, and isSwimming() - which
            // reads this same word - answered no while the player swam.
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::SWIMMING);
            // Entering water ends a fall, and nothing else would: FALL_LAND is
            // sent on touching ground and a swimmer never touches it, so a
            // jump into a lake left FALLING set with fallTime still climbing.
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::FALLING);
            applyPendingStops();
            fallStartMs_ = 0;
            movementInfo.fallTime = 0;
            movementInfo.jumpVelocity = 0.0f;
            movementInfo.jumpSinAngle = 0.0f;
            movementInfo.jumpCosAngle = 0.0f;
            movementInfo.jumpXYSpeed = 0.0f;
            break;
        case Opcode::MSG_MOVE_STOP_SWIM:
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::SWIMMING);
            // Out of the water level again, so the next packet that does carry
            // a pitch - a flying mount - starts from horizontal rather than
            // from however the swimmer was last angled.
            movementInfo.pitch = 0.0f;
            break;
        case Opcode::MSG_MOVE_START_DESCEND:
            // Must set DESCENDING so outgoing movement packets carry the correct
            // flag during flight descent. Only clearing ASCENDING left the flag
            // field ambiguous (neither ascending nor descending).
            movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::ASCENDING);
            movementInfo.flags |= static_cast<uint32_t>(MovementFlags::DESCENDING);
            break;
        default:
            break;
    }

    if (startsAirDrift) {
        constexpr float kAirborneDriftSpeed = 2.5f;
        const float facingRad = core::coords::canonicalToServerYaw(movementInfo.orientation);
        const float forward = opcode == Opcode::MSG_MOVE_START_FORWARD ? 1.0f
                            : opcode == Opcode::MSG_MOVE_START_BACKWARD ? -1.0f : 0.0f;
        const float left = opcode == Opcode::MSG_MOVE_START_STRAFE_LEFT ? 1.0f
                         : opcode == Opcode::MSG_MOVE_START_STRAFE_RIGHT ? -1.0f : 0.0f;
        const float travelAngle = facingRad + std::atan2(left, forward);
        movementInfo.jumpCosAngle = std::cos(travelAngle);
        movementInfo.jumpSinAngle = std::sin(travelAngle);
        movementInfo.jumpXYSpeed = kAirborneDriftSpeed;
    }

    // Fire PLAYER_STARTED/STOPPED_MOVING on movement state transitions
    {
        const bool isMoving = (movementInfo.flags & kMoveMask) != 0;
        if (isMoving && !wasMoving && owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("PLAYER_STARTED_MOVING", {});
        else if (!isMoving && wasMoving && owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("PLAYER_STOPPED_MOVING", {});
    }

    if (opcode == Opcode::MSG_MOVE_SET_FACING) {
        lastFacingSendTimeMs_ = movementInfo.time;
        lastFacingSentOrientation_ = movementInfo.orientation;
    }

    // fallTime is the time since takeoff at the packet's instant, which is
    // the instant of its position, so the arc observers extrapolate passes
    // through it. Outside a fall native keeps the last fall's value.
    if (movementInfo.hasFlag(MovementFlags::FALLING)) {
        assert(movementInfo.time >= fallStartMs_);
        movementInfo.fallTime = movementInfo.time - fallStartMs_;
    } else {
        fallStartMs_ = 0;
    }

    if (onTaxiFlight_ || taxiMountActive_ || taxiActivatePending_ || taxiClientActive_) {
        sanitizeMovementForTaxi();
    }

    const bool includeTransportInWire = populateWireTransportInfo();

    if (opcode == Opcode::MSG_MOVE_HEARTBEAT && isClassicLikeExpansion()) {
        const bool stationaryIdle =
            !onTaxiFlight_ &&
            !taxiMountActive_ &&
            !taxiActivatePending_ &&
            !taxiClientActive_ &&
            !includeTransportInWire &&
            (movementInfo.flags & kLocomotionFlags) == 0;
        const uint32_t sinceLastHeartbeatMs =
            lastHeartbeatSendTimeMs_ != 0 && movementTime >= lastHeartbeatSendTimeMs_
                ? (movementTime - lastHeartbeatSendTimeMs_)
                : std::numeric_limits<uint32_t>::max();
        const bool unchangedState =
            std::abs(movementInfo.x - lastHeartbeatX_) < 0.01f &&
            std::abs(movementInfo.y - lastHeartbeatY_) < 0.01f &&
            std::abs(movementInfo.z - lastHeartbeatZ_) < 0.01f &&
            movementInfo.flags == lastHeartbeatFlags_ &&
            movementInfo.transportGuid == lastHeartbeatTransportGuid_;
        if (stationaryIdle && unchangedState && sinceLastHeartbeatMs < 1500U) {
            timeSinceLastMoveHeartbeat_ = 0.0f;
            return;
        }
        const uint32_t sinceLastNonHeartbeatMoveMs =
            lastNonHeartbeatMoveSendTimeMs_ != 0 && movementTime >= lastNonHeartbeatMoveSendTimeMs_
                ? (movementTime - lastNonHeartbeatMoveSendTimeMs_)
                : std::numeric_limits<uint32_t>::max();
        if (sinceLastNonHeartbeatMoveMs < 350U) {
            timeSinceLastMoveHeartbeat_ = 0.0f;
            return;
        }
    }

    // Block heartbeats from a near-origin position on Eastern Kingdoms (map 0).
    // These positions are almost certainly bugs (area trigger misfire, corrupted
    // save). Sending them tells the server the player is there, which persists
    // the bad position across sessions and creates a teleport loop.
    if (isCorruptOriginPosition(owner_.getCurrentMapId(),
                               movementInfo.x, movementInfo.y, movementInfo.z)) {
        if (!restoreWorldTransferFallbackIfNearOrigin("sendMovement")) {
            LOG_WARNING("sendMovement: BLOCKED near-origin heartbeat canonical=(",
                        movementInfo.x, ", ", movementInfo.y, ", ", movementInfo.z,
                        ") onTransport=", owner_.isOnTransport(),
                        " transportGuid=0x", std::hex, owner_.playerTransportGuidRef(), std::dec,
                        " flags=0x", std::hex, movementInfo.flags, std::dec);
            return;
        }
    }

    // Convert canonical → server coordinates for the wire
    MovementInfo wireInfo = movementInfo;
    glm::vec3 serverPos = core::coords::canonicalToServer(glm::vec3(wireInfo.x, wireInfo.y, wireInfo.z));
    wireInfo.x = serverPos.x;
    wireInfo.y = serverPos.y;
    wireInfo.z = serverPos.z;

    // Periodic position audit - log every ~60 heartbeats (~30s) to trace position drift.
    if (opcode == Opcode::MSG_MOVE_HEARTBEAT && ++heartbeatLogCount_ % 60 == 0) {
        LOG_DEBUG("HEARTBEAT #", heartbeatLogCount_, " canonical=(",
                    movementInfo.x, ",", movementInfo.y, ",", movementInfo.z,
                    ") server=(", wireInfo.x, ",", wireInfo.y, ",", wireInfo.z,
                    ") flags=0x", std::hex, movementInfo.flags, std::dec);
    }

    wireInfo.orientation = core::coords::canonicalToServerYaw(wireInfo.orientation);

    if (includeTransportInWire) {
        glm::vec3 serverTransportPos = owner_.getTransportManager()->transportLocalToServer(wireInfo.transportGuid,
            glm::vec3(wireInfo.transportX, wireInfo.transportY, wireInfo.transportZ));
        wireInfo.transportX = serverTransportPos.x;
        wireInfo.transportY = serverTransportPos.y;
        wireInfo.transportZ = serverTransportPos.z;
    }

    LOG_DEBUG("Sending movement packet: opcode=0x", std::hex,
              wireOpcode(opcode), " flags=0x", wireInfo.flags, std::dec,
              " time=", wireInfo.time,
              " position=(", wireInfo.x, ",", wireInfo.y, ",", wireInfo.z,
              ") facing=", wireInfo.orientation,
              " fallTime=", wireInfo.fallTime, " jumpVelocity=", wireInfo.jumpVelocity,
              " jumpXYSpeed=", wireInfo.jumpXYSpeed,
              (includeTransportInWire ? " ONTRANSPORT" : ""));

    // Build and send movement packet (expansion-specific format)
    auto packet = owner_.getPacketParsers()
        ? owner_.getPacketParsers()->buildMovementPacket(opcode, wireInfo, owner_.getPlayerGuid())
        : MovementPacket::build(opcode, wireInfo, owner_.getPlayerGuid());
    owner_.getSocket()->send(packet);
    packetSent = true;
    lastSentPos_ = glm::vec3(movementInfo.x, movementInfo.y, movementInfo.z);
    lastSentOrientation_ = movementInfo.orientation;
    if (includeTransportInWire) {
        lastSentTransportGuid_ = wireInfo.transportGuid;
        lastSentTransportO_ = wireInfo.transportO;
        if (opcode == Opcode::MSG_MOVE_SET_FACING) {
            lastFacingSentTransportGuid_ = wireInfo.transportGuid;
            lastFacingSentTransportO_ = wireInfo.transportO;
        }
    } else {
        lastSentTransportGuid_ = 0;
        lastSentTransportO_ = 0.0f;
        if (opcode == Opcode::MSG_MOVE_SET_FACING) {
            lastFacingSentTransportGuid_ = 0;
            lastFacingSentTransportO_ = 0.0f;
        }
    }
    hasSentMovement_ = true;
    if (movementHeldReason_) {
        LOG_WARNING("Movement: sending again (was held while ", movementHeldReason_, ")");
        movementHeldReason_ = nullptr;
    }

    lastPacketTimeMs_ = movementInfo.time;
    if (opcode == Opcode::MSG_MOVE_HEARTBEAT) {
        lastHeartbeatSendTimeMs_ = movementInfo.time;
        lastHeartbeatX_ = movementInfo.x;
        lastHeartbeatY_ = movementInfo.y;
        lastHeartbeatZ_ = movementInfo.z;
        lastHeartbeatFlags_ = movementInfo.flags;
        lastHeartbeatTransportGuid_ = movementInfo.transportGuid;
    } else {
        lastNonHeartbeatMoveSendTimeMs_ = movementInfo.time;
    }
}

// ============================================================
// sanitizeMovementForTaxi
// ============================================================

void MovementHandler::sanitizeMovementForTaxi() {
    constexpr uint32_t kClearTaxiFlags =
        static_cast<uint32_t>(MovementFlags::FORWARD) |
        static_cast<uint32_t>(MovementFlags::BACKWARD) |
        static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
        static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
        static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
        static_cast<uint32_t>(MovementFlags::TURN_RIGHT) |
        static_cast<uint32_t>(MovementFlags::PITCH_UP) |
        static_cast<uint32_t>(MovementFlags::PITCH_DOWN) |
        static_cast<uint32_t>(MovementFlags::FALLING) |
        static_cast<uint32_t>(MovementFlags::FALLINGFAR) |
        static_cast<uint32_t>(MovementFlags::SWIMMING);

    movementInfo.flags &= ~kClearTaxiFlags;
    movementInfo.fallTime = 0;
    movementInfo.jumpVelocity = 0.0f;
    movementInfo.jumpSinAngle = 0.0f;
    movementInfo.jumpCosAngle = 0.0f;
    movementInfo.jumpXYSpeed = 0.0f;
    movementInfo.pitch = 0.0f;
}

// ============================================================
// forceClearTaxiAndMovementState
// ============================================================

void MovementHandler::forceClearTaxiAndMovementState() {
    taxiActivatePending_ = false;
    taxiActivateTimer_ = 0.0f;
    taxiClientActive_ = false;
    taxiClientPath_.clear();
    taxiServerCompletionPending_ = false;
    taxiRecoverPending_ = false;
    taxiStartGrace_ = 0.0f;
    onTaxiFlight_ = false;
    playerServerSplinePendingSettle_ = false;
    playerServerSplineJustLanded_ = false;
    playerServerSplineFlags_ = 0;
    playerServerSplineId_ = 0;
    playerServerSplineFacingTarget_ = 0;
    owner_.resetSentZoneUpdate();

    const bool clearingTaxiMount = taxiMountActive_;
    if (clearingTaxiMount && owner_.mountCallbackRef()) {
        owner_.mountCallbackRef()(0);
    }
    taxiMountActive_ = false;
    // A normal mount is owned by its aura/update-field path. Do not silently
    // zero it here without firing the mount callback: that leaves the rendered
    // mount behind and reconciliation spawns a duplicate. Unstuck explicitly
    // dismounts normal mounts before calling this movement reset.
    if (clearingTaxiMount) {
        owner_.currentMountDisplayIdRef() = 0;
    }
    owner_.vehicleIdRef() = 0;
    // Death/resurrect state is intentionally NOT cleared here.
    // Previously this method reset 10 death-related fields despite being named
    // "forceClearTaxiAndMovementState", which could cancel pending resurrections
    // or clear death state on taxi dismount. Death state is managed by
    // entity_controller (markPlayerDead) and the resurrect packet handlers.

    movementInfo.flags = 0;
    movementInfo.flags2 = 0;
    movementInfo.transportGuid = 0;
    owner_.clearPlayerTransport();

    if (owner_.getSocket() && owner_.getState() == WorldState::IN_WORLD) {
        sendMovement(Opcode::MSG_MOVE_STOP);
        sendMovement(Opcode::MSG_MOVE_STOP_STRAFE);
        sendMovement(Opcode::MSG_MOVE_STOP_TURN);
        sendMovement(Opcode::MSG_MOVE_STOP_SWIM);
        sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
    }

    LOG_INFO("Force-cleared taxi/movement state");
}

// ============================================================
// setPosition / setOrientation
// ============================================================

void MovementHandler::setPosition(float x, float y, float z) {
    movementInfo.x = x;
    movementInfo.y = y;
    movementInfo.z = z;
    // The player's own entity goes with it. The server never echoes the
    // player's movement back, so nothing else moved it: it stayed where the
    // player logged in, landed or was teleported, and every distance measured
    // from it - range on the action bar, IsSpellInRange, interact distance,
    // tab targeting - was measured from there.
    //
    // Not during a client taxi flight, where the flight simulation moves the
    // entity and the character is placed from it.
    if (taxiClientActive_ || onTaxiFlight_) return;
    // Nor while the server holds the character or an authoritative server
    // spline (such as Charge / Intercept) is actively interpolating the entity.
    if (!serverMovementAllowed_ || isPlayerServerSplineActive()) return;
    if (auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        const bool hadSplinePos = player->hasServerSplinePosition();
        const uint32_t splineFlags = player->serverSplineFlags();
        player->setPosition(x, y, z, movementInfo.orientation);
        if (hadSplinePos) {
            player->markServerSplinePosition(splineFlags);
        }
    }
}

bool MovementHandler::isPlayerServerSplineActive() const {
    if (!playerServerSplinePendingSettle_) return false;
    auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    return self && self->isServerSplineActive();
}

bool MovementHandler::resolveActiveWireTransportLocalO(
    uint64_t& outGuid, float& outLocalO) const {
    outGuid = 0;
    outLocalO = 0.0f;
    if (!owner_.isOnTransport() || !owner_.getTransportManager()) return false;
    const uint64_t tGuid = owner_.playerTransportGuidRef();
    const auto* tr = owner_.getTransportManager()->getTransport(tGuid);
    if (!tr) return false;
    outGuid = tGuid;
    outLocalO = core::coords::normalizeAngleRad(
        movementInfo.orientation - tr->canonicalYawRad());
    return true;
}

std::optional<float> MovementHandler::unsentFacingDeltaRad() const {
    if (!hasSentMovement_) return std::nullopt;
    uint64_t wireTransportGuid = 0;
    float currentLocalO = 0.0f;
    if (resolveActiveWireTransportLocalO(wireTransportGuid, currentLocalO)) {
        if (lastSentTransportGuid_ == wireTransportGuid) {
            return core::coords::normalizeAngleRad(currentLocalO - lastSentTransportO_);
        }
        return 0.0f;
    }
    return core::coords::normalizeAngleRad(movementInfo.orientation - lastSentOrientation_);
}

void MovementHandler::commitTransportArrival(const glm::vec3& canonicalPos,
                                             float canonicalYaw,
                                             uint64_t transportGuid,
                                             float localTransportO) {
    movementInfo.x = canonicalPos.x;
    movementInfo.y = canonicalPos.y;
    movementInfo.z = canonicalPos.z;
    movementInfo.orientation = canonicalYaw;
    movementInfo.transportGuid = transportGuid;
    movementInfo.transportO = localTransportO;
    lastSentPos_ = canonicalPos;
    lastSentOrientation_ = canonicalYaw;
    lastFacingSentOrientation_ = canonicalYaw;
    lastSentTransportGuid_ = transportGuid;
    lastSentTransportO_ = localTransportO;
    lastFacingSentTransportGuid_ = transportGuid;
    lastFacingSentTransportO_ = localTransportO;
    hasSentMovement_ = true;
    lastHeartbeatX_ = canonicalPos.x;
    lastHeartbeatY_ = canonicalPos.y;
    lastHeartbeatZ_ = canonicalPos.z;
    lastHeartbeatFlags_ = movementInfo.flags;
    lastHeartbeatTransportGuid_ = transportGuid;
    lastHeartbeatSendTimeMs_ = movementClockNowMs();
    timeSinceLastMoveHeartbeat_ = 0.0f;
    if (sample_) {
        sample_->x = canonicalPos.x;
        sample_->y = canonicalPos.y;
        sample_->z = canonicalPos.z;
        sample_->orientation = canonicalYaw;
    }
    previousSample_.reset();
}

void MovementHandler::commitServerSplineArrival(const glm::vec3& canonicalPos, float canonicalYaw) {
    movementInfo.x = canonicalPos.x;
    movementInfo.y = canonicalPos.y;
    movementInfo.z = canonicalPos.z;
    movementInfo.orientation = canonicalYaw;
    lastSentPos_ = canonicalPos;
    lastSentOrientation_ = canonicalYaw;
    lastFacingSentOrientation_ = canonicalYaw;
    lastSentTransportGuid_ = 0;
    lastSentTransportO_ = 0.0f;
    lastFacingSentTransportGuid_ = 0;
    lastFacingSentTransportO_ = 0.0f;
    hasSentMovement_ = true;
    lastHeartbeatX_ = canonicalPos.x;
    lastHeartbeatY_ = canonicalPos.y;
    lastHeartbeatZ_ = canonicalPos.z;
    lastHeartbeatFlags_ = movementInfo.flags;
    lastHeartbeatTransportGuid_ = movementInfo.transportGuid;
    lastHeartbeatSendTimeMs_ = movementClockNowMs();
    timeSinceLastMoveHeartbeat_ = 0.0f;
    sample_.reset();
    previousSample_.reset();
}

bool MovementHandler::consumePlayerServerSplineLanding(uint32_t& outSplineFlags) {
    if (!playerServerSplineJustLanded_) return false;
    playerServerSplineJustLanded_ = false;
    outSplineFlags = playerServerSplineFlags_;
    return true;
}

void MovementHandler::syncPlayerServerSpline() {
    auto& mgr = owner_.getEntityManager();
    for (const auto& [guid, entity] : mgr.getEntities()) {
        (void)guid;
        if (!entity) continue;
        uint64_t faceGuid = 0;
        if (entity->isServerSplineActive()) {
            faceGuid = entity->splineFacingTargetGuid();
        } else {
            faceGuid = entity->consumeSplineArrivalTargetGuid();
        }
        if (faceGuid == 0) continue;
        if (auto target = mgr.getEntity(faceGuid)) {
            const float dx = target->getX() - entity->getX();
            const float dy = target->getY() - entity->getY();
            if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f) {
                entity->setOrientation(std::atan2(-dy, dx));
            }
        }
    }

    if (!playerServerSplinePendingSettle_) return;
    auto self = mgr.getEntity(owner_.getPlayerGuid());
    if (!self) {
        playerServerSplinePendingSettle_ = false;
        playerServerSplineJustLanded_ = false;
        return;
    }

    if (self->isServerSplineActive()) {
        movementInfo.x = self->getX();
        movementInfo.y = self->getY();
        movementInfo.z = self->getZ();
        movementInfo.orientation = self->getOrientation();
        timeSinceLastMoveHeartbeat_ = 0.0f;
        return;
    }

    if (playerServerSplineFacingTarget_ != 0) {
        if (auto target = mgr.getEntity(playerServerSplineFacingTarget_)) {
            const float dx = target->getX() - self->getX();
            const float dy = target->getY() - self->getY();
            if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f) {
                self->setOrientation(std::atan2(-dy, dx));
            }
        }
    }

    playerServerSplinePendingSettle_ = false;
    playerServerSplineJustLanded_ = true;
    const uint32_t doneSplineId = playerServerSplineId_;
    playerServerSplineId_ = 0;
    commitServerSplineArrival(glm::vec3(self->getX(), self->getY(), self->getZ()),
                              self->getOrientation());
    sendSplineDone(doneSplineId);
}

void MovementHandler::sendSplineDone(uint32_t splineId) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    const uint16_t wireOp = wireOpcode(Opcode::CMSG_MOVE_SPLINE_DONE);
    if (wireOp == 0xFFFF) return;

    MovementInfo wireInfo = movementInfo;
    wireInfo.time = movementClockNowMs();
    glm::vec3 serverPos = core::coords::canonicalToServer(
        glm::vec3(movementInfo.x, movementInfo.y, movementInfo.z));
    wireInfo.x = serverPos.x;
    wireInfo.y = serverPos.y;
    wireInfo.z = serverPos.z;
    wireInfo.orientation = core::coords::canonicalToServerYaw(movementInfo.orientation);

    auto packet = owner_.getPacketParsers()
        ? owner_.getPacketParsers()->buildMovementPacket(
              Opcode::CMSG_MOVE_SPLINE_DONE, wireInfo, owner_.getPlayerGuid())
        : MovementPacket::build(
              Opcode::CMSG_MOVE_SPLINE_DONE, wireInfo, owner_.getPlayerGuid());
    packet.writeUInt32(splineId);
    owner_.getSocket()->send(packet);
    LOG_DEBUG("Sent CMSG_MOVE_SPLINE_DONE: splineId=", splineId);
}

void MovementHandler::handleFlightSplineSync(network::Packet& packet) {
    // CMaNGOS-TBC Unit::SendFlightSplineSync: float elapsedFraction + ObjectGuid(u64).
    // WotLK 3.3.5a: float elapsedFraction + PackedGuid.
    if (!packet.hasRemaining(5)) {
        packet.skipAll();
        return;
    }
    const float elapsedFraction = packet.readFloat();
    uint64_t guid = 0;
    if (isPreWotlk()) {
        if (!packet.hasRemaining(8)) {
            packet.skipAll();
            return;
        }
        guid = packet.readUInt64();
    } else {
        if (!packet.hasFullPackedGuid()) {
            packet.skipAll();
            return;
        }
        guid = packet.readPackedGuid();
    }
    packet.skipAll();
    if (guid == 0 || !std::isfinite(elapsedFraction)) return;
    if (auto entity = owner_.getEntityManager().getEntity(guid)) {
        entity->syncSplineProgress(elapsedFraction);
    }
}

void MovementHandler::setOrientation(float orientation) {
    movementInfo.orientation = orientation;
}

// ============================================================
// dismount
// ============================================================

void MovementHandler::dismount() {
    if (!owner_.getSocket()) return;
    // Not mounted, nothing is sent: native 2.4.3 /dismount on foot is silent,
    // where the server answers CMSG_CANCEL_MOUNT_AURA with "You're not
    // mounted so you can't dismount."
    if (owner_.currentMountDisplayIdRef() == 0 && !taxiMountActive_) {
        LOG_INFO("Dismount: not mounted, nothing sent");
        return;
    }
    // The player's mount field goes on reading its old value for a few frames
    // after the request goes out. Believing it re-mounts the player behind their
    // back, and that stale value then makes the server's own SMSG_DISMOUNT look
    // transient and get thrown away - the mount blinked off, back on, and off
    // again over about two hundred milliseconds, with the character caught
    // holding the seated rider pose in between.
    constexpr float kDismountGraceSeconds = 1.5f;
    dismountGraceRemaining_ = kDismountGraceSeconds;
    uint32_t savedMountAura = owner_.mountAuraSpellIdRef();
    if (owner_.currentMountDisplayIdRef() != 0 || taxiMountActive_) {
        if (owner_.mountCallbackRef()) {
            owner_.mountCallbackRef()(0);
        }
        owner_.currentMountDisplayIdRef() = 0;
        taxiMountActive_ = false;
        owner_.mountAuraSpellIdRef() = 0;
        LOG_INFO("Dismount: cleared local mount state, onTaxiFlight=", onTaxiFlight_);
    }
    uint16_t cancelMountWire = wireOpcode(Opcode::CMSG_CANCEL_MOUNT_AURA);
    if (cancelMountWire != 0xFFFF) {
        network::Packet pkt(cancelMountWire);
        owner_.getSocket()->send(pkt);
        LOG_INFO("Sent CMSG_CANCEL_MOUNT_AURA");
    } else if (savedMountAura != 0) {
        auto pkt = CancelAuraPacket::build(savedMountAura);
        owner_.getSocket()->send(pkt);
        LOG_INFO("Sent CMSG_CANCEL_AURA (mount spell ", savedMountAura, ") - Classic fallback");
    } else {
        for (const auto& a : owner_.getPlayerAuras()) {
            if (!a.isEmpty() && a.maxDurationMs < 0 && a.casterGuid == owner_.getPlayerGuid()) {
                auto pkt = CancelAuraPacket::build(a.spellId);
                owner_.getSocket()->send(pkt);
                LOG_INFO("Sent CMSG_CANCEL_AURA (spell ", a.spellId, ") - brute force dismount");
            }
        }
    }
}

// ============================================================
// Force Speed / Root / Flag Change Handlers
// ============================================================

// Shared force-ACK packet builder. All server-forced movement changes (speed,
// root, flag, collision-height, knockback) require the same ACK structure:
// GUID + counter + movement payload with server-space coordinates. Centralised
// here so transport coordinate conversion can't diverge between handlers.
network::Packet MovementHandler::buildForceAck(Opcode ackOpcode, uint32_t counter) {
    network::Packet ack(wireOpcode(ackOpcode));
    const uint64_t moverGuid =
        clientControlledUnit_ != 0 ? clientControlledUnit_ : owner_.getPlayerGuid();
    const bool legacyGuid =
        isActiveExpansion("classic") || isActiveExpansion("tbc") || isActiveExpansion("turtle");
    if (legacyGuid) {
        ack.writeUInt64(moverGuid);
    } else {
        ack.writePackedGuid(moverGuid);
    }
    ack.writeUInt32(counter);

    MovementInfo wire = movementInfo;
    const PhysicsSample* sample = currentPhysicsSample();
    wire.time = sample ? reserveMovementTimestampMs(sample->timeMs) : nextMovementTimestampMs();
    if (wire.hasFlag(MovementFlags::ONTRANSPORT)) {
        wire.transportTime = wire.time;
        wire.transportTime2 = wire.time;
    }
    glm::vec3 serverPos = core::coords::canonicalToServer(glm::vec3(wire.x, wire.y, wire.z));
    wire.x = serverPos.x;
    wire.y = serverPos.y;
    wire.z = serverPos.z;
    wire.orientation = core::coords::canonicalToServerYaw(wire.orientation);
    if (wire.hasFlag(MovementFlags::ONTRANSPORT)) {
        glm::vec3 serverTransport =
            owner_.getTransportManager()->transportLocalToServer(wire.transportGuid,
                glm::vec3(wire.transportX, wire.transportY, wire.transportZ));
        wire.transportX = serverTransport.x;
        wire.transportY = serverTransport.y;
        wire.transportZ = serverTransport.z;
    }
    if (owner_.getPacketParsers()) {
        owner_.getPacketParsers()->writeMovementPayload(ack, wire);
    } else {
        MovementPacket::writeMovementPayload(ack, wire);
    }
    LOG_DEBUG("Sending movement ack: opcode=0x", std::hex, wireOpcode(ackOpcode),
              " flags=0x", wire.flags, std::dec, " counter=", counter, " time=", wire.time,
              " fallTime=", wire.fallTime);
    return ack;
}

// Forced movement orders (speed, root, water walk/feather fall/hover/fly,
// knockback, collision height) carry a full 8-byte guid only on classic-era
// servers; CMaNGOS-TBC writes GetPackGUID() for every one of them
// (Unit.cpp SendMoveRoot, SetCanFly/SetHover, MovementHandler.cpp knockback).
// Reading 8 bytes on TBC dropped the 6-byte SMSG_FORCE_MOVE_ROOT, so a stunned
// or slept player kept moving and the server never got the ack.
static bool forcedMoveGuidIsFull() {
    return isActiveExpansion("classic") || isActiveExpansion("turtle");
}

void MovementHandler::handleForceSpeedChange(network::Packet& packet, const char* name,
                                              Opcode ackOpcode, float* speedStorage) {
    const bool legacyGuid = forcedMoveGuidIsFull();
    if (legacyGuid ? !packet.hasRemaining(8) : !packet.hasFullPackedGuid()) {
        LOG_WARNING("SMSG_FORCE_", name, "_CHANGE malformed (truncated guid)");
        packet.skipAll();
        return;
    }
    uint64_t guid = legacyGuid
        ? packet.readUInt64() : packet.readPackedGuid();

    // TBC 2.1+ adds a tracking byte only to forced run-speed changes.
    const bool hasRunSpeedByte =
        !legacyGuid && ackOpcode == Opcode::CMSG_FORCE_RUN_SPEED_CHANGE_ACK;
    const size_t minPayloadBytes = 4u + (hasRunSpeedByte ? 1u : 0u) + 4u;
    if (!packet.hasRemaining(minPayloadBytes)) {
        LOG_WARNING("SMSG_FORCE_", name, "_CHANGE too short: remaining=", packet.getRemainingSize());
        packet.skipAll();
        return;
    }
    uint32_t counter = packet.readUInt32();
    if (hasRunSpeedByte) {
        packet.readUInt8();
    }
    float newSpeed = packet.readFloat();

    LOG_INFO("SMSG_FORCE_", name, "_CHANGE: guid=0x", std::hex, guid, std::dec,
             " counter=", counter, " speed=", newSpeed);

    const uint64_t moverGuid =
        clientControlledUnit_ != 0 ? clientControlledUnit_ : owner_.getPlayerGuid();
    if (guid == 0 || guid != moverGuid) return;

    // Validate BEFORE sending ACK - reject NaN/Inf/negative values, but accept all
    // finite non-negative server speeds (e.g. 1% slow walk 0.025, 0.0 freeze, or
    // GM .modify aspeed > 100) so the order counter is always acknowledged.
    if (!std::isfinite(newSpeed) || newSpeed < 0.0f) {
        LOG_WARNING("Ignoring invalid ", name, " speed: ", newSpeed);
        return;
    }

    if (owner_.getSocket() && wireOpcode(ackOpcode) != 0xFFFF) {
        auto ack = buildForceAck(ackOpcode, counter);
        ack.writeFloat(newSpeed);
        owner_.getSocket()->send(ack);
    }

    if (speedStorage && guid == owner_.getPlayerGuid()) *speedStorage = newSpeed;
}

void MovementHandler::handleForceRunSpeedChange(network::Packet& packet) {
    // A speed change is not a dismount signal. Mount ownership is updated by
    // SMSG_DISMOUNT / UNIT_FIELD_MOUNTDISPLAYID instead.
    handleForceSpeedChange(packet, "RUN_SPEED", Opcode::CMSG_FORCE_RUN_SPEED_CHANGE_ACK, &serverRunSpeed_);
}

void MovementHandler::handleForceMoveRootState(network::Packet& packet, bool rooted) {
    const bool rootTbc = forcedMoveGuidIsFull();
    if (rootTbc ? !packet.hasRemaining(8) : !packet.hasFullPackedGuid()) {
        packet.skipAll();
        return;
    }
    uint64_t guid = rootTbc
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(4)) return;
    uint32_t counter = packet.readUInt32();

    LOG_INFO(rooted ? "SMSG_FORCE_MOVE_ROOT" : "SMSG_FORCE_MOVE_UNROOT",
             ": guid=0x", std::hex, guid, std::dec, " counter=", counter);

    const uint64_t moverGuid =
        clientControlledUnit_ != 0 ? clientControlledUnit_ : owner_.getPlayerGuid();
    if (guid == 0 || guid != moverGuid) return;

    ReleasedFall released = ReleasedFall::None;
    if (rooted) {
        // CMaNGOS WorldSession::VerifyMovementInfo rejects CMSG_FORCE_MOVE_ROOT_ACK
        // if MOVEFLAG_ROOT is sent alongside MOVEFLAG_MASK_MOVING.
        constexpr uint32_t kClearOnRoot =
            static_cast<uint32_t>(MovementFlags::FORWARD) |
            static_cast<uint32_t>(MovementFlags::BACKWARD) |
            static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
            static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
            static_cast<uint32_t>(MovementFlags::PITCH_UP) |
            static_cast<uint32_t>(MovementFlags::PITCH_DOWN) |
            static_cast<uint32_t>(MovementFlags::PENDING_STOP) |
            static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP);
        movementInfo.flags &= ~kClearOnRoot;
        movementInfo.flags |= static_cast<uint32_t>(MovementFlags::ROOT);
    } else {
        movementInfo.flags &= ~static_cast<uint32_t>(MovementFlags::ROOT);
        // Build 8606 answers every unroot as a body let go: the
        // acknowledgement (relayed as MSG_MOVE_UNROOT) says falling, flags
        // 0x1000, and MSG_MOVE_FALL_LAND with flags 0 follows within a
        // millisecond where it stands on ground (21 unroots of 21, stuns in
        // the Shadow Labyrinth refectory;
        // _experiments/20261124T202000Z.movement_collision_parity_round24).
        if (guid == owner_.getPlayerGuid() && serverMovementAllowed_) released = beginReleasedFall();
    }

    if (!owner_.getSocket()) return;
    Opcode ackOp = rooted ? Opcode::CMSG_FORCE_MOVE_ROOT_ACK : Opcode::CMSG_FORCE_MOVE_UNROOT_ACK;
    if (wireOpcode(ackOp) == 0xFFFF) return;
    owner_.getSocket()->send(buildForceAck(ackOp, counter));
    if (released != ReleasedFall::None) {
        fallStartMs_ = lastMovementTimestampMs_;
        fallStartsWithNextPacket_ = false;
        if (released == ReleasedFall::OnGround) sendLandingOfSameInstant();
    }
}

// The landing of a fall that begins and ends where the body stands carries the
// time of the packet that announced the fall, and fall time 0: build 8606's
// unroot acknowledgement and its MSG_MOVE_FALL_LAND, and its heartbeat and
// landing when control comes back, have one timestamp (time=871589 twice,
// time=1959663 twice, time=2182998 twice; every pair recorded in
// _experiments/20261124T231500Z.movement_collision_parity_round25/kb).
void MovementHandler::sendLandingOfSameInstant() {
    sameInstantAsLastPacket_ = true;
    owner_.sendMovement(Opcode::MSG_MOVE_FALL_LAND);
    sameInstantAsLastPacket_ = false;
}

// The server let go of the player's body (root lifted, control given back):
// from the packet that says so it is falling. Where it stands on ground the
// caller sends the landing right behind that packet; in the air the camera
// controller reports the landing when it comes. Not for a body that swims,
// flies, rides a taxi or is in the air already.
MovementHandler::ReleasedFall MovementHandler::beginReleasedFall() {
    constexpr uint32_t kNotOnFoot =
        static_cast<uint32_t>(MovementFlags::FALLING) |
        static_cast<uint32_t>(MovementFlags::SWIMMING) |
        static_cast<uint32_t>(MovementFlags::FLYING) |
        static_cast<uint32_t>(MovementFlags::ROOT);
    if ((movementInfo.flags & kNotOnFoot) != 0) return ReleasedFall::None;
    if (onTaxiFlight_ || taxiMountActive_ || taxiActivatePending_ || taxiClientActive_) return ReleasedFall::None;
    if (!owner_.releasedFallCallbackRef()) return ReleasedFall::None;
    movementInfo.flags |= static_cast<uint32_t>(MovementFlags::FALLING);
    movementInfo.fallTime = 0;
    movementInfo.jumpVelocity = 0.0f;
    movementInfo.jumpSinAngle = 0.0f;
    movementInfo.jumpCosAngle = 0.0f;
    movementInfo.jumpXYSpeed = 0.0f;
    // The fall starts at the instant of the packet that announces it.
    fallStartMs_ = lastMovementTimestampMs_;
    fallStartsWithNextPacket_ = true;
    return owner_.releasedFallCallbackRef()() ? ReleasedFall::OnGround : ReleasedFall::InAir;
}

// Control given back (SMSG_CLIENT_CONTROL_UPDATE allow=1). Build 8606 then
// sends a heartbeat that says falling (flags 0x1000) and MSG_MOVE_FALL_LAND
// with flags 0 at the same millisecond - after Fear and Blind, with a
// knockback at their start or without, five runs of five where the server's
// last spline had ended; in the one run where control came back 0.58 s into a
// 1.35 s spline the first packet was MSG_MOVE_STOP, flags 0x1000, instead.
// _experiments/20261124T202000Z.movement_collision_parity_round24 (kb.py).
void MovementHandler::releaseHeldBody() {
    // Not while this client moves another unit (possession): the packets
    // would be that unit's.
    if (!releasePending_ || !serverMovementAllowed_ || isPlayerServerSplineActive() ||
        playerServerSplineJustLanded_ || clientControlledUnit_ != 0) {
        return;
    }
    releasePending_ = false;
    const ReleasedFall released = beginReleasedFall();
    if (released == ReleasedFall::None) return;
    owner_.sendMovement(releaseCutsSpline_ ? Opcode::MSG_MOVE_STOP : Opcode::MSG_MOVE_HEARTBEAT);
    if (released == ReleasedFall::OnGround) sendLandingOfSameInstant();
}

void MovementHandler::handleForceMoveFlagChange(network::Packet& packet, const char* name,
                                                  Opcode ackOpcode, uint32_t flag, bool set) {
    const bool fmfTbcLike = forcedMoveGuidIsFull();
    if (fmfTbcLike ? !packet.hasRemaining(8) : !packet.hasFullPackedGuid()) {
        packet.skipAll();
        return;
    }
    uint64_t guid = fmfTbcLike
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(4)) return;
    uint32_t counter = packet.readUInt32();

    LOG_INFO("SMSG_FORCE_", name, ": guid=0x", std::hex, guid, std::dec, " counter=", counter);

    const uint64_t moverGuid =
        clientControlledUnit_ != 0 ? clientControlledUnit_ : owner_.getPlayerGuid();
    if (guid == 0 || guid != moverGuid) return;

    if (flag != 0) {
        if (set) {
            movementInfo.flags |= flag;
        } else {
            movementInfo.flags &= ~flag;
            if (flag == static_cast<uint32_t>(MovementFlags::CAN_FLY)) {
                // Revoking CAN_FLY while airborne must drop FLYING/ASCENDING/DESCENDING
                // before building CMSG_MOVE_SET_CAN_FLY_ACK so the ACK payloadneither
                // includes a flying pitch float nor trips server fly-hack validation.
                movementInfo.flags &= ~(static_cast<uint32_t>(MovementFlags::FLYING) |
                                        static_cast<uint32_t>(MovementFlags::ASCENDING) |
                                        static_cast<uint32_t>(MovementFlags::DESCENDING));
            }
        }
    }

    if (!owner_.getSocket()) return;
    if (wireOpcode(ackOpcode) == 0xFFFF) return;
    auto ack = buildForceAck(ackOpcode, counter);
    // Shared set/unset flag ACKs (HOVER_ACK, FEATHER_FALL_ACK, WATER_WALK_ACK,
    // SET_CAN_FLY_ACK, FLIGHT_ACK, SET_CAN_TRANSITION_BETWEEN_SWIM_AND_FLY_ACK)
    // carry trailing uint32 isApplied on Classic, TBC 2.4.3, and WotLK 3.3.5a
    // (CMaNGOS WorldSession::HandleMoveFlagChangeOpcode: recv_data >> isApplied).
    // WotLK GRAVITY_DISABLE_ACK / GRAVITY_ENABLE_ACK use distinct opcodes with no u32.
    if (ackOpcode != Opcode::CMSG_MOVE_GRAVITY_DISABLE_ACK &&
        ackOpcode != Opcode::CMSG_MOVE_GRAVITY_ENABLE_ACK) {
        ack.writeUInt32(set ? 1u : 0u);
    }
    owner_.getSocket()->send(ack);
}

void MovementHandler::handleMoveSetCollisionHeight(network::Packet& packet) {
    const bool legacyGuid = forcedMoveGuidIsFull();
    if (legacyGuid ? !packet.hasRemaining(8) : !packet.hasFullPackedGuid()) {
        packet.skipAll();
        return;
    }
    uint64_t guid = legacyGuid ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(8)) return;
    uint32_t counter = packet.readUInt32();
    float height = packet.readFloat();

    LOG_INFO("SMSG_MOVE_SET_COLLISION_HGT: guid=0x", std::hex, guid, std::dec,
             " counter=", counter, " height=", height);

    const uint64_t moverGuid =
        clientControlledUnit_ != 0 ? clientControlledUnit_ : owner_.getPlayerGuid();
    if (guid == 0 || guid != moverGuid) return;
    if (!std::isfinite(height) || !owner_.getSocket()) return;

    if (wireOpcode(Opcode::CMSG_MOVE_SET_COLLISION_HGT_ACK) == 0xFFFF) return;
    // buildForceAck now handles transport coordinate conversion, fixing the
    // previous omission that caused desync when riding boats/zeppelins.
    auto ack = buildForceAck(Opcode::CMSG_MOVE_SET_COLLISION_HGT_ACK, counter);
    ack.writeFloat(height);
    owner_.getSocket()->send(ack);
}

void MovementHandler::handleMoveKnockBack(network::Packet& packet) {
    const bool mkbTbc = forcedMoveGuidIsFull();
    if (mkbTbc ? !packet.hasRemaining(8) : !packet.hasFullPackedGuid()) {
        packet.skipAll();
        return;
    }
    uint64_t guid = mkbTbc
        ? packet.readUInt64() : packet.readPackedGuid();
    if (!packet.hasRemaining(20)) return;
    uint32_t counter = packet.readUInt32();
    float vcos    = packet.readFloat();
    float vsin    = packet.readFloat();
    float hspeed  = packet.readFloat();
    float vspeed  = packet.readFloat();

    LOG_INFO("SMSG_MOVE_KNOCK_BACK: guid=0x", std::hex, guid, std::dec,
             " counter=", counter, " vcos=", vcos, " vsin=", vsin,
             " hspeed=", hspeed, " vspeed=", vspeed);

    const uint64_t moverGuid =
        clientControlledUnit_ != 0 ? clientControlledUnit_ : owner_.getPlayerGuid();
    if (guid == 0 || guid != moverGuid) return;
    if (!std::isfinite(vcos) || !std::isfinite(vsin) ||
        !std::isfinite(hspeed) || !std::isfinite(vspeed)) {
        LOG_WARNING("SMSG_MOVE_KNOCK_BACK: ignoring non-finite parameters");
        return;
    }

    // Taken up once every packet that came with it has been handled
    // (applyPendingKnockBacks): the server can take control in the same
    // breath, and the knockback is then answered without being flown.
    pendingKnockBacks_.push_back({counter, vcos, vsin, hspeed, vspeed});
}

// Build 8606, knocked back (Reload Explode 13239: 20 yd/s level, about 20 up)
// by the same server tick that takes control from it (Fear 5782, Blind 2094:
// SMSG_MOVE_KNOCK_BACK, then SMSG_CLIENT_CONTROL_UPDATE allow=0, then the first
// SMSG_MONSTER_MOVE), three runs of three: it does not leave the ground, walks
// the server's splines, and the knockback it acknowledges (relayed as
// MSG_MOVE_KNOCK_BACK) carries flags 0 and the fall time of its last fall.
// Knocked back while it has control: flags 0x5001 - falling, forward, pending
// stop - on the acknowledgement and every heartbeat of the flight, 0 on the
// landing (four knockbacks of four, level speed 15 and 20).
// _experiments/20261124T202000Z.movement_collision_parity_round24 (kb.py).
void MovementHandler::applyPendingKnockBacks() {
    const std::vector<PendingKnockBack> orders = std::move(pendingKnockBacks_);
    pendingKnockBacks_.clear();
    for (const PendingKnockBack& order : orders) {
        applyKnockBack(order);
    }
}

void MovementHandler::applyKnockBack(const PendingKnockBack& order) {
    const uint32_t counter = order.counter;
    const float vcos = order.vcos;
    const float vsin = order.vsin;
    const float hspeed = order.hspeed;
    const float vspeed = order.vspeed;
    if (!serverMovementAllowed_) {
        LOG_INFO("Knockback ", counter, " not flown: the server holds the character");
        if (owner_.getSocket() && wireOpcode(Opcode::CMSG_MOVE_KNOCK_BACK_ACK) != 0xFFFF) {
            owner_.getSocket()->send(buildForceAck(Opcode::CMSG_MOVE_KNOCK_BACK_ACK, counter));
        }
        return;
    }

    if (owner_.isRestoring() || (owner_.isCasting() && !owner_.isChanneling())) {
        owner_.cancelCast();
    }

    // Apply server knockback launch state directly onto movementInfo before
    // building CMSG_MOVE_KNOCK_BACK_ACK (matches CMaNGOS KnockBack + HandleMoveKnockBackAck:
    // MOVEFLAG_FALLING set, moving/turning cleared, fallTime=0, zspeed=vspeed,
    // cosAngle=vcos, sinAngle=vsin, xyspeed=hspeed). Never emit MSG_MOVE_JUMP here.
    constexpr uint32_t kClearOnKnockBack =
        static_cast<uint32_t>(MovementFlags::FORWARD) |
        static_cast<uint32_t>(MovementFlags::BACKWARD) |
        static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
        static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
        static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
        static_cast<uint32_t>(MovementFlags::TURN_RIGHT) |
        static_cast<uint32_t>(MovementFlags::PITCH_UP) |
        static_cast<uint32_t>(MovementFlags::PITCH_DOWN) |
        static_cast<uint32_t>(MovementFlags::PENDING_STOP) |
        static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP) |
        static_cast<uint32_t>(MovementFlags::SWIMMING) |
        static_cast<uint32_t>(MovementFlags::FLYING) |
        static_cast<uint32_t>(MovementFlags::ASCENDING) |
        static_cast<uint32_t>(MovementFlags::DESCENDING);
    movementInfo.flags &= ~kClearOnKnockBack;
    movementInfo.flags |= static_cast<uint32_t>(MovementFlags::FALLING);
    if (hspeed > 0.0f) {
        // The level travel of the flight, stopped by the landing.
        movementInfo.flags |= static_cast<uint32_t>(MovementFlags::FORWARD) |
                              static_cast<uint32_t>(MovementFlags::PENDING_STOP);
    }
    movementInfo.fallTime = 0;
    movementInfo.jumpVelocity = -vspeed;
    movementInfo.jumpCosAngle = vcos;
    movementInfo.jumpSinAngle = vsin;
    movementInfo.jumpXYSpeed = hspeed;

    if (owner_.knockBackCallbackRef()) {
        owner_.knockBackCallbackRef()(vcos, vsin, hspeed, vspeed);
    }

    if (!owner_.getSocket()) return;
    if (wireOpcode(Opcode::CMSG_MOVE_KNOCK_BACK_ACK) == 0xFFFF) return;
    auto ack = buildForceAck(Opcode::CMSG_MOVE_KNOCK_BACK_ACK, counter);
    fallStartMs_ = lastMovementTimestampMs_;
    // The acknowledgement is the flight's first movement packet: build 8606's
    // heartbeats follow it 500, 1000, 1500 ms on (acknowledged at 1638255,
    // heartbeats at 1638755, 1639255, 1639755, 1640255; 5 flights of 8 in
    // rounds 24 and 25 - in the other 3, in the Shadow Labyrinth, one
    // interval is 73, 122 and 203 ms longer and the later ones 500 again,
    // as after a movement packet the server does not relay).
    lastPacketTimeMs_ = lastMovementTimestampMs_;
    owner_.getSocket()->send(ack);
}

// ============================================================
// Other Player / Creature Movement Handlers
// ============================================================

void MovementHandler::handleMoveSetSpeed(network::Packet& packet) {
    // CMaNGOS-TBC / WotLK MSG_MOVE_SET_*_SPEED: PackedGuid + MovementInfo + float newspeed.
    if (!packet.hasFullPackedGuid()) return;
    uint64_t moverGuid = packet.readPackedGuid();

    const size_t remainingAfterGuid = packet.getRemainingSize();
    if (remainingAfterGuid < 4) return;
    const size_t speedPos = packet.getSize() - 4;

    uint8_t flags2Size = owner_.getPacketParsers() ? owner_.getPacketParsers()->movementFlags2Size() : 2;
    const size_t minMoveInfoBytes = 4u + flags2Size + 4u + 16u + 4u;
    if (moverGuid != 0 && moverGuid != owner_.getPlayerGuid() &&
        remainingAfterGuid >= minMoveInfoBytes + 4u) {
        MovementInfo info{};
        info.flags = packet.readUInt32();
        if (flags2Size == 2) info.flags2 = packet.readUInt16();
        else if (flags2Size == 1) info.flags2 = packet.readUInt8();
        info.time = packet.readUInt32();
        info.x = packet.readFloat();
        info.y = packet.readFloat();
        info.z = packet.readFloat();
        info.orientation = packet.readFloat();

        const uint32_t wireTransportFlag =
            owner_.getPacketParsers() ? owner_.getPacketParsers()->wireOnTransportFlag() : 0x00000200u;
        const bool onTransport = (info.flags & wireTransportFlag) != 0;
        uint64_t transportGuid = 0;
        float tLocalX = 0.0f, tLocalY = 0.0f, tLocalZ = 0.0f, tLocalO = 0.0f;
        bool moveOk = true;
        if (onTransport) {
            const size_t minTrans = (flags2Size < 2 ? 8u : 1u) + 16u + (flags2Size >= 1 ? 4u : 0u);
            if (packet.getReadPos() + minTrans <= speedPos) {
                transportGuid = flags2Size < 2 ? packet.readUInt64() : packet.readPackedGuid();
                tLocalX = packet.readFloat();
                tLocalY = packet.readFloat();
                tLocalZ = packet.readFloat();
                tLocalO = packet.readFloat();
                if (flags2Size >= 1) info.transportTime = packet.readUInt32();
                if (flags2Size >= 2 && packet.getReadPos() + 1 <= speedPos) {
                    packet.readUInt8();
                    if ((info.flags2 & 0x0200) && packet.getReadPos() + 4 <= speedPos) {
                        packet.readUInt32();
                    }
                }
            } else {
                moveOk = false;
            }
        }
        if (moveOk && ((info.flags & (static_cast<uint32_t>(MovementFlags::SWIMMING) |
                                      static_cast<uint32_t>(MovementFlags::FLYING))) ||
                       (flags2Size >= 2 && (info.flags2 & 0x20)))) {
            if (packet.getReadPos() + 4 <= speedPos) info.pitch = packet.readFloat();
            else moveOk = false;
        }
        if (moveOk && packet.getReadPos() + 4 <= speedPos) {
            info.fallTime = packet.readUInt32();
        } else {
            moveOk = false;
        }
        const uint32_t wireFallingFlag = flags2Size == 0 ? 0x00002000u : 0x00001000u;
        if (moveOk && (info.flags & wireFallingFlag) != 0) {
            if (packet.getReadPos() + 16 <= speedPos) {
                info.jumpVelocity = packet.readFloat();
                info.jumpCosAngle = packet.readFloat();
                info.jumpSinAngle = packet.readFloat();
                info.jumpXYSpeed  = packet.readFloat();
            } else {
                moveOk = false;
            }
        }
        if (moveOk && flags2Size >= 1 && (info.flags & 0x04000000u) != 0) {
            if (packet.getReadPos() + 4 <= speedPos) {
                info.splineElevation = packet.readFloat();
            } else {
                moveOk = false;
            }
        }
        if (moveOk && packet.getReadPos() == speedPos) {
            if (auto entity = owner_.getEntityManager().getEntity(moverGuid)) {
                glm::vec3 canonical = core::coords::serverToCanonical(glm::vec3(info.x, info.y, info.z));
                float canYaw = core::coords::serverToCanonicalYaw(info.orientation);
                if (onTransport && transportGuid != 0 && owner_.getTransportManager()) {
                    glm::vec3 localCanonical = owner_.getTransportManager()->serverToTransportLocal(
                        transportGuid, glm::vec3(tLocalX, tLocalY, tLocalZ));
                    owner_.setTransportAttachment(moverGuid, entity->getType(), transportGuid, localCanonical, true,
                                                  core::coords::serverToCanonicalYaw(tLocalO));
                    canonical = owner_.getTransportManager()->getPlayerWorldPosition(transportGuid, localCanonical);
                } else if (!onTransport) {
                    owner_.clearTransportAttachment(moverGuid);
                }
                entity->setPosition(canonical.x, canonical.y, canonical.z, canYaw);
                if (owner_.unitMoveFlagsCallbackRef()) {
                    owner_.unitMoveFlagsCallbackRef()(moverGuid, info.flags, ~0u);
                }
            }
        }
    }

    packet.setReadPos(speedPos);
    float speed = packet.readFloat();
    if (!std::isfinite(speed) || speed <= 0.01f || speed > 200.0f) return;

    const uint16_t wireOp = packet.getOpcode();
    if (auto entity = owner_.getEntityManager().getEntity(moverGuid)) {
        if      (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_RUN_SPEED))         entity->groundRunSpeed  = speed;
        else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_WALK_SPEED))        entity->groundWalkSpeed = speed;
        else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_RUN_BACK_SPEED))    entity->groundBackSpeed = speed;
        else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_SWIM_SPEED))        entity->swimSpeed       = speed;
        else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_SWIM_BACK_SPEED))   entity->swimBackSpeed   = speed;
        else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_FLIGHT_SPEED))      entity->flightSpeed     = speed;
        else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_FLIGHT_BACK_SPEED)) entity->flightBackSpeed = speed;
        else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_TURN_RATE))         entity->turnRate        = speed;
    }
    if (moverGuid != owner_.getPlayerGuid()) return;
    if      (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_RUN_SPEED))        serverRunSpeed_      = speed;
    else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_RUN_BACK_SPEED))   serverRunBackSpeed_  = speed;
    else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_WALK_SPEED))       serverWalkSpeed_     = speed;
    else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_SWIM_SPEED))       serverSwimSpeed_     = speed;
    else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_SWIM_BACK_SPEED))  serverSwimBackSpeed_ = speed;
    else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_FLIGHT_SPEED))     serverFlightSpeed_   = speed;
    else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_FLIGHT_BACK_SPEED))serverFlightBackSpeed_= speed;
    else if (wireOp == wireOpcode(Opcode::MSG_MOVE_SET_TURN_RATE))        serverTurnRate_      = speed;
}

void MovementHandler::handleOtherPlayerMovement(network::Packet& packet) {
    // Same packed-guid mismatch found and fixed for MSG_MOVE_TELEPORT_ACK:
    // CMaNGOS sends a packed guid here on TBC too, not a raw UInt64. Reading
    // it as raw corrupted moverGuid, so getEntity(moverGuid) below always
    // missed - the entity still existed (created fine), but its position
    // never updated from these packets. Live-observed as another player's
    // tracked position staying frozen at wherever they were first spotted,
    // even while they kept walking.
    uint64_t moverGuid = packet.readPackedGuid();
    if (moverGuid == owner_.getPlayerGuid() || moverGuid == 0) {
        return;
    }

    MovementInfo info = {};
    info.flags = packet.readUInt32();
    uint8_t flags2Size = owner_.getPacketParsers() ? owner_.getPacketParsers()->movementFlags2Size() : 2;
    if (flags2Size == 2) info.flags2 = packet.readUInt16();
    else if (flags2Size == 1) info.flags2 = packet.readUInt8();
    info.time = packet.readUInt32();
    info.x = packet.readFloat();
    info.y = packet.readFloat();
    info.z = packet.readFloat();
    info.orientation = packet.readFloat();

    const uint32_t wireTransportFlag = owner_.getPacketParsers() ? owner_.getPacketParsers()->wireOnTransportFlag() : 0x00000200;
    const bool onTransport = (info.flags & wireTransportFlag) != 0;
    uint64_t transportGuid = 0;
    float tLocalX = 0, tLocalY = 0, tLocalZ = 0, tLocalO = 0;
    if (onTransport) {
        // The mover GUID is packed, but TBC MovementInfo embeds a raw
        // uint64 transport GUID. Packing was added to this field in Wrath.
        transportGuid = flags2Size < 2 ? packet.readUInt64() : packet.readPackedGuid();
        tLocalX = packet.readFloat();
        tLocalY = packet.readFloat();
        tLocalZ = packet.readFloat();
        tLocalO = packet.readFloat();
        if (flags2Size >= 1) {
            info.transportTime = packet.readUInt32();
            LOG_DEBUG("Passenger transport clock guid=0x", std::hex, transportGuid,
                      std::dec, " transportMs=", info.transportTime,
                      " movementMs=", info.time, " world=(", info.x, ",", info.y,
                      ",", info.z, ") local=(", tLocalX, ",", tLocalY, ",", tLocalZ, ")");
        }
        if (flags2Size >= 2) {
            /*int8_t transportSeat =*/ packet.readUInt8();
            if (info.flags2 & 0x0200) {
                /*uint32_t transportTime2 =*/ packet.readUInt32();
            }
        }
    }

    // Remaining MovementInfo fields follow transport data. TBC relays use
    // FALLING=0x1000 and z-speed, cosine, sine, horizontal-speed order (CMaNGOS
    // MovementInfo::Read/Write), not the order suggested by old parser comments.
    const uint32_t wireFallingFlag = flags2Size == 0 ? 0x00002000u : 0x00001000u;
    bool airborne = (info.flags & wireFallingFlag) != 0;
    if ((info.flags & (static_cast<uint32_t>(MovementFlags::SWIMMING) |
                       static_cast<uint32_t>(MovementFlags::FLYING))) ||
        (flags2Size >= 2 && (info.flags2 & 0x20))) {
        info.pitch = packet.readFloat();
    }
    info.fallTime = packet.readUInt32();
    if (airborne) {
        info.jumpVelocity = packet.readFloat();
        info.jumpCosAngle = packet.readFloat();
        info.jumpSinAngle = packet.readFloat();
        info.jumpXYSpeed = packet.readFloat();
        LOG_DEBUG("Remote fall: guid=", moverGuid, " elapsed=", info.fallTime,
                  " launchSpeed=", info.jumpVelocity, " cos=", info.jumpCosAngle,
                  " sin=", info.jumpSinAngle, " horizontalSpeed=", info.jumpXYSpeed);
    }
    // CMaNGOS-TBC Unit.cpp:307-310 / WotLK MovementInfo: float splineElevation when 0x04000000 is set.
    // Must be consumed before trailing MSG_MOVE_KNOCK_BACK fields or knockback floats shift by 4 bytes.
    if (flags2Size >= 1 && (info.flags & 0x04000000u) != 0 && packet.hasRemaining(4)) {
        info.splineElevation = packet.readFloat();
    }
    const uint16_t wireOp = packet.getOpcode();
    const bool isKnockBackOpcode = (wireOp == wireOpcode(Opcode::MSG_MOVE_KNOCK_BACK));
    if (isKnockBackOpcode) {
        if (const auto kb = parseKnockBackTrailing(packet)) {
            info.jumpCosAngle = kb->cosAngle;
            info.jumpSinAngle = kb->sinAngle;
            info.jumpXYSpeed = kb->xySpeed;
            info.jumpVelocity = kb->zSpeed;
            // A mover the server held when the knockback reached it answers
            // without the falling flag and stays on the ground (build 8606,
            // applyPendingKnockBacks); its trajectory is not flown here either.
            LOG_DEBUG("Remote knockback: guid=", moverGuid, " cos=", kb->cosAngle,
                      " sin=", kb->sinAngle, " xySpeed=", kb->xySpeed, " zSpeed=", kb->zSpeed);
        }
    }

    auto entity = owner_.getEntityManager().getEntity(moverGuid);
    if (!entity) {
        return;
    }

    glm::vec3 canonical = core::coords::serverToCanonical(glm::vec3(info.x, info.y, info.z));
    float canYaw = core::coords::serverToCanonicalYaw(info.orientation);

    if (onTransport && transportGuid != 0 && owner_.getTransportManager()) {
        glm::vec3 localCanonical = owner_.getTransportManager()->serverToTransportLocal(
            transportGuid, glm::vec3(tLocalX, tLocalY, tLocalZ));
        owner_.setTransportAttachment(moverGuid, entity->getType(), transportGuid, localCanonical, true,
                               core::coords::serverToCanonicalYaw(tLocalO));
        glm::vec3 worldPos = owner_.getTransportManager()->getPlayerWorldPosition(transportGuid, localCanonical);
        canonical = worldPos;
    } else if (!onTransport) {
        owner_.clearTransportAttachment(moverGuid);
    }

    uint32_t durationMs = 120;
    auto itPrev = otherPlayerMoveTimeMs_.find(moverGuid);
    if (itPrev != otherPlayerMoveTimeMs_.end()) {
        uint32_t rawDt = info.time - itPrev->second;
        if (rawDt >= 20 && rawDt <= 2000) {
            float fDt = static_cast<float>(rawDt);
            auto& smoothed = otherPlayerSmoothedIntervalMs_[moverGuid];
            if (smoothed < 1.0f) smoothed = fDt;
            smoothed = 0.7f * smoothed + 0.3f * fDt;
            float clamped = std::max(60.0f, std::min(500.0f, smoothed));
            durationMs = static_cast<uint32_t>(clamped);
        }
    }
    otherPlayerMoveTimeMs_[moverGuid] = info.time;

    const bool isTeleportOpcode = wireOp == wireOpcode(Opcode::MSG_MOVE_TELEPORT);
    const bool isStopOpcode =
        isTeleportOpcode ||
        (wireOp == wireOpcode(Opcode::MSG_MOVE_STOP)) ||
        (wireOp == wireOpcode(Opcode::MSG_MOVE_STOP_STRAFE)) ||
        (wireOp == wireOpcode(Opcode::MSG_MOVE_STOP_TURN)) ||
        (wireOp == wireOpcode(Opcode::MSG_MOVE_STOP_SWIM)) ||
        (wireOp == wireOpcode(Opcode::MSG_MOVE_FALL_LAND));
    const bool isJumpOpcode  = (wireOp == wireOpcode(Opcode::MSG_MOVE_JUMP));

    LOG_DEBUG("Remote movement packet: guid=", moverGuid, " opcode=", wireOp,
              " time=", info.time, " flags=", info.flags, " duration=", durationMs,
              " stop=", isStopOpcode, " position=", canonical.x, ",", canonical.y, ",", canonical.z,
              " server=(", info.x, ",", info.y, ",", info.z, ") facing=", info.orientation,
              " fallTime=", info.fallTime);
    const float entityDuration = isStopOpcode ? 0.0f : (durationMs / 1000.0f);
    const uint32_t nonGroundFlags = static_cast<uint32_t>(MovementFlags::FALLING) |
        static_cast<uint32_t>(MovementFlags::FALLINGFAR) |
        static_cast<uint32_t>(MovementFlags::SWIMMING) |
        static_cast<uint32_t>(MovementFlags::FLYING) |
        static_cast<uint32_t>(MovementFlags::LEVITATING);
    const float shownYaw = entity->getOrientation();
    if (isTeleportOpcode) {
        otherPlayerGroundSamples_.erase(moverGuid);
        entity->setPosition(canonical.x, canonical.y, canonical.z, canYaw);
    } else if (entity->getType() == ObjectType::PLAYER && !onTransport && airborne) {
        otherPlayerGroundSamples_.erase(moverGuid);
        // Wire zspeed is downward-positive; native takeoff sends -7.95555.
        const bool retainedMomentum = !isJumpOpcode && entity->isRemoteAirborne() &&
            entity->getLocomotionSpeed() > 0.0001f;
        const float horizontalSpeed = remoteJumpHorizontalSpeed(info, retainedMomentum, isKnockBackOpcode);
        const glm::vec3 velocity = core::coords::serverToCanonical(glm::vec3(
            info.jumpCosAngle * horizontalSpeed, info.jumpSinAngle * horizontalSpeed,
            -info.jumpVelocity - Entity::remoteGravity * (info.fallTime / 1000.0f)));
        entity->updateRemoteAirMotion(canonical, canYaw, velocity,
                                     info.hasFlag(MovementFlags::FEATHER_FALL));
    } else if (entity->getType() == ObjectType::PLAYER && !onTransport && !(info.flags & nonGroundFlags) && !isJumpOpcode) {
        float forward = (info.hasFlag(MovementFlags::FORWARD) ? 1.0f : 0.0f) -
                        (info.hasFlag(MovementFlags::BACKWARD) ? 1.0f : 0.0f);
        float left = (info.hasFlag(MovementFlags::STRAFE_LEFT) ? 1.0f : 0.0f) -
                     (info.hasFlag(MovementFlags::STRAFE_RIGHT) ? 1.0f : 0.0f);
        if (info.isPlayerRooted()) forward = left = 0.0f;
        glm::vec3 velocity(0.0f);
        const float magnitude = std::hypot(forward, left);
        if (magnitude > 0.0f) {
            const float speed = info.hasFlag(MovementFlags::WALKING) ? entity->groundWalkSpeed :
                                forward < 0.0f ? entity->groundBackSpeed : entity->groundRunSpeed;
            assert(std::isfinite(speed) && speed > 0.0f);
            const float cosine = std::cos(info.orientation), sine = std::sin(info.orientation);
            velocity = core::coords::serverToCanonical(glm::vec3(
                (cosine * forward - sine * left) * speed / magnitude,
                (sine * forward + cosine * left) * speed / magnitude, 0.0f));
        }
        glm::vec2 groundVel(velocity.x, velocity.y);
        constexpr uint32_t kSteadyGroundMask =
            static_cast<uint32_t>(MovementFlags::FORWARD) |
            static_cast<uint32_t>(MovementFlags::BACKWARD) |
            static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
            static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
            static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
            static_cast<uint32_t>(MovementFlags::TURN_RIGHT) |
            static_cast<uint32_t>(MovementFlags::WALKING) |
            static_cast<uint32_t>(MovementFlags::ROOT);
        constexpr uint32_t kTurnMask =
            static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
            static_cast<uint32_t>(MovementFlags::TURN_RIGHT);
        if (wireOp == wireOpcode(Opcode::MSG_MOVE_HEARTBEAT) &&
            magnitude > 0.0f &&
            (info.flags & kTurnMask) == 0) {
            auto itGround = otherPlayerGroundSamples_.find(moverGuid);
            if (itGround != otherPlayerGroundSamples_.end()) {
                const uint32_t dtMs = info.time - itGround->second.timeMs;
                if ((itGround->second.flags & kSteadyGroundMask) ==
                        (info.flags & kSteadyGroundMask) &&
                    dtMs >= 200U && dtMs <= 1000U) {
                    const float dtSec = static_cast<float>(dtMs) * 0.001f;
                    const glm::vec2 measuredVel(
                        (canonical.x - itGround->second.canonicalPos.x) / dtSec,
                        (canonical.y - itGround->second.canonicalPos.y) / dtSec);
                    const float nominalSpeed = glm::length(groundVel);
                    const float measuredSpeed = glm::length(measuredVel);
                    if (nominalSpeed > 0.1f &&
                        measuredSpeed <= nominalSpeed * 1.15f &&
                        glm::distance(measuredVel, groundVel) > 0.35f * nominalSpeed) {
                        groundVel = measuredVel;
                    }
                }
            }
        }
        otherPlayerGroundSamples_[moverGuid] = {info.time, info.flags, canonical};
        entity->updateRemoteGroundMotion(canonical, canYaw, groundVel);
    } else {
        otherPlayerGroundSamples_.erase(moverGuid);
        entity->startMoveTo(canonical.x, canonical.y, canonical.z, canYaw, entityDuration);
    }

    // Facing between packets. A standing keyboard turn sends START_TURN, no
    // heartbeat, then STOP_TURN with the final facing (build 8606, 3.14
    // rad/s); native draws the turn smoothly, so the facing keeps turning at
    // the mover's turn rate while the flag is set. Mouse-look sends a
    // SET_FACING per mouse step (about every 100 ms); native draws those
    // smoothly too, so a changed facing is reached over the packet interval.
    // _experiments/20261118T2030.remote_turn.
    if (!isTeleportOpcode) {
        const bool turnLeft = info.hasFlag(MovementFlags::TURN_LEFT);
        const bool turnRight = info.hasFlag(MovementFlags::TURN_RIGHT);
        float turnSpeed = 0.0f;
        if (turnLeft != turnRight) {
            assert(entity->turnRate > 0.0f && "remote turn before the movement block's turn rate");
            turnSpeed = turnLeft ? entity->turnRate : -entity->turnRate;
        }
        entity->updateRemoteFacing(shownYaw, canYaw, turnSpeed, durationMs / 1000.0f);
    }

    if (owner_.creatureMoveCallbackRef()) {
        const uint32_t notifyDuration = isStopOpcode ? 0u : durationMs;
        owner_.creatureMoveCallbackRef()(moverGuid, canonical.x, canonical.y, canonical.z, notifyDuration);
    }

    if (owner_.unitAnimHintCallbackRef() && (isJumpOpcode || isKnockBackOpcode)) {
        owner_.unitAnimHintCallbackRef()(moverGuid, 37u);
    }

    if (owner_.unitMoveFlagsCallbackRef()) {
        owner_.unitMoveFlagsCallbackRef()(moverGuid, info.flags, ~0u);
    }
}

void MovementHandler::handleCompressedMoves(network::Packet& packet) {
    std::vector<uint8_t> decompressedStorage;
    const std::vector<uint8_t>* dataPtr = &packet.getData();

    const auto& rawData = packet.getData();
    const bool hasCompressedWrapper =
        rawData.size() >= 6 &&
        rawData[4] == 0x78 &&
        (rawData[5] == 0x01 || rawData[5] == 0x9C ||
         rawData[5] == 0xDA || rawData[5] == 0x5E);
    if (hasCompressedWrapper) {
        uint32_t decompressedSize = static_cast<uint32_t>(rawData[0]) |
                                    (static_cast<uint32_t>(rawData[1]) << 8) |
                                    (static_cast<uint32_t>(rawData[2]) << 16) |
                                    (static_cast<uint32_t>(rawData[3]) << 24);
        if (decompressedSize == 0 || decompressedSize > 65536) {
            LOG_WARNING("SMSG_COMPRESSED_MOVES: bad decompressedSize=", decompressedSize);
            return;
        }

        decompressedStorage.resize(decompressedSize);
        uLongf destLen = decompressedSize;
        int ret = uncompress(decompressedStorage.data(), &destLen,
                             rawData.data() + 4, rawData.size() - 4);
        if (ret != Z_OK) {
            LOG_WARNING("SMSG_COMPRESSED_MOVES: zlib error ", ret);
            return;
        }

        decompressedStorage.resize(destLen);
        dataPtr = &decompressedStorage;
    }

    const auto& data = *dataPtr;
    const size_t dataLen = data.size();

    uint16_t monsterMoveWire          = wireOpcode(Opcode::SMSG_MONSTER_MOVE);
    uint16_t monsterMoveTransportWire = wireOpcode(Opcode::SMSG_MONSTER_MOVE_TRANSPORT);

    const std::array<uint16_t, 30> kMoveOpcodes = {
        wireOpcode(Opcode::MSG_MOVE_START_FORWARD),
        wireOpcode(Opcode::MSG_MOVE_START_BACKWARD),
        wireOpcode(Opcode::MSG_MOVE_STOP),
        wireOpcode(Opcode::MSG_MOVE_START_STRAFE_LEFT),
        wireOpcode(Opcode::MSG_MOVE_START_STRAFE_RIGHT),
        wireOpcode(Opcode::MSG_MOVE_STOP_STRAFE),
        wireOpcode(Opcode::MSG_MOVE_JUMP),
        wireOpcode(Opcode::MSG_MOVE_START_TURN_LEFT),
        wireOpcode(Opcode::MSG_MOVE_START_TURN_RIGHT),
        wireOpcode(Opcode::MSG_MOVE_STOP_TURN),
        wireOpcode(Opcode::MSG_MOVE_SET_FACING),
        wireOpcode(Opcode::MSG_MOVE_FALL_LAND),
        wireOpcode(Opcode::MSG_MOVE_HEARTBEAT),
        wireOpcode(Opcode::MSG_MOVE_START_SWIM),
        wireOpcode(Opcode::MSG_MOVE_STOP_SWIM),
        wireOpcode(Opcode::MSG_MOVE_SET_WALK_MODE),
        wireOpcode(Opcode::MSG_MOVE_SET_RUN_MODE),
        wireOpcode(Opcode::MSG_MOVE_START_PITCH_UP),
        wireOpcode(Opcode::MSG_MOVE_START_PITCH_DOWN),
        wireOpcode(Opcode::MSG_MOVE_STOP_PITCH),
        wireOpcode(Opcode::MSG_MOVE_START_ASCEND),
        wireOpcode(Opcode::MSG_MOVE_STOP_ASCEND),
        wireOpcode(Opcode::MSG_MOVE_START_DESCEND),
        wireOpcode(Opcode::MSG_MOVE_SET_PITCH),
        wireOpcode(Opcode::MSG_MOVE_GRAVITY_CHNG),
        wireOpcode(Opcode::MSG_MOVE_UPDATE_CAN_FLY),
        wireOpcode(Opcode::MSG_MOVE_UPDATE_CAN_TRANSITION_BETWEEN_SWIM_AND_FLY),
        wireOpcode(Opcode::MSG_MOVE_ROOT),
        wireOpcode(Opcode::MSG_MOVE_UNROOT),
        wireOpcode(Opcode::MSG_MOVE_KNOCK_BACK),
    };

    struct CompressedMoveSubPacket {
        uint16_t opcode = 0;
        std::vector<uint8_t> payload;
    };
    struct DecodeResult {
        bool ok = false;
        bool overrun = false;
        bool usedPayloadOnlySize = false;
        size_t endPos = 0;
        size_t recognizedCount = 0;
        size_t subPacketCount = 0;
        std::vector<CompressedMoveSubPacket> packets;
    };

    auto isRecognizedSubOpcode = [&](uint16_t subOpcode) {
        return subOpcode == monsterMoveWire ||
               subOpcode == monsterMoveTransportWire ||
               std::find(kMoveOpcodes.begin(), kMoveOpcodes.end(), subOpcode) != kMoveOpcodes.end();
    };

    auto decodeSubPackets = [&](bool payloadOnlySize) -> DecodeResult {
        DecodeResult result;
        result.usedPayloadOnlySize = payloadOnlySize;
        size_t pos = 0;
        while (pos < dataLen) {
            if (pos + 1 > dataLen) break;
            uint8_t subSize = data[pos];
            if (subSize == 0) {
                result.ok = true;
                result.endPos = pos + 1;
                return result;
            }

            const size_t payloadLen = payloadOnlySize
                ? static_cast<size_t>(subSize)
                : (subSize >= 2 ? static_cast<size_t>(subSize) - 2 : 0);
            if (!payloadOnlySize && subSize < 2) {
                result.endPos = pos;
                return result;
            }

            const size_t packetLen = 1 + 2 + payloadLen;
            if (pos + packetLen > dataLen) {
                result.overrun = true;
                result.endPos = pos;
                return result;
            }

            uint16_t subOpcode = static_cast<uint16_t>(data[pos + 1]) |
                                 (static_cast<uint16_t>(data[pos + 2]) << 8);
            size_t payloadStart = pos + 3;

            CompressedMoveSubPacket subPacket;
            subPacket.opcode = subOpcode;
            subPacket.payload.assign(data.begin() + payloadStart,
                                     data.begin() + payloadStart + payloadLen);
            result.packets.push_back(std::move(subPacket));
            ++result.subPacketCount;
            if (isRecognizedSubOpcode(subOpcode)) {
                ++result.recognizedCount;
            }

            pos += packetLen;
        }
        result.ok = (result.endPos == 0 || result.endPos == dataLen);
        result.endPos = dataLen;
        return result;
    };

    DecodeResult decoded = decodeSubPackets(false);
    if (!decoded.ok || decoded.overrun) {
        DecodeResult payloadOnlyDecoded = decodeSubPackets(true);
        const bool preferPayloadOnly =
            payloadOnlyDecoded.ok &&
            (!decoded.ok || decoded.overrun || payloadOnlyDecoded.recognizedCount > decoded.recognizedCount);
        if (preferPayloadOnly) {
            decoded = std::move(payloadOnlyDecoded);
            static uint32_t payloadOnlyFallbackCount = 0;
            ++payloadOnlyFallbackCount;
            if (payloadOnlyFallbackCount <= 10 || (payloadOnlyFallbackCount % 100) == 0) {
                LOG_WARNING("SMSG_COMPRESSED_MOVES decoded via payload-only size fallback",
                            " (occurrence=", payloadOnlyFallbackCount, ")");
            }
        }
    }

    if (!decoded.ok || decoded.overrun) {
        LOG_WARNING("SMSG_COMPRESSED_MOVES: sub-packet overruns buffer at pos=", decoded.endPos);
        return;
    }

    std::unordered_set<uint16_t> unhandledSeen;

    for (const auto& entry : decoded.packets) {
        network::Packet subPacket(entry.opcode, entry.payload);

        if (entry.opcode == monsterMoveWire) {
            handleMonsterMove(subPacket);
        } else if (entry.opcode == monsterMoveTransportWire) {
            handleMonsterMoveTransport(subPacket);
        } else if (owner_.getState() == WorldState::IN_WORLD &&
                   std::find(kMoveOpcodes.begin(), kMoveOpcodes.end(), entry.opcode) != kMoveOpcodes.end()) {
            handleOtherPlayerMovement(subPacket);
        } else {
            if (unhandledSeen.insert(entry.opcode).second) {
                LOG_INFO("SMSG_COMPRESSED_MOVES: unhandled sub-opcode 0x",
                         std::hex, entry.opcode, std::dec, " payloadLen=", entry.payload.size());
            }
        }
    }
}

// ============================================================
// Monster Move Handlers
// ============================================================

void MovementHandler::handleMonsterMove(network::Packet& packet) {
    if (isActiveExpansion("classic") || isActiveExpansion("turtle")) {
        constexpr uint32_t kMaxMonsterMovesPerTick = 256;
        ++monsterMovePacketsThisTick_;
        if (monsterMovePacketsThisTick_ > kMaxMonsterMovesPerTick) {
            ++monsterMovePacketsDroppedThisTick_;
            if (monsterMovePacketsDroppedThisTick_ <= 3 ||
                (monsterMovePacketsDroppedThisTick_ % 100) == 0) {
                LOG_WARNING("SMSG_MONSTER_MOVE: per-tick cap exceeded, dropping packet",
                            " (processed=", monsterMovePacketsThisTick_,
                            " dropped=", monsterMovePacketsDroppedThisTick_, ")");
            }
            return;
        }
    }

    MonsterMoveData data;
    auto logMonsterMoveParseFailure = [&](const std::string& msg) {
        static uint32_t failCount = 0;
        ++failCount;
        if (failCount <= 10 || (failCount % 100) == 0) {
            LOG_WARNING(msg, " (occurrence=", failCount, ")");
        }
    };
    auto logWrappedUncompressedFallbackUsed = [&]() {
        static uint32_t wrappedUncompressedFallbackCount = 0;
        ++wrappedUncompressedFallbackCount;
        if (wrappedUncompressedFallbackCount <= 10 || (wrappedUncompressedFallbackCount % 100) == 0) {
            LOG_WARNING("SMSG_MONSTER_MOVE parsed via uncompressed wrapped-subpacket fallback",
                        " (occurrence=", wrappedUncompressedFallbackCount, ")");
        }
    };
    auto stripWrappedSubpacket = [&](const std::vector<uint8_t>& bytes, std::vector<uint8_t>& stripped) -> bool {
        if (bytes.size() < 3) return false;
        uint8_t subSize = bytes[0];
        if (subSize < 2) return false;
        size_t wrappedLen = static_cast<size_t>(subSize) + 1;
        if (wrappedLen != bytes.size()) return false;
        size_t payloadLen = static_cast<size_t>(subSize) - 2;
        if (3 + payloadLen > bytes.size()) return false;
        stripped.assign(bytes.begin() + 3, bytes.begin() + 3 + payloadLen);
        return true;
    };

    const auto& rawData = packet.getData();
    const bool allowTurtleMoveCompression = isActiveExpansion("turtle");
    bool isCompressed = allowTurtleMoveCompression &&
                        rawData.size() >= 6 &&
                        rawData[4] == 0x78 &&
                        (rawData[5] == 0x01 || rawData[5] == 0x9C ||
                         rawData[5] == 0xDA || rawData[5] == 0x5E);
    if (isCompressed) {
        uint32_t decompSize = static_cast<uint32_t>(rawData[0]) |
                              (static_cast<uint32_t>(rawData[1]) << 8) |
                              (static_cast<uint32_t>(rawData[2]) << 16) |
                              (static_cast<uint32_t>(rawData[3]) << 24);
        if (decompSize == 0 || decompSize > 65536) {
            LOG_WARNING("SMSG_MONSTER_MOVE: bad decompSize=", decompSize);
            return;
        }
        std::vector<uint8_t> decompressed(decompSize);
        uLongf destLen = decompSize;
        int ret = uncompress(decompressed.data(), &destLen,
                             rawData.data() + 4, rawData.size() - 4);
        if (ret != Z_OK) {
            LOG_WARNING("SMSG_MONSTER_MOVE: zlib error ", ret);
            return;
        }
        decompressed.resize(destLen);
        std::vector<uint8_t> stripped;
        bool hasWrappedForm = stripWrappedSubpacket(decompressed, stripped);

        bool parsed = false;
        if (hasWrappedForm) {
            network::Packet wrappedPacket(packet.getOpcode(), stripped);
            if (owner_.getPacketParsers()->parseMonsterMove(wrappedPacket, data)) {
                parsed = true;
            }
        }
        if (!parsed) {
            network::Packet decompPacket(packet.getOpcode(), decompressed);
            if (owner_.getPacketParsers()->parseMonsterMove(decompPacket, data)) {
                parsed = true;
            }
        }

        if (!parsed) {
            if (hasWrappedForm) {
                logMonsterMoveParseFailure("Failed to parse SMSG_MONSTER_MOVE (decompressed " +
                                           std::to_string(destLen) + " bytes, wrapped payload " +
                                           std::to_string(stripped.size()) + " bytes)");
            } else {
                logMonsterMoveParseFailure("Failed to parse SMSG_MONSTER_MOVE (decompressed " +
                                           std::to_string(destLen) + " bytes)");
            }
            return;
        }
    } else if (!owner_.getPacketParsers()->parseMonsterMove(packet, data)) {
        std::vector<uint8_t> stripped;
        if (stripWrappedSubpacket(rawData, stripped)) {
            network::Packet wrappedPacket(packet.getOpcode(), stripped);
            if (owner_.getPacketParsers()->parseMonsterMove(wrappedPacket, data)) {
                logWrappedUncompressedFallbackUsed();
            } else {
                logMonsterMoveParseFailure("Failed to parse SMSG_MONSTER_MOVE");
                return;
            }
        } else {
            logMonsterMoveParseFailure("Failed to parse SMSG_MONSTER_MOVE");
            return;
        }
    }

    auto entity = owner_.getEntityManager().getEntity(data.guid);
    if (!entity) {
        return;
    }

    if (data.guid == owner_.getPlayerGuid()) {
        LOG_INFO("SMSG_MONSTER_MOVE for the player: control=", serverMovementAllowed_ ? 1 : 0,
                 " type=", static_cast<int>(data.moveType), " flags=0x", std::hex, data.splineFlags,
                 std::dec, " durationMs=", data.duration, " points=", data.waypoints.size() + (data.hasDest ? 1 : 0),
                 " from=(", data.x, ",", data.y, ",", data.z, ") to=(", data.destX, ",", data.destY, ",", data.destZ, ")");
    }

    // MonsterMove spline flags do not choose gait. CMaNGOS deliberately sets
    // Runmode on walking splines too. The renderer takes Walk or Run from the
    // spline speed (rendering::splineGroundGaitWalks), as build 8606 does.

    const bool isLocalPlayer = (data.guid == owner_.getPlayerGuid());
    constexpr uint32_t kClearPlayerSplineWireFlags =
        static_cast<uint32_t>(MovementFlags::FORWARD) |
        static_cast<uint32_t>(MovementFlags::BACKWARD) |
        static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
        static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
        static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
        static_cast<uint32_t>(MovementFlags::TURN_RIGHT) |
        static_cast<uint32_t>(MovementFlags::PITCH_UP) |
        static_cast<uint32_t>(MovementFlags::PITCH_DOWN) |
        static_cast<uint32_t>(MovementFlags::FALLING) |
        static_cast<uint32_t>(MovementFlags::FALLINGFAR) |
        static_cast<uint32_t>(MovementFlags::PENDING_STOP) |
        static_cast<uint32_t>(MovementFlags::PENDING_STRAFE_STOP);

    if (data.hasDest) {
        const glm::vec3 startCanonical = core::coords::serverToCanonical(
            glm::vec3(data.x, data.y, data.z));
        const glm::vec3 destCanonical = core::coords::serverToCanonical(
            glm::vec3(data.destX, data.destY, data.destZ));

        float orientation = entity->getOrientation();
        const glm::vec3 firstStepCanonical = !data.waypoints.empty()
            ? core::coords::serverToCanonical(
                  glm::vec3(data.waypoints.front().x, data.waypoints.front().y, data.waypoints.front().z))
            : destCanonical;
        {
            const float dx = firstStepCanonical.x - startCanonical.x;
            const float dy = firstStepCanonical.y - startCanonical.y;
            if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f) {
                orientation = std::atan2(-dy, dx);
            }
        }

        // CMaNGOS MoveSpline::ComputePosition faces along the spline tangent
        // during travel and applies Final_Angle / Final_Point / Final_Target
        // upon spline completion.
        std::optional<float> finalOrientation;
        if (data.moveType == 4) {
            finalOrientation = core::coords::serverToCanonicalYaw(data.facingAngle);
        } else if (data.moveType == 2) {
            const glm::vec3 spotCanonical = core::coords::serverToCanonical(
                glm::vec3(data.facingSpotX, data.facingSpotY, data.facingSpotZ));
            const float dx = spotCanonical.x - destCanonical.x;
            const float dy = spotCanonical.y - destCanonical.y;
            if (dx * dx + dy * dy > 0.0001f) {
                finalOrientation = std::atan2(-dy, dx);
            }
        } else if (data.moveType == 3) {
            if (auto target = owner_.getEntityManager().getEntity(data.facingTarget)) {
                const float startDx = target->getX() - startCanonical.x;
                const float startDy = target->getY() - startCanonical.y;
                if (std::abs(startDx) > 0.01f || std::abs(startDy) > 0.01f) {
                    orientation = std::atan2(-startDy, startDx);
                }
                const float endDx = target->getX() - destCanonical.x;
                const float endDy = target->getY() - destCanonical.y;
                if (std::abs(endDx) > 0.01f || std::abs(endDy) > 0.01f) {
                    finalOrientation = std::atan2(-endDy, endDx);
                }
            }
        }

        if (!isLocalPlayer && entity->getType() == ObjectType::PLAYER) {
            otherPlayerGroundSamples_.erase(data.guid);
        }

        // Build full path: start -> waypoints -> destination (all in canonical coords).
        // Routing 0-intermediate-waypoint splines through startServerSpline as well
        // eliminates post-spline dead-reckoning overrun and preserves server-spline
        // ground-projection metadata uniformly across 1-segment and N-segment paths.
        std::vector<std::array<float, 3>> path;
        path.reserve(data.waypoints.size() + 2);
        path.push_back({startCanonical.x, startCanonical.y, startCanonical.z});
        for (const auto& wp : data.waypoints) {
            glm::vec3 wpCanonical = core::coords::serverToCanonical(
                glm::vec3(wp.x, wp.y, wp.z));
            path.push_back({wpCanonical.x, wpCanonical.y, wpCanonical.z});
        }
        path.push_back({destCanonical.x, destCanonical.y, destCanonical.z});
        // TBC ground splines are piecewise linear; only multi-segment Flying (0x200)
        // paths select Catmull-Rom in CMaNGOS MoveSplineFlag. A 2-point segment
        // has no interior control points and always interpolates linearly.
        const bool smooth = (!isActiveExpansion("tbc") || (data.splineFlags & SplineFlag::FLYING_TBC) != 0) &&
                            path.size() >= 3;
        const bool wotlkFlags = isActiveExpansion("wotlk");
        const uint32_t cyclicBit = wotlkFlags ? SplineFlagWotlk::CYCLIC : SplineFlag::CYCLIC;
        const uint32_t enterCycleBit = wotlkFlags ? SplineFlagWotlk::ENTER_CYCLE : SplineFlag::ENTER_CYCLE;
        const bool cyclic = (data.splineFlags & cyclicBit) != 0;
        const bool enterCycle = cyclic && (data.splineFlags & enterCycleBit) != 0;
        if (cyclic) {
            // CMaNGOS WriteCatmullRomCyclicPath omits the closing vertex on the wire:
            // the loop returns to path[1] when Enter_Cycle is set, or path[0] otherwise.
            const size_t closeIdx = (enterCycle && path.size() >= 3) ? 1u : 0u;
            if (path.size() > closeIdx) {
                path.push_back(path[closeIdx]);
            }
        }
        const uint64_t facingTargetGuid = (data.moveType == 3) ? data.facingTarget : 0;
        entity->startServerSpline(path, orientation, data.duration / 1000.0f,
                                  smooth, data.moveType != 3,
                                  data.splineFlags, facingTargetGuid, finalOrientation,
                                  cyclic, enterCycle);

        if (isLocalPlayer) {
            movementInfo.flags &= ~kClearPlayerSplineWireFlags;
            fallStartMs_ = 0;
            movementInfo.fallTime = 0;
            movementInfo.jumpVelocity = 0.0f;
            movementInfo.jumpSinAngle = 0.0f;
            movementInfo.jumpCosAngle = 0.0f;
            movementInfo.jumpXYSpeed = 0.0f;
            playerServerSplineFlags_ = data.splineFlags;
            playerServerSplineId_ = data.splineId;
            playerServerSplineFacingTarget_ = facingTargetGuid;
            if (entity->isServerSplineActive()) {
                movementInfo.x = startCanonical.x;
                movementInfo.y = startCanonical.y;
                movementInfo.z = startCanonical.z;
                movementInfo.orientation = orientation;
                playerServerSplinePendingSettle_ = true;
                playerServerSplineJustLanded_ = false;
                timeSinceLastMoveHeartbeat_ = 0.0f;
            } else {
                playerServerSplinePendingSettle_ = false;
                playerServerSplineJustLanded_ = true;
                commitServerSplineArrival(glm::vec3(entity->getX(), entity->getY(), entity->getZ()),
                                          entity->getOrientation());
            }
        }

        // TBC MoveSplineFlag::Flying (0x200), "flying animation": CMaNGOS
        // MoveSplineInit sets it on every spline of a unit with FLYING, HOVER,
        // CAN_FLY or LEVITATING. SetLevitate sends no opcode in TBC, so this is
        // the only word of Felmyst's air phase that reaches the client. Native
        // flies such a unit (Fly 135, at the spline's height) even with only
        // levitation set: _experiments/20261118T085229Z.sapphiron_liftoff f_run6.
        // Update FLYING before creatureMoveCallbackRef() so the locomotion
        // selector immediately sees the new flight/ground state (e.g. a boss's
        // first ground chase after landing plays RUN instead of FLY_FORWARD).
        if (isActiveExpansion("tbc") && !isLocalPlayer &&
            owner_.unitMoveFlagsCallbackRef()) {
            constexpr uint32_t kSplineFalling = 0x002u;
            constexpr uint32_t kSplineRunmode = 0x100u;
            constexpr uint32_t kSplineFlying  = 0x200u;
            const uint32_t flying = static_cast<uint32_t>(MovementFlags::FLYING);
            uint32_t flagsValue = (data.splineFlags & kSplineFlying) ? flying : 0u;
            uint32_t flagsMask = flying;
            if (entity->getType() == ObjectType::PLAYER) {
                flagsMask |= static_cast<uint32_t>(MovementFlags::BACKWARD) |
                             static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
                             static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT) |
                             static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
                             static_cast<uint32_t>(MovementFlags::TURN_RIGHT);
                if ((data.splineFlags & kSplineFalling) == 0) {
                    flagsMask |= static_cast<uint32_t>(MovementFlags::FALLING) |
                                 static_cast<uint32_t>(MovementFlags::FALLINGFAR);
                }
                if ((data.splineFlags & kSplineRunmode) != 0) {
                    flagsMask |= static_cast<uint32_t>(MovementFlags::WALKING);
                }
            }
            owner_.unitMoveFlagsCallbackRef()(data.guid, flagsValue, flagsMask);
        }

        if (owner_.creatureMoveCallbackRef()) {
            owner_.creatureMoveCallbackRef()(data.guid,
                destCanonical.x, destCanonical.y, destCanonical.z,
                data.duration);
        }
    } else if (data.moveType == 1) {
        glm::vec3 posCanonical = core::coords::serverToCanonical(
            glm::vec3(data.x, data.y, data.z));
        entity->setPosition(posCanonical.x, posCanonical.y, posCanonical.z,
                            entity->getOrientation());
        entity->markServerSplinePosition(data.splineFlags);
        if (isLocalPlayer && playerServerSplinePendingSettle_) {
            movementInfo.flags &= ~kClearPlayerSplineWireFlags;
            playerServerSplinePendingSettle_ = false;
            playerServerSplineJustLanded_ = true;
            commitServerSplineArrival(posCanonical, entity->getOrientation());
        }

        if (owner_.creatureMoveCallbackRef()) {
            owner_.creatureMoveCallbackRef()(data.guid,
                posCanonical.x, posCanonical.y, posCanonical.z, 0);
        }
    } else if (data.moveType == 2) {
        glm::vec3 posCanonical = core::coords::serverToCanonical(
            glm::vec3(data.x, data.y, data.z));
        glm::vec3 spotCanonical = core::coords::serverToCanonical(
            glm::vec3(data.facingSpotX, data.facingSpotY, data.facingSpotZ));
        float orientation = entity->getOrientation();
        const float dx = spotCanonical.x - posCanonical.x;
        const float dy = spotCanonical.y - posCanonical.y;
        if (dx * dx + dy * dy > 0.0001f) {
            orientation = std::atan2(-dy, dx);
        }
        entity->setPosition(posCanonical.x, posCanonical.y, posCanonical.z, orientation);
        entity->markServerSplinePosition(data.splineFlags);
        if (isLocalPlayer && playerServerSplinePendingSettle_) {
            movementInfo.flags &= ~kClearPlayerSplineWireFlags;
            playerServerSplinePendingSettle_ = false;
            playerServerSplineJustLanded_ = true;
            commitServerSplineArrival(posCanonical, orientation);
        }
        if (owner_.creatureMoveCallbackRef()) {
            owner_.creatureMoveCallbackRef()(data.guid,
                posCanonical.x, posCanonical.y, posCanonical.z, 0);
        }
    } else if (data.moveType == 4) {
        float orientation = core::coords::serverToCanonicalYaw(data.facingAngle);
        glm::vec3 posCanonical = core::coords::serverToCanonical(
            glm::vec3(data.x, data.y, data.z));
        entity->setPosition(posCanonical.x, posCanonical.y, posCanonical.z, orientation);
        entity->markServerSplinePosition(data.splineFlags);
        if (isLocalPlayer && playerServerSplinePendingSettle_) {
            movementInfo.flags &= ~kClearPlayerSplineWireFlags;
            playerServerSplinePendingSettle_ = false;
            playerServerSplineJustLanded_ = true;
            commitServerSplineArrival(posCanonical, orientation);
        }
        if (owner_.creatureMoveCallbackRef()) {
            owner_.creatureMoveCallbackRef()(data.guid,
                posCanonical.x, posCanonical.y, posCanonical.z, 0);
        }
    } else if (data.moveType == 3 && data.facingTarget != 0) {
        auto target = owner_.getEntityManager().getEntity(data.facingTarget);
        if (target) {
            float dx = target->getX() - entity->getX();
            float dy = target->getY() - entity->getY();
            if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f) {
                float orientation = std::atan2(-dy, dx);
                entity->setOrientation(orientation);
            }
        }
    }
}

void MovementHandler::handleMonsterMoveTransport(network::Packet& packet) {
    if (packet.getRemainingSize() < 8 + 1 + 8 + 12) return;
    uint64_t moverGuid = packet.readUInt64();
    /*uint8_t unk =*/ packet.readUInt8();
    uint64_t transportGuid = packet.readUInt64();

    float localX = packet.readFloat();
    float localY = packet.readFloat();
    float localZ = packet.readFloat();

    auto entity = owner_.getEntityManager().getEntity(moverGuid);
    if (!entity) return;

    if (packet.getReadPos() + 5 > packet.getSize()) {
        if (owner_.getTransportManager()) {
            glm::vec3 localCanonical = owner_.getTransportManager()->serverToTransportLocal(
                transportGuid, glm::vec3(localX, localY, localZ));
            owner_.setTransportAttachment(moverGuid, entity->getType(), transportGuid, localCanonical, false, 0.0f);
            glm::vec3 worldPos = owner_.getTransportManager()->getPlayerWorldPosition(transportGuid, localCanonical);
            entity->setPosition(worldPos.x, worldPos.y, worldPos.z, entity->getOrientation());
            if (entity->getType() == ObjectType::UNIT && owner_.creatureMoveCallbackRef())
                owner_.creatureMoveCallbackRef()(moverGuid, worldPos.x, worldPos.y, worldPos.z, 0);
        }
        return;
    }

    /*uint32_t splineId =*/ packet.readUInt32();
    uint8_t moveType = packet.readUInt8();

    if (moveType == 1) {
        if (owner_.getTransportManager()) {
            glm::vec3 localCanonical = owner_.getTransportManager()->serverToTransportLocal(
                transportGuid, glm::vec3(localX, localY, localZ));
            owner_.setTransportAttachment(moverGuid, entity->getType(), transportGuid, localCanonical, false, 0.0f);
            glm::vec3 worldPos = owner_.getTransportManager()->getPlayerWorldPosition(transportGuid, localCanonical);
            entity->setPosition(worldPos.x, worldPos.y, worldPos.z, entity->getOrientation());
            if (entity->getType() == ObjectType::UNIT && owner_.creatureMoveCallbackRef())
                owner_.creatureMoveCallbackRef()(moverGuid, worldPos.x, worldPos.y, worldPos.z, 0);
        }
        return;
    }

    float facingAngle = entity->getOrientation();
    bool hasFacingSpot = false;
    glm::vec3 facingSpotLocal{0.0f};
    if (moveType == 2) {
        if (packet.getReadPos() + 12 > packet.getSize()) return;
        facingSpotLocal.x = packet.readFloat();
        facingSpotLocal.y = packet.readFloat();
        facingSpotLocal.z = packet.readFloat();
        hasFacingSpot = true;
    } else if (moveType == 3) {
        if (packet.getReadPos() + 8 > packet.getSize()) return;
        uint64_t tgtGuid = packet.readUInt64();
        if (auto tgt = owner_.getEntityManager().getEntity(tgtGuid)) {
            float dx = tgt->getX() - entity->getX();
            float dy = tgt->getY() - entity->getY();
            if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f)
                facingAngle = std::atan2(-dy, dx);
        }
    } else if (moveType == 4) {
        if (packet.getReadPos() + 4 > packet.getSize()) return;
        facingAngle = core::coords::serverToCanonicalYaw(packet.readFloat());
    }

    if (packet.getReadPos() + 4 > packet.getSize()) return;
    uint32_t splineFlags = packet.readUInt32();

    // Consolidated spline body parser
    SplineBlockData spline;
    if (!parseMonsterMoveSplineBody(packet, spline, splineFlags,
                                    glm::vec3(localX, localY, localZ),
                                    /*useTbcUncompressedMask=*/isActiveExpansion("tbc"),
                                    isPreWotlk() ? SplineFlagSet::PreWotlk
                                                 : SplineFlagSet::Wotlk)) {
        return;
    }
    uint32_t duration = spline.duration;
    float destLocalX = spline.hasDest ? spline.destination.x : localX;
    float destLocalY = spline.hasDest ? spline.destination.y : localY;
    float destLocalZ = spline.hasDest ? spline.destination.z : localZ;
    bool hasDest = spline.hasDest;

    // Transport splines also preserve the independently supplied gait.

    if (!owner_.getTransportManager()) {
        LOG_WARNING("SMSG_MONSTER_MOVE_TRANSPORT: TransportManager not available for mover 0x",
                    std::hex, moverGuid, std::dec);
        return;
    }

    glm::vec3 startLocalCanonical = owner_.getTransportManager()->serverToTransportLocal(
        transportGuid, glm::vec3(localX, localY, localZ));

    if (hasFacingSpot) {
        glm::vec3 spotCanonical = owner_.getTransportManager()->serverToTransportLocal(
            transportGuid, facingSpotLocal);
        glm::vec3 refCanonical = hasDest
            ? owner_.getTransportManager()->serverToTransportLocal(
                  transportGuid, glm::vec3(destLocalX, destLocalY, destLocalZ))
            : startLocalCanonical;
        const float dx = spotCanonical.x - refCanonical.x;
        const float dy = spotCanonical.y - refCanonical.y;
        if (dx * dx + dy * dy > 0.0001f) {
            facingAngle = std::atan2(-dy, dx);
        }
    }

    if (hasDest && duration > 0) {
        glm::vec3 destLocalCanonical = owner_.getTransportManager()->serverToTransportLocal(
            transportGuid, glm::vec3(destLocalX, destLocalY, destLocalZ));
        glm::vec3 destWorld  = owner_.getTransportManager()->getPlayerWorldPosition(transportGuid, destLocalCanonical);

        if (moveType == 0) {
            float dx = destLocalCanonical.x - startLocalCanonical.x;
            float dy = destLocalCanonical.y - startLocalCanonical.y;
            if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f)
                facingAngle = std::atan2(-dy, dx);
        }

        owner_.setTransportAttachment(moverGuid, entity->getType(), transportGuid, destLocalCanonical, false, 0.0f);
        entity->startMoveTo(destWorld.x, destWorld.y, destWorld.z, facingAngle, duration / 1000.0f);

        if (entity->getType() == ObjectType::UNIT && owner_.creatureMoveCallbackRef())
            owner_.creatureMoveCallbackRef()(moverGuid, destWorld.x, destWorld.y, destWorld.z, duration);

        LOG_DEBUG("SMSG_MONSTER_MOVE_TRANSPORT: mover=0x", std::hex, moverGuid,
                  " transport=0x", transportGuid, std::dec,
                  " dur=", duration, "ms dest=(", destWorld.x, ",", destWorld.y, ",", destWorld.z, ")");
    } else {
        glm::vec3 startWorld = owner_.getTransportManager()->getPlayerWorldPosition(transportGuid, startLocalCanonical);
        owner_.setTransportAttachment(moverGuid, entity->getType(), transportGuid, startLocalCanonical, false, 0.0f);
        entity->setPosition(startWorld.x, startWorld.y, startWorld.z, facingAngle);
        if (entity->getType() == ObjectType::UNIT && owner_.creatureMoveCallbackRef())
            owner_.creatureMoveCallbackRef()(moverGuid, startWorld.x, startWorld.y, startWorld.z, 0);
    }
}

// ============================================================
// Teleport Handlers
// ============================================================

void MovementHandler::handleTeleportAck(network::Packet& packet) {
    if (!packet.hasFullPackedGuid()) {
        LOG_WARNING("MSG_MOVE_TELEPORT_ACK too short");
        packet.skipAll();
        return;
    }

    // CMaNGOS sends a packed guid here on every expansion, including TBC -
    // confirmed by live packet capture: reading a raw UInt64 instead
    // misaligned every field after it, so the guid never matched the local
    // player and the position update was silently dropped as "remote entity".
    uint64_t guid = packet.readPackedGuid();
    if (!packet.hasRemaining(4)) return;
    uint32_t counter = packet.readUInt32();

    // Three layouts, not two.
    //
    // WotLK writes moveFlags2 as a uint16. TBC writes it as a single byte -
    // that is the "unknown byte, constant 0x04" a live capture found here, and
    // reading it is what made a ground-truth teleport (.go xyz to
    // ironforge-city) decode to the expected x/y/z. Vanilla has no moveFlags2
    // field at all.
    //
    // isPreWotlk() is true for vanilla and TBC alike, so gating the byte on it
    // read one byte too many on vanilla and shifted x, y, z and orientation by
    // a byte each. The coordinates that came out were garbage derived from the
    // same misalignment every time, which is why .tele to three different
    // places all arrived somewhere in Stonetalon. Reported as issue 113.
    const bool taNoFlags2 = isPreWotlk();          // no uint16 moveFlags2
    const bool taByteFlags2 = isActiveExpansion("tbc");  // ...but TBC has a uint8
    const size_t minMoveSz = taNoFlags2
        ? (4 + (taByteFlags2 ? 1u : 0u) + 4 + 4 * 4)
        : (4 + 2 + 4 + 4 * 4);
    if (packet.getRemainingSize() < minMoveSz) {
        LOG_WARNING("MSG_MOVE_TELEPORT_ACK: not enough data for movement info");
        return;
    }

    const uint32_t serverMoveFlags = packet.readUInt32();
    uint16_t serverMoveFlags2 = 0;
    if (!taNoFlags2)
        serverMoveFlags2 = packet.readUInt16();  // moveFlags2 (WotLK only)
    if (taByteFlags2)
        serverMoveFlags2 = packet.readUInt8();   // TBC moveFlags2 precedes movement timestamp.
    uint32_t moveTime = packet.readUInt32();
    float serverX = packet.readFloat();
    float serverY = packet.readFloat();
    float serverZ = packet.readFloat();
    float orientation = packet.readFloat();

    // Parse optional trailing MovementInfo fields (transport, pitch, fallTime, jump, splineElevation).
    const uint32_t wireTransportFlag =
        owner_.getPacketParsers() ? owner_.getPacketParsers()->wireOnTransportFlag() : 0x00000200u;
    if ((serverMoveFlags & wireTransportFlag) != 0) {
        if (taNoFlags2) {
            if (packet.hasRemaining(8 + 16)) {
                (void)packet.readUInt64();
                for (int i = 0; i < 4; ++i) (void)packet.readFloat();
                if (taByteFlags2 && packet.hasRemaining(4)) (void)packet.readUInt32();
            }
        } else if (packet.hasFullPackedGuid()) {
            (void)packet.readPackedGuid();
            if (packet.hasRemaining(16 + 4 + 1)) {
                for (int i = 0; i < 4; ++i) (void)packet.readFloat();
                (void)packet.readUInt32();
                (void)packet.readUInt8();
                if ((serverMoveFlags2 & 0x0200) && packet.hasRemaining(4)) (void)packet.readUInt32();
            }
        }
    }
    float serverPitch = 0.0f;
    if (((serverMoveFlags & (static_cast<uint32_t>(MovementFlags::SWIMMING) |
                             static_cast<uint32_t>(MovementFlags::FLYING))) != 0 ||
         (!taNoFlags2 && (serverMoveFlags2 & 0x20) != 0)) &&
        packet.hasRemaining(4)) {
        serverPitch = packet.readFloat();
    }
    uint32_t serverFallTime = 0;
    if (packet.hasRemaining(4)) {
        serverFallTime = packet.readUInt32();
    }
    const uint32_t wireFallingFlag = (taNoFlags2 && !taByteFlags2) ? 0x00002000u : 0x00001000u;
    if ((serverMoveFlags & wireFallingFlag) != 0 && packet.hasRemaining(16)) {
        for (int i = 0; i < 4; ++i) (void)packet.readFloat();
    }
    float serverSplineElevation = 0.0f;
    if ((!taNoFlags2 || taByteFlags2) && (serverMoveFlags & 0x04000000u) != 0 && packet.hasRemaining(4)) {
        serverSplineElevation = packet.readFloat();
    }
    (void)moveTime;
    (void)serverPitch;
    (void)serverFallTime;
    (void)serverSplineElevation;

    LOG_WARNING("MSG_MOVE_TELEPORT_ACK: guid=0x", std::hex, guid, std::dec,
                " counter=", counter,
                " flags=0x", std::hex, serverMoveFlags, std::dec,
                " pos=(", serverX, ", ", serverY, ", ", serverZ, ")",
                " currentPos=(", movementInfo.x, ", ", movementInfo.y, ", ", movementInfo.z, ")");

    const uint64_t moverGuid =
        clientControlledUnit_ != 0 ? clientControlledUnit_ : owner_.getPlayerGuid();
    if (guid == 0 || guid != moverGuid) {
        glm::vec3 canonical = core::coords::serverToCanonical(glm::vec3(serverX, serverY, serverZ));
        auto entity = owner_.getEntityManager().getEntity(guid);
        if (entity) {
            entity->setPosition(canonical.x, canonical.y, canonical.z,
                                core::coords::serverToCanonicalYaw(orientation));
        }
        LOG_INFO("MSG_MOVE_TELEPORT_ACK for remote entity 0x", std::hex, guid, std::dec, " - ignored for local player");
        return;
    }

    glm::vec3 canonical = core::coords::serverToCanonical(glm::vec3(serverX, serverY, serverZ));

    // A destination that is the map origin itself, which is a server-side
    // area-trigger misfire rather than anywhere anyone goes.
    //
    // This used to be a two-thousand-yard box - |x| and |y| under a thousand
    // on map 0 - and returned from here without acknowledging. Both halves
    // were wrong, and together they are what desynced the player from the
    // server for the rest of the session.
    //
    // The box: canonical swaps x and y off the wire, so that test was a square
    // two thousand yards on a side centred on the origin of Eastern Kingdoms,
    // and Hillsbrad Foothills sits on it. AzerothCore's own game_tele puts
    // Southshore at -853, -533 - inside it. So the hearthstone to the
    // Southshore inn, the Southshore graveyard and the inn's own tavern
    // trigger were all "near-origin misfires".
    //
    // The silence: the server sets a teleport semaphore when it sends this and
    // clears it when the acknowledgement comes back. Until then
    // WorldSession::HandleMovementOpcodes returns at its first line and throws
    // away every movement packet we send. So the note this replaces - that
    // heartbeats from the real position would eventually convince the server -
    // had it exactly backwards: no heartbeat could be heard at all. The client
    // walked on from where it thought it was, the server kept the player where
    // it had put them, no creatures arrived anywhere near the player, and a
    // relog put them back at the server's copy.
    //
    // The acknowledgement is now unconditional. Only the position is refused,
    // and only for a destination within a few yards of the origin, which no
    // legitimate teleport is.
    constexpr float kOriginMisfireRadius = 50.0f;
    const bool originMisfire = owner_.getCurrentMapId() == 0 &&
        std::abs(canonical.x) < kOriginMisfireRadius &&
        std::abs(canonical.y) < kOriginMisfireRadius;

    if (originMisfire) {
        LOG_WARNING("MSG_MOVE_TELEPORT to the map origin canonical=(",
                    canonical.x, ", ", canonical.y, ", ", canonical.z,
                    ") - acknowledging so the server stops discarding our "
                    "movement, then telling it where we really are");
    } else {
        playerServerSplinePendingSettle_ = false;
        playerServerSplineJustLanded_ = false;
        playerServerSplineFlags_ = 0;
        playerServerSplineFacingTarget_ = 0;
        movementInfo.x = canonical.x;
        movementInfo.y = canonical.y;
        movementInfo.z = canonical.z;
        movementInfo.orientation = core::coords::serverToCanonicalYaw(orientation);
        // A teleport moves the player; it revokes nothing the server granted
        // by force packets. Native keeps flying after .tele with .gm fly on
        // (it stays airborne at the destination), and CMaNGOS's own copy of
        // the flags in this packet is 0 there, so the states are the
        // client's to keep. Zeroing every flag dropped flight on each
        // same-map teleport and the character fell. Motion bits are cleared:
        // the client sends them again for keys still held.
        constexpr uint32_t kGrantedStates =
            static_cast<uint32_t>(MovementFlags::CAN_FLY) |
            static_cast<uint32_t>(MovementFlags::FLYING) |
            static_cast<uint32_t>(MovementFlags::LEVITATING) |
            static_cast<uint32_t>(MovementFlags::ROOT) |
            static_cast<uint32_t>(MovementFlags::WATER_WALK) |
            static_cast<uint32_t>(MovementFlags::FEATHER_FALL) |
            static_cast<uint32_t>(MovementFlags::HOVER);
        movementInfo.flags &= kGrantedStates;
    }

    // Clear cast bar on teleport - SpellHandler owns the casting_ flag
    if (owner_.getSpellHandler()) owner_.getSpellHandler()->resetCastState();

    // Suppress area triggers briefly after teleport. A one-shot flag is not
    // enough - the player can leave and re-enter a trigger within seconds and
    // get teleported again before the world has finished loading. Deeprun Tram
    // (map 369) is a narrow hallway with portal triggers close to the spawn,
    // so keep its grace window short enough that exits remain usable.
    const bool deeprunTram = owner_.getCurrentMapId() == 369;
    owner_.activeAreaTriggersRef().clear();
    owner_.areaTriggerCheckTimerRef() = deeprunTram ? -1.0f : -5.0f;
    owner_.areaTriggerSuppressFirstRef() = true;
    owner_.areaTriggerCooldownRef() = deeprunTram ? 1.5f : 10.0f;

    if (owner_.getSocket()) {
        network::Packet ack(wireOpcode(Opcode::MSG_MOVE_TELEPORT_ACK));
        const bool legacyGuidAck =
            isActiveExpansion("classic") || isActiveExpansion("tbc") || isActiveExpansion("turtle");
        if (legacyGuidAck) {
            ack.writeUInt64(moverGuid);
        } else {
            ack.writePackedGuid(moverGuid);
        }
        ack.writeUInt32(counter);
        ack.writeUInt32(moveTime);
        owner_.getSocket()->send(ack);
        LOG_INFO("Sent MSG_MOVE_TELEPORT_ACK response");

        // Immediately tell the server our position so it doesn't keep using
        // stale pre-teleport coordinates for area-trigger / anti-cheat checks.
        sendMovement(Opcode::MSG_MOVE_STOP);
        sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
    }

    // Only where the destination was taken. A misfire leaves the player where
    // they are, so there is no world entry to announce.
    if (!originMisfire && owner_.worldEntryCallbackRef()) {
        owner_.worldEntryCallbackRef()(owner_.currentMapIdRef(), serverX, serverY, serverZ, false);
    }
}

void MovementHandler::sendPendingWorldportAck() {
    if (!worldportAckPending_) return;
    worldportAckPending_ = false;
    if (!owner_.getSocket()) {
        LOG_WARNING("MSG_MOVE_WORLDPORT_ACK not sent: no socket");
        return;
    }
    network::Packet ack(wireOpcode(Opcode::MSG_MOVE_WORLDPORT_ACK));
    owner_.getSocket()->send(ack);
    LOG_INFO("Sent MSG_MOVE_WORLDPORT_ACK");

    // Sync position immediately so the server doesn't keep stale coordinates,
    // except while awaiting a cross-map transport's CREATE_OBJECT2 (sending
    // world-space flags=0 before the destination ship registers strips ONTRANSPORT).
    if (!owner_.hasPendingPlayerTransportWorldTransfer()) {
        sendMovement(Opcode::MSG_MOVE_STOP);
        sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
    }

    owner_.timeSinceLastPingRef() = 0.0f;
    LOG_WARNING("World transfer keepalive: sending immediate ping after MSG_MOVE_WORLDPORT_ACK");
    owner_.sendPing();

    // Refresh out-of-range party/raid member stats after a map transfer:
    // the server broadcasts our stats to teammates on worldport ack, not theirs to us.
    if (owner_.getSocialHandler()) owner_.getSocialHandler()->requestAllPartyMemberStats();
}

void MovementHandler::handleTransferPending(network::Packet& packet) {
    if (packet.getRemainingSize() != 4 && packet.getRemainingSize() != 12)
        throw std::invalid_argument("Invalid SMSG_TRANSFER_PENDING payload size");
    pendingTransportDestinationMap_ = packet.readUInt32();
    pendingTransferTransportEntry_ = 0;
    pendingTransportOriginMap_ = 0xffffffffu;
    if (packet.hasRemaining(8)) {
        pendingTransferTransportEntry_ = packet.readUInt32();
        pendingTransportOriginMap_ = packet.readUInt32();
    }
}

void MovementHandler::handleNewWorld(network::Packet& packet) {
    if (!packet.hasRemaining(20)) {
        LOG_WARNING("SMSG_NEW_WORLD too short");
        return;
    }

    uint32_t mapId = packet.readUInt32();
    float serverX = packet.readFloat();
    float serverY = packet.readFloat();
    float serverZ = packet.readFloat();
    float orientation = packet.readFloat();
    const auto* currentTransport = owner_.getTransportManager()->getTransport(owner_.getPlayerTransportGuid());
    const bool crossMapTransportTransfer = currentTransport &&
        pendingTransferTransportEntry_ == currentTransport->entry &&
        pendingTransferTransportEntry_ != 0 &&
        pendingTransportDestinationMap_ == mapId &&
        pendingTransportOriginMap_ == owner_.getCurrentMapId() && owner_.isOnTransport();
    if (crossMapTransportTransfer) {
        // While riding a cross-continent transport, SMSG_NEW_WORLD carries the
        // player's transport-local coordinates and transport-local orientation
        // (CMaNGOS Transports.cpp sends t_pos.x/y/z/o). Hold them until the
        // same ship is registered on the destination map, then compose them
        // through its new transform.
        const uint64_t transportGuid = owner_.getPlayerTransportGuid();
        const glm::vec3 localOffset =
            owner_.getTransportManager()->serverToTransportLocal(
                transportGuid, glm::vec3(serverX, serverY, serverZ));
        owner_.beginPlayerTransportWorldTransfer(mapId, localOffset, orientation);

        // Predict the ship's arrival coordinates on the destination map so
        // WorldLoader streams the actual ocean tiles rather than world (0,0).
        glm::vec3 predictedCanonical(0.0f);
        if (owner_.getTransportManager()->predictDestinationWorldPosition(
                transportGuid, mapId, localOffset, predictedCanonical)) {
            const glm::vec3 predictedServer =
                core::coords::canonicalToServer(predictedCanonical);
            serverX = predictedServer.x;
            serverY = predictedServer.y;
            serverZ = predictedServer.z;
        }
    } else {
        // A portal, summon or GM teleport off a ship carries world coordinates.
        // Waiting for that ship on the destination map freezes local controls.
        owner_.clearPendingPlayerTransportWorldTransfer();
        owner_.clearPlayerTransport();
    }
    pendingTransferTransportEntry_ = 0;
    pendingTransportDestinationMap_ = pendingTransportOriginMap_ = 0xffffffffu;
    playerServerSplinePendingSettle_ = false;
    playerServerSplineJustLanded_ = false;
    playerServerSplineFlags_ = 0;
    playerServerSplineId_ = 0;
    playerServerSplineFacingTarget_ = 0;
    owner_.resetSentZoneUpdate();
    const uint32_t transferAreaTriggerId = lastAreaTriggerId_;
    lastAreaTriggerId_ = 0;
    postTransferReturnAreaTriggerId_ = findKnownReturnAreaTrigger(transferAreaTriggerId);
    postTransferReturnAreaTriggerSawNear_ = false;
    const bool hasPendingAreaTriggerDestination = pendingAreaTriggerDestinationValid_;
    const uint32_t pendingAreaTriggerDestinationMapId = pendingAreaTriggerDestinationMapId_;
    const glm::vec3 pendingAreaTriggerDestinationServerPos = pendingAreaTriggerDestinationServerPos_;
    const float pendingAreaTriggerDestinationServerO = pendingAreaTriggerDestinationServerO_;
    pendingAreaTriggerDestinationValid_ = false;
    const auto* knownTransferDestination = findKnownAreaTriggerDestination(transferAreaTriggerId, mapId);

    bool transferFallbackValid = false;
    glm::vec3 transferFallbackServerPos(0.0f);
    float transferFallbackServerO = orientation;
    if (hasPendingAreaTriggerDestination && pendingAreaTriggerDestinationMapId == mapId) {
        transferFallbackValid = true;
        transferFallbackServerPos = pendingAreaTriggerDestinationServerPos;
        transferFallbackServerO = pendingAreaTriggerDestinationServerO;
    } else if (knownTransferDestination) {
        transferFallbackValid = true;
        transferFallbackServerPos =
            glm::vec3(knownTransferDestination->serverX,
                      knownTransferDestination->serverY,
                      knownTransferDestination->serverZ);
        transferFallbackServerO = knownTransferDestination->serverO;
    }
    if (transferFallbackValid) {
        worldTransferFallbackValid_ = true;
        worldTransferFallbackMapId_ = mapId;
        worldTransferFallbackTriggerId_ = transferAreaTriggerId;
        worldTransferFallbackCanonicalPos_ = core::coords::serverToCanonical(transferFallbackServerPos);
        worldTransferFallbackCanonicalO_ = core::coords::serverToCanonicalYaw(transferFallbackServerO);
        orientation = transferFallbackServerO;
        LOG_WARNING("World transfer fallback armed: trigger=", transferAreaTriggerId,
                    " map=", mapId,
                    " canonical=(",
                    worldTransferFallbackCanonicalPos_.x, ", ",
                    worldTransferFallbackCanonicalPos_.y, ", ",
                    worldTransferFallbackCanonicalPos_.z, ")");
    } else {
        worldTransferFallbackValid_ = false;
    }

    LOG_INFO("SMSG_NEW_WORLD: mapId=", mapId,
             " pos=(", serverX, ", ", serverY, ", ", serverZ, ")",
             " orient=", orientation);

    glm::vec3 receivedCanonical = core::coords::serverToCanonical(glm::vec3(serverX, serverY, serverZ));
    const bool badEasternKingdomsNearOrigin =
        !crossMapTransportTransfer &&
        isCorruptOriginPosition(mapId, receivedCanonical.x, receivedCanonical.y,
                                receivedCanonical.z);
    if (badEasternKingdomsNearOrigin) {
        if (hasPendingAreaTriggerDestination && pendingAreaTriggerDestinationMapId == mapId) {
            LOG_WARNING("Correcting bad SMSG_NEW_WORLD near-origin destination for area trigger ",
                        transferAreaTriggerId,
                        ": received server=(", serverX, ", ", serverY, ", ", serverZ,
                        ") using pending server=(", pendingAreaTriggerDestinationServerPos.x, ", ",
                        pendingAreaTriggerDestinationServerPos.y, ", ",
                        pendingAreaTriggerDestinationServerPos.z, ")");
            serverX = pendingAreaTriggerDestinationServerPos.x;
            serverY = pendingAreaTriggerDestinationServerPos.y;
            serverZ = pendingAreaTriggerDestinationServerPos.z;
            orientation = pendingAreaTriggerDestinationServerO;
            receivedCanonical = core::coords::serverToCanonical(glm::vec3(serverX, serverY, serverZ));
        } else if (knownTransferDestination) {
            LOG_WARNING("Correcting bad SMSG_NEW_WORLD near-origin destination for area trigger ",
                        transferAreaTriggerId,
                        ": received server=(", serverX, ", ", serverY, ", ", serverZ,
                        ") using server=(", knownTransferDestination->serverX, ", ",
                        knownTransferDestination->serverY, ", ", knownTransferDestination->serverZ, ")");
            serverX = knownTransferDestination->serverX;
            serverY = knownTransferDestination->serverY;
            serverZ = knownTransferDestination->serverZ;
            orientation = knownTransferDestination->serverO;
            receivedCanonical = core::coords::serverToCanonical(glm::vec3(serverX, serverY, serverZ));
        } else {
            LOG_WARNING("SMSG_NEW_WORLD near-origin destination on map 0 without known area trigger fallback: trigger=",
                        transferAreaTriggerId,
                        " server=(", serverX, ", ", serverY, ", ", serverZ, ")");
        }
    }

    const bool isSameMap       = (mapId == owner_.currentMapIdRef());
    const bool isResurrection  = owner_.resurrectPendingRef();
    if (isSameMap && isResurrection) {
        LOG_INFO("SMSG_NEW_WORLD same-map resurrection - skipping world reload");

        glm::vec3 canonical = receivedCanonical;
        movementInfo.x = canonical.x;
        movementInfo.y = canonical.y;
        movementInfo.z = canonical.z;
        movementInfo.orientation = core::coords::serverToCanonicalYaw(orientation);
        movementInfo.flags  = 0;
        movementInfo.flags2 = 0;

        owner_.resurrectPendingRef()       = false;
        owner_.resurrectRequestPendingRef() = false;
        owner_.releasedSpiritRef()         = false;
        owner_.playerDeadRef()             = false;
        owner_.clearReleaseTimer();
        owner_.repopPendingRef()           = false;
        owner_.pendingSpiritHealerGuidRef() = 0;
        owner_.resurrectCasterGuidRef()    = 0;
        owner_.corpseMapIdRef()            = 0;
        owner_.corpsePositionValidRef()    = false;
        owner_.corpseGuidRef()             = 0;
        owner_.clearHostileAttackers();
        owner_.stopAutoAttack();
        owner_.tabCycleStaleRef() = true;
        owner_.resetCastState();

        const bool deeprunTram = owner_.getCurrentMapId() == 369;
        owner_.activeAreaTriggersRef().clear();
        owner_.areaTriggerCheckTimerRef() = deeprunTram ? -1.0f : -5.0f;
        owner_.areaTriggerSuppressFirstRef() = true;
        owner_.areaTriggerCooldownRef() = deeprunTram ? 1.5f : 10.0f;

        if (owner_.getSocket()) {
            network::Packet ack(wireOpcode(Opcode::MSG_MOVE_WORLDPORT_ACK));
            owner_.getSocket()->send(ack);
            LOG_INFO("Sent MSG_MOVE_WORLDPORT_ACK (resurrection)");

            sendMovement(Opcode::MSG_MOVE_STOP);
            sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
            if (owner_.getSocialHandler()) owner_.getSocialHandler()->requestAllPartyMemberStats();
        }
        return;
    }

    owner_.currentMapIdRef() = mapId;
    owner_.inInstanceRef() = false;
    if (owner_.getSocket()) {
        owner_.getSocket()->tracePacketsFor(std::chrono::seconds(12), "new_world");
    }

    glm::vec3 canonical = receivedCanonical;
    movementInfo.x = canonical.x;
    movementInfo.y = canonical.y;
    movementInfo.z = canonical.z;
    movementInfo.orientation = core::coords::serverToCanonicalYaw(orientation);
    movementInfo.flags = 0;
    movementInfo.flags2 = 0;
    serverMovementAllowed_ = true;
    owner_.resurrectPendingRef() = false;
    owner_.resurrectRequestPendingRef() = false;
    onTaxiFlight_ = false;
    taxiMountActive_ = false;
    taxiActivatePending_ = false;
    taxiClientActive_ = false;
    taxiClientPath_.clear();
    taxiServerCompletionPending_ = false;
    taxiRecoverPending_ = false;
    taxiStartGrace_ = 0.0f;
    owner_.currentMountDisplayIdRef() = 0;
    if (owner_.mountCallbackRef()) {
        owner_.mountCallbackRef()(0);
    }

    for (const auto& [guid, entity] : owner_.getEntityManager().getEntities()) {
        if (guid == owner_.getPlayerGuid()) continue;
        if (entity->getType() == ObjectType::UNIT && owner_.creatureDespawnCallbackRef()) {
            owner_.creatureDespawnCallbackRef()(guid);
        } else if ((entity->getType() == ObjectType::PLAYER || entity->getType() == ObjectType::CORPSE) &&
                   owner_.playerDespawnCallbackRef()) {
            owner_.playerDespawnCallbackRef()(guid);
        } else if (entity->getType() == ObjectType::GAMEOBJECT && owner_.gameObjectDespawnCallbackRef()) {
            owner_.gameObjectDespawnCallbackRef()(guid);
        }
    }
    owner_.otherPlayerVisibleItemEntriesRef().clear();
    owner_.otherPlayerVisibleDirtyRef().clear();
    otherPlayerMoveTimeMs_.clear();
    otherPlayerSmoothedIntervalMs_.clear();
    otherPlayerGroundSamples_.clear();
    if (owner_.getSpellHandler()) owner_.getSpellHandler()->clearUnitCastStates();
    owner_.clearCombatText();
    owner_.getEntityManager().clear();
    owner_.clearTaxiNodeStatuses();
    owner_.clearHostileAttackers();
    owner_.worldStatesRef().clear();
    owner_.clearGossipPois();
    owner_.worldStateMapIdRef() = mapId;
    owner_.worldStateZoneIdRef() = 0;
    owner_.worldStateAreaIdRef() = 0;
    owner_.activeAreaTriggersRef().clear();
    const bool deeprunTram = mapId == 369;
    owner_.areaTriggerCheckTimerRef() = deeprunTram ? -1.0f : -5.0f;
    owner_.areaTriggerSuppressFirstRef() = true;
    owner_.areaTriggerCooldownRef() = deeprunTram ? 1.5f : 10.0f;
    owner_.stopAutoAttack();
    owner_.resetCastState();

    // Acknowledged once the destination is ready, not here. Native 2.4.3
    // stays out of the world on the server for its whole loading screen:
    // `debug viewsync status` could not find it from the .tele until 31.7 s,
    // and its own position changed 3 s after that. Acknowledging on receipt
    // put this client in the new map while it was still loading, so the
    // server could teleport it again mid-load (a GM summon did), which native
    // answers as "(offline)". The world entry callback sends it: at once for
    // a same-map transfer, at the start of warmup after a map load.
    worldportAckPending_ = true;

    if (owner_.worldEntryCallbackRef()) {
        owner_.worldEntryCallbackRef()(mapId, serverX, serverY, serverZ, isSameMap);
    }

    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("PLAYER_ENTERING_WORLD", {"0"});
        // ZONE_CHANGED_NEW_AREA is not fired here: the new map is not loaded
        // yet, so GetZoneText would still name the old zone. The renderer
        // announces the new zone once the load resolves it (world_loader).
    }
}

// ============================================================
// Taxi / Flight Path Handlers
// ============================================================

void MovementHandler::loadTaxiDbc() {
    if (taxiDbcLoaded_) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    taxiDbcLoaded_ = true;

    auto nodesDbc = am->loadDBC("TaxiNodes.dbc");
    if (nodesDbc && nodesDbc->isLoaded()) {
        const auto* tnL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("TaxiNodes") : nullptr;
        // Cache field indices before the loop
        const uint32_t tnIdField   = tnL ? (*tnL)["ID"]    : 0;
        const uint32_t tnMapField  = tnL ? (*tnL)["MapID"] : 1;
        const uint32_t tnXField    = tnL ? (*tnL)["X"]     : 2;
        const uint32_t tnYField    = tnL ? (*tnL)["Y"]     : 3;
        const uint32_t tnZField    = tnL ? (*tnL)["Z"]     : 4;
        const uint32_t tnNameField = tnL ? (*tnL)["Name"]  : 5;
        // TaxiNodes.dbc ends with MountCreatureID[0] (Horde) and
        // MountCreatureID[1] (Alliance) -- creature_template entry IDs, NOT
        // CreatureDisplayInfo IDs. They tell us which faction(s) can use a
        // node, never a displayId to pass to CharacterRenderer.
        const uint32_t mountHordeField    = tnL ? (*tnL)["MountDisplayIdHorde"]    : 22;
        const uint32_t mountAllianceField = tnL ? (*tnL)["MountDisplayIdAlliance"] : 23;
        const auto transforms = am->loadDBC("WorldMapTransforms.dbc");
        assert(transforms && transforms->isLoaded() && transforms->getFieldCount() >= 9);
        uint32_t fieldCount = nodesDbc->getFieldCount();
        for (uint32_t i = 0; i < nodesDbc->getRecordCount(); i++) {
            TaxiNode node;
            node.id = nodesDbc->getUInt32(i, tnIdField);
            node.mapId = nodesDbc->getUInt32(i, tnMapField);
            node.x = nodesDbc->getFloat(i, tnXField);
            node.y = nodesDbc->getFloat(i, tnYField);
            node.z = nodesDbc->getFloat(i, tnZField);
            node.displayMapId = node.mapId;
            node.displayX = node.x;
            node.displayY = node.y;
            for (uint32_t row = 0; row < transforms->getRecordCount(); ++row) {
                if (transforms->getUInt32(row, 1) != node.mapId) continue;
                if (node.x < transforms->getFloat(row, 2) || node.x > transforms->getFloat(row, 4) ||
                    node.y < transforms->getFloat(row, 3) || node.y > transforms->getFloat(row, 5)) continue;
                node.displayMapId = transforms->getUInt32(row, 6);
                node.displayX += transforms->getFloat(row, 7);
                node.displayY += transforms->getFloat(row, 8);
                break;
            }
            node.name = nodesDbc->getString(i, tnNameField);
            if (fieldCount > std::max(mountAllianceField, mountHordeField)) {
                node.mountDisplayIdAlliance = nodesDbc->getUInt32(i, mountAllianceField);
                node.mountDisplayIdHorde = nodesDbc->getUInt32(i, mountHordeField);
            }
            uint32_t nodeId = node.id;
            if (nodeId > 0) {
                taxiNodes_[nodeId] = std::move(node);
            }
            if (nodeId == 195) {
                std::string fields;
                for (uint32_t f = 0; f < fieldCount; f++) {
                    fields += std::to_string(f) + ":" + std::to_string(nodesDbc->getUInt32(i, f)) + " ";
                }
                LOG_INFO("TaxiNodes[195] fields: ", fields);
            }
        }
        LOG_INFO("Loaded ", taxiNodes_.size(), " taxi nodes from TaxiNodes.dbc");
    } else {
        LOG_WARNING("Could not load TaxiNodes.dbc");
    }

    auto pathDbc = am->loadDBC("TaxiPath.dbc");
    if (pathDbc && pathDbc->isLoaded()) {
        const auto* tpL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("TaxiPath") : nullptr;
        const uint32_t tpIdField   = tpL ? (*tpL)["ID"]       : 0;
        const uint32_t tpFromField = tpL ? (*tpL)["FromNode"] : 1;
        const uint32_t tpToField   = tpL ? (*tpL)["ToNode"]   : 2;
        const uint32_t tpCostField = tpL ? (*tpL)["Cost"]     : 3;
        for (uint32_t i = 0; i < pathDbc->getRecordCount(); i++) {
            TaxiPathEdge edge;
            edge.pathId = pathDbc->getUInt32(i, tpIdField);
            edge.fromNode = pathDbc->getUInt32(i, tpFromField);
            edge.toNode = pathDbc->getUInt32(i, tpToField);
            edge.cost = pathDbc->getUInt32(i, tpCostField);
            taxiPathEdges_.push_back(edge);
        }
        LOG_INFO("Loaded ", taxiPathEdges_.size(), " taxi path edges from TaxiPath.dbc");
    } else {
        LOG_WARNING("Could not load TaxiPath.dbc");
    }

    auto pathNodeDbc = am->loadDBC("TaxiPathNode.dbc");
    if (pathNodeDbc && pathNodeDbc->isLoaded()) {
        const auto* tpnL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("TaxiPathNode") : nullptr;
        const uint32_t tpnIdField    = tpnL ? (*tpnL)["ID"]        : 0;
        const uint32_t tpnPathField  = tpnL ? (*tpnL)["PathID"]    : 1;
        const uint32_t tpnIndexField = tpnL ? (*tpnL)["NodeIndex"] : 2;
        const uint32_t tpnMapField   = tpnL ? (*tpnL)["MapID"]     : 3;
        const uint32_t tpnXField     = tpnL ? (*tpnL)["X"]         : 4;
        const uint32_t tpnYField     = tpnL ? (*tpnL)["Y"]         : 5;
        const uint32_t tpnZField     = tpnL ? (*tpnL)["Z"]         : 6;
        for (uint32_t i = 0; i < pathNodeDbc->getRecordCount(); i++) {
            TaxiPathNode node;
            node.id = pathNodeDbc->getUInt32(i, tpnIdField);
            node.pathId = pathNodeDbc->getUInt32(i, tpnPathField);
            node.nodeIndex = pathNodeDbc->getUInt32(i, tpnIndexField);
            node.mapId = pathNodeDbc->getUInt32(i, tpnMapField);
            node.x = pathNodeDbc->getFloat(i, tpnXField);
            node.y = pathNodeDbc->getFloat(i, tpnYField);
            node.z = pathNodeDbc->getFloat(i, tpnZField);
            taxiPathNodes_[node.pathId].push_back(node);
        }
        for (auto& [pathId, nodes] : taxiPathNodes_) {
            std::sort(nodes.begin(), nodes.end(),
                [](const TaxiPathNode& a, const TaxiPathNode& b) {
                    return a.nodeIndex < b.nodeIndex;
                });
        }
        LOG_INFO("Loaded ", pathNodeDbc->getRecordCount(), " taxi path waypoints from TaxiPathNode.dbc");
    } else {
        LOG_WARNING("Could not load TaxiPathNode.dbc");
    }
}

void MovementHandler::handleShowTaxiNodes(network::Packet& packet) {
    ShowTaxiNodesData data;
    if (!ShowTaxiNodesParser::parse(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_SHOWTAXINODES");
        return;
    }

    loadTaxiDbc();

    for (uint32_t i = 0; i < TLK_TAXI_MASK_SIZE; ++i) {
        knownTaxiMask_[i] = data.nodeMask[i];
    }
    taxiMaskInitialized_ = true;

    currentTaxiData_ = data;
    taxiNpcGuid_ = data.npcGuid;
    taxiWindowOpen_ = true;
    owner_.closeGossip();
    buildTaxiCostMap();
    auto it = taxiNodes_.find(data.nearestNode);
    if (it != taxiNodes_.end()) {
        LOG_INFO("Taxi node ", data.nearestNode, " mounts: A=", it->second.mountDisplayIdAlliance,
                 " H=", it->second.mountDisplayIdHorde);
    }
    LOG_INFO("Taxi window opened, nearest node=", data.nearestNode);
    // The flight map opens on this and closes on its pair. Neither was fired,
    // so the original interface's map could not appear however complete the
    // functions behind it were.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("TAXIMAP_OPENED", {});
}

void MovementHandler::applyTaxiMountForCurrentNode() {
    if (taxiMountActive_ || !owner_.mountCallbackRef()) return;

    // If the server already sent an authoritative UNIT_FIELD_MOUNTDISPLAYID
    // for this flight, keep it instead of spawning a client-predicted mount.
    if (owner_.currentMountDisplayIdRef() != 0) {
        taxiMountActive_ = true;
        return;
    }

    bool isAlliance = true;
    switch (owner_.playerRaceRef()) {
        case Race::ORC:
        case Race::UNDEAD:
        case Race::TAUREN:
        case Race::TROLL:
        case Race::GOBLIN:
        case Race::BLOOD_ELF:
            isAlliance = false;
            break;
        default:
            isAlliance = true;
            break;
    }

    // TaxiNodes.dbc's MountCreatureID[0/1] are creature_template entry IDs
    // (e.g. 2224 = Horde Wyvern, 541 = Alliance Gryphon), NOT CreatureDisplayInfo
    // IDs (CreatureDisplayInfo 2224 is Character\NightElf\Female\NightElfFemale.m2).
    // Use the DBC-resolved Gryphon/Wyvern displayIds for the brief window before
    // the server's authoritative UNIT_FIELD_MOUNTDISPLAYID arrives.
    const uint32_t gryphonId = owner_.services().gryphonDisplayId;
    const uint32_t wyvernId  = owner_.services().wyvernDisplayId;
    uint32_t mountId = isAlliance ? gryphonId : wyvernId;
    if (mountId == 0) {
        mountId = isAlliance ? wyvernId : gryphonId;
    }
    if (mountId != 0) {
        taxiMountActive_ = true;
        LOG_INFO("Taxi mount apply: displayId=", mountId);
        owner_.mountCallbackRef()(mountId);
    }
}

glm::vec3 MovementHandler::evalTaxiCatmullRom(const glm::vec3& p0, const glm::vec3& p1,
                                               const glm::vec3& p2, const glm::vec3& p3, float t) {
    float t2 = t * t;
    float t3 = t2 * t;
    return 0.5f * (
        (2.0f * p1) +
        (-p0 + p2) * t +
        (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
        (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3
    );
}

void MovementHandler::startClientTaxiPath(const std::vector<uint32_t>& pathNodes) {
    taxiClientPath_.clear();
    taxiClientIndex_ = 0;
    taxiClientActive_ = false;
    taxiClientSegmentProgress_ = 0.0f;

    for (size_t i = 0; i + 1 < pathNodes.size(); i++) {
        uint32_t fromNode = pathNodes[i];
        uint32_t toNode = pathNodes[i + 1];
        uint32_t pathId = 0;
        for (const auto& edge : taxiPathEdges_) {
            if (edge.fromNode == fromNode && edge.toNode == toNode) {
                pathId = edge.pathId;
                break;
            }
        }
        if (pathId == 0) {
            LOG_WARNING("No taxi path found from node ", fromNode, " to ", toNode);
            continue;
        }
        auto pathIt = taxiPathNodes_.find(pathId);
        if (pathIt != taxiPathNodes_.end()) {
            for (const auto& wpNode : pathIt->second) {
                glm::vec3 serverPos(wpNode.x, wpNode.y, wpNode.z);
                glm::vec3 canonical = core::coords::serverToCanonical(serverPos);
                taxiClientPath_.push_back(canonical);
            }
        } else {
            LOG_WARNING("No spline waypoints found for taxi pathId ", pathId);
        }
    }

    if (taxiClientPath_.size() < 2) {
        taxiClientPath_.clear();
        for (uint32_t nodeId : pathNodes) {
            auto nodeIt = taxiNodes_.find(nodeId);
            if (nodeIt == taxiNodes_.end()) continue;
            glm::vec3 serverPos(nodeIt->second.x, nodeIt->second.y, nodeIt->second.z);
            taxiClientPath_.push_back(core::coords::serverToCanonical(serverPos));
        }
    }

    if (taxiClientPath_.size() < 2) {
        LOG_WARNING("Taxi path too short: ", taxiClientPath_.size(), " waypoints");
        return;
    }

    // Precompute each segment's real curve arc length (see taxiClientSegmentArcLengths_'s
    // comment for why - pacing must use this, not the straight-line chord length, to keep
    // total flight duration in line with the server's own identical-speed spline). Sampled
    // numerically since the Catmull-Rom curve has no closed-form arc length; 16 sub-steps
    // is more than enough resolution for a taxi path segment's typical curvature.
    taxiClientSegmentArcLengths_.clear();
    taxiClientSegmentArcLengths_.reserve(taxiClientPath_.size() - 1);
    constexpr int kArcLengthSamples = 16;
    for (size_t i = 0; i + 1 < taxiClientPath_.size(); i++) {
        glm::vec3 p0 = (i > 0) ? taxiClientPath_[i - 1] : taxiClientPath_[i];
        glm::vec3 p1 = taxiClientPath_[i];
        glm::vec3 p2 = taxiClientPath_[i + 1];
        glm::vec3 p3 = (i + 2 < taxiClientPath_.size()) ? taxiClientPath_[i + 2] : taxiClientPath_[i + 1];

        float arcLength = 0.0f;
        glm::vec3 prev = p1;
        for (int s = 1; s <= kArcLengthSamples; s++) {
            float t = static_cast<float>(s) / static_cast<float>(kArcLengthSamples);
            glm::vec3 cur = evalTaxiCatmullRom(p0, p1, p2, p3, t);
            arcLength += glm::length(cur - prev);
            prev = cur;
        }
        taxiClientSegmentArcLengths_.push_back(arcLength);
    }

    // NOTE: this only builds taxiClientPath_ as pending data - it deliberately does
    // NOT snap the player to the path start or set taxiClientActive_. CMSG_ACTIVATETAXI
    // can still be rejected by the server at this point; see activateTaxi()'s comment
    // and beginTaxiFlightMotion(), which does the actual activation once
    // SMSG_ACTIVATETAXIREPLY confirms success.
}

void MovementHandler::beginTaxiFlightMotion() {
    if (taxiClientPath_.size() < 2) return;

    glm::vec3 start = taxiClientPath_[0];
    glm::vec3 dir(0.0f);
    float dirLenSq = 0.0f;
    for (size_t i = 1; i < taxiClientPath_.size(); i++) {
        dir = taxiClientPath_[i] - start;
        dirLenSq = glm::dot(dir, dir);
        if (dirLenSq >= 1e-6f) {
            break;
        }
    }

    float initialOrientation = movementInfo.orientation;
    float initialRenderYaw = movementInfo.orientation;
    float initialPitch = 0.0f;
    float initialRoll = 0.0f;
    if (dirLenSq >= 1e-6f) {
        initialOrientation = std::atan2(dir.y, dir.x);
        glm::vec3 renderDir = core::coords::canonicalToRender(dir);
        initialRenderYaw = std::atan2(renderDir.y, renderDir.x);
        glm::vec3 dirNorm = dir * glm::inversesqrt(dirLenSq);
        initialPitch = std::asin(std::clamp(dirNorm.z, -1.0f, 1.0f));
    }

    movementInfo.x = start.x;
    movementInfo.y = start.y;
    movementInfo.z = start.z;
    movementInfo.orientation = initialOrientation;
    sanitizeMovementForTaxi();

    auto playerEntity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (playerEntity) {
        playerEntity->setPosition(start.x, start.y, start.z, initialOrientation);
    }

    if (owner_.taxiOrientationCallbackRef()) {
        owner_.taxiOrientationCallbackRef()(initialRenderYaw, initialPitch, initialRoll);
    }

    LOG_INFO("Taxi flight started with ", taxiClientPath_.size(), " spline waypoints");
    taxiServerCompletionPending_ = false;
    taxiClientActive_ = true;
}

// Ends the active client-simulated taxi flight. snapToFinalWaypoint controls
// whether the player is teleported to the known landing position first:
// - true: natural completion (the client spline reached its own end) - our
//   own path data is authoritative for where "arrived" means.
// - false: an authoritative server signal (SMSG_DISMOUNT with
//   UNIT_FLAG_TAXI_FLIGHT already cleared, or the equivalent
//   UNIT_FIELD_MOUNTDISPLAYID update) arrived ahead of our own spline
//   finishing.
//
//   The server's stop point may not match our path's precomputed final
//   waypoint - e.g. a genuinely interrupted/mid-route stop - so this does
//   NOT unconditionally snap there. But per AzerothCore's own
//   FlightPathMovementGenerator::DoFinalize() (confirmed by reading its
//   source): "update z position to ground ... this prevent cheating with
//   landing point at lags when client side flight end early in comparison
//   server side" - the server itself anticipates exactly this scenario and
//   corrects the player's own authoritative position to the true
//   destination on the terminal leg. So: if we're within a generous sanity
//   distance of our own known final waypoint (kAuthoritativeLandingSnapDist),
//   treat this as that same normal "client finished slightly early" case
//   and snap there - safety net for whatever spline/server pacing drift
//   remains despite arc-length-parameterizing taxiClientPath_'s pacing (see
//   taxiClientSegmentArcLengths_). Beyond the sanity distance, stay
//   conservative and leave the player where the spline currently has them,
//   per the original caution.
//
// The "known final waypoint" itself is taxiNodes_[taxiDestNodeId_]'s own
// registered position (TaxiNodes.dbc), NOT taxiClientPath_.back() (the last
// entry of the separate TaxiPathNode.dbc waypoint trace) - live-confirmed
// the two can disagree by 100+ yards, since a taxi path's waypoint trace
// doesn't necessarily terminate exactly on the destination node's actual
// coordinate. TaxiNodes.dbc's own position is what GM teleports/.gps
// validated as accurate throughout this whole effort, so it's the correct
// "true destination" to trust here. Falls back to taxiClientPath_.back()
// only if the destination node can't be resolved for some reason.
void MovementHandler::finishClientTaxiFlight(bool snapToFinalWaypoint) {
    glm::vec3 landingPos(0.0f);
    bool haveLandingPos = false;
    auto destNodeIt = taxiNodes_.find(taxiDestNodeId_);
    if (destNodeIt != taxiNodes_.end()) {
        landingPos = core::coords::serverToCanonical(
            glm::vec3(destNodeIt->second.x, destNodeIt->second.y, destNodeIt->second.z));
        haveLandingPos = true;
    } else if (!taxiClientPath_.empty()) {
        landingPos = taxiClientPath_.back();
        haveLandingPos = true;
    }

    if (!snapToFinalWaypoint && haveLandingPos) {
        constexpr float kAuthoritativeLandingSnapDist = 300.0f;
        glm::vec3 gap = landingPos - glm::vec3(movementInfo.x, movementInfo.y, movementInfo.z);
        if (glm::length(gap) <= kAuthoritativeLandingSnapDist) {
            LOG_INFO("Taxi landing (authoritative early completion): within sanity "
                     "distance of known final waypoint, snapping there instead of "
                     "current spline position (gap=", glm::length(gap), ")");
            snapToFinalWaypoint = true;
        }
    }
    if (snapToFinalWaypoint && haveLandingPos) {
        auto playerEntity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
        if (playerEntity) {
            playerEntity->setPosition(landingPos.x, landingPos.y, landingPos.z,
                                      movementInfo.orientation);
        }
        movementInfo.x = landingPos.x;
        movementInfo.y = landingPos.y;
        movementInfo.z = landingPos.z;
        // Application's own per-frame render-position sync only runs while onTaxi
        // is true (see its "Sync character render position" block) - by the time
        // this function returns, onTaxiFlight_/taxiMountActive_ are already false,
        // so that sync won't pick up this correction. Push it to the renderer
        // directly instead - see playerPositionCorrectionCallbackRef()'s comment.
        if (owner_.playerPositionCorrectionCallbackRef()) {
            owner_.playerPositionCorrectionCallbackRef()(landingPos.x, landingPos.y, landingPos.z);
        }
        LOG_INFO("Taxi landing: snapped to final waypoint (",
                 landingPos.x, ", ", landingPos.y, ", ", landingPos.z, ")");
    }
    taxiClientActive_ = false;
    onTaxiFlight_ = false;
    taxiLandingCooldown_ = 2.0f;
    if (taxiMountActive_ && owner_.mountCallbackRef()) {
        owner_.mountCallbackRef()(0);
    }
    taxiMountActive_ = false;
    owner_.currentMountDisplayIdRef() = 0;
    // Some WotLK servers expose the taxi mount through vehicle data.
    // Clear that cached ID at landing so the dismount control does not
    // remain visible after the flight has completed.
    owner_.vehicleIdRef() = 0;
    taxiClientPath_.clear();
    taxiDestNodeId_ = 0;
    taxiServerCompletionPending_ = false;
    taxiRecoverPending_ = false;
    movementInfo.flags = 0;
    movementInfo.flags2 = 0;
    const uint32_t doneSplineId = playerServerSplineId_;
    playerServerSplineId_ = 0;
    if (owner_.getSocket()) {
        sendSplineDone(doneSplineId);
        sendMovement(Opcode::MSG_MOVE_STOP);
        sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
    }
    LOG_INFO("Taxi flight landed (client path)");
}

void MovementHandler::deferServerTaxiCompletion() {
    if (!taxiClientActive_) return;
    taxiServerCompletionPending_ = true;
}

bool MovementHandler::isNearTaxiDestination(float maxDistance) const {
    if (!taxiClientActive_ || taxiClientPath_.empty()) return false;

    const glm::vec3& destination = taxiClientPath_.back();
    const float dx = movementInfo.x - destination.x;
    const float dy = movementInfo.y - destination.y;
    const float dz = movementInfo.z - destination.z;
    return dx * dx + dy * dy + dz * dz <= maxDistance * maxDistance;
}

void MovementHandler::updateClientTaxi(float deltaTime) {
    if (dismountGraceRemaining_ > 0.0f) {
        dismountGraceRemaining_ -= deltaTime;
    }

    // Live-confirmed: a CMSG_ACTIVATETAXI the server can't make sense of (e.g.
    // a stale start node vs. the player's actual position) can go completely
    // unanswered - no SMSG_ACTIVATETAXIREPLY at all, success or failure. Before
    // activation was deferred to the reply (see activateTaxi()'s comment), the
    // speculative flight start accidentally "recovered" from this since it
    // never waited on a reply in the first place. Now that it correctly does,
    // a dropped reply left taxiActivatePending_ true forever - every future
    // activateTaxi() call silently no-ops on its pending-guard, permanently
    // soft-locking the player's taxi system until relog. Time out and clear
    // pending state the same way an explicit failure reply would.
    if (taxiActivatePending_) {
        taxiActivateTimer_ += deltaTime;
        if (taxiActivateTimer_ > kTaxiActivateReplyTimeoutSeconds) {
            LOG_WARNING("Taxi activation reply timed out after ",
                        kTaxiActivateReplyTimeoutSeconds, "s - clearing pending state");
            taxiActivatePending_ = false;
            taxiActivateTimer_ = 0.0f;
            taxiClientPath_.clear();
            taxiClientIndex_ = 0;
            taxiClientSegmentProgress_ = 0.0f;
            if (taxiMountActive_ && owner_.mountCallbackRef()) {
                owner_.mountCallbackRef()(0);
            }
            taxiMountActive_ = false;
            onTaxiFlight_ = false;
        }
    }

    if (!taxiClientActive_ || taxiClientPath_.size() < 2) return;
    auto playerEntity = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());

    if (taxiClientIndex_ + 1 >= taxiClientPath_.size()) {
        finishClientTaxiFlight(/*snapToFinalWaypoint=*/true);
        return;
    }

    float remainingDistance = taxiClientSegmentProgress_ + (taxiClientSpeed_ * deltaTime);
    glm::vec3 start(0.0f);
    glm::vec3 end(0.0f);
    glm::vec3 dir(0.0f);
    float segmentLen = 0.0f;
    float t = 0.0f;

    while (true) {
        if (taxiClientIndex_ + 1 >= taxiClientPath_.size()) {
            finishClientTaxiFlight(/*snapToFinalWaypoint=*/true);
            return;
        }

        start = taxiClientPath_[taxiClientIndex_];
        end = taxiClientPath_[taxiClientIndex_ + 1];
        dir = end - start;
        float segLenSq = glm::dot(dir, dir);

        if (segLenSq < 1e-4f) {
            taxiClientIndex_++;
            continue;
        }
        // Pace by the curve's real arc length, not the straight-line chord -
        // see taxiClientSegmentArcLengths_'s comment. Fall back to the chord
        // length only if the precomputed array is somehow missing/stale.
        segmentLen = (taxiClientIndex_ < taxiClientSegmentArcLengths_.size())
            ? taxiClientSegmentArcLengths_[taxiClientIndex_]
            : std::sqrt(segLenSq);

        if (remainingDistance >= segmentLen) {
            remainingDistance -= segmentLen;
            taxiClientIndex_++;
            taxiClientSegmentProgress_ = 0.0f;
            continue;
        }

        taxiClientSegmentProgress_ = remainingDistance;
        t = taxiClientSegmentProgress_ / segmentLen;
        break;
    }

    glm::vec3 p0 = (taxiClientIndex_ > 0) ? taxiClientPath_[taxiClientIndex_ - 1] : start;
    glm::vec3 p1 = start;
    glm::vec3 p2 = end;
    glm::vec3 p3 = (taxiClientIndex_ + 2 < taxiClientPath_.size()) ?
                   taxiClientPath_[taxiClientIndex_ + 2] : end;

    glm::vec3 nextPos = evalTaxiCatmullRom(p0, p1, p2, p3, t);

    float t2 = t * t;
    glm::vec3 tangent = 0.5f * (
        (-p0 + p2) +
        2.0f * (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t +
        3.0f * (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t2
    );
    float tangentLenSq = glm::dot(tangent, tangent);
    if (tangentLenSq < 1e-8f) {
        tangent = dir;
        tangentLenSq = glm::dot(tangent, tangent);
        if (tangentLenSq < 1e-8f) {
            tangent = glm::vec3(std::cos(movementInfo.orientation), std::sin(movementInfo.orientation), 0.0f);
            tangentLenSq = 1.0f; // unit vector
        }
    }

    float targetOrientation = std::atan2(tangent.y, tangent.x);

    glm::vec3 tangentNorm = tangent * glm::inversesqrt(std::max(tangentLenSq, 1e-8f));
    float pitch = std::asin(std::clamp(tangentNorm.z, -1.0f, 1.0f));

    float currentOrientation = movementInfo.orientation;
    float orientDiff = targetOrientation - currentOrientation;
    while (orientDiff > core::coords::PI) orientDiff -= core::coords::TWO_PI;
    while (orientDiff < -core::coords::PI) orientDiff += core::coords::TWO_PI;
    float roll = -orientDiff * 2.5f;
    roll = std::clamp(roll, -0.7f, 0.7f);

    float smoothOrientation = currentOrientation + orientDiff * std::min(1.0f, deltaTime * 3.0f);

    if (playerEntity) {
        playerEntity->setPosition(nextPos.x, nextPos.y, nextPos.z, smoothOrientation);
    }
    movementInfo.x = nextPos.x;
    movementInfo.y = nextPos.y;
    movementInfo.z = nextPos.z;
    movementInfo.orientation = smoothOrientation;

    // A server completion packet can arrive much earlier than the local DBC
    // spline endpoint (observed on CMaNGOS), and it is commonly sent only once.
    // Do not land at the packet's early position, but also do not discard it:
    // consume it inside a small landing radius so the mount comes off promptly
    // rather than lingering through the tail of a mismatched local path.
    if (taxiServerCompletionPending_ && isNearTaxiDestination()) {
        finishClientTaxiFlight(/*snapToFinalWaypoint=*/true);
        return;
    }

    if (owner_.taxiOrientationCallbackRef()) {
        glm::vec3 renderTangent = core::coords::canonicalToRender(tangent);
        float renderYaw = std::atan2(renderTangent.y, renderTangent.x);
        owner_.taxiOrientationCallbackRef()(renderYaw, pitch, roll);
    }
}

void MovementHandler::handleActivateTaxiReply(network::Packet& packet) {
    ActivateTaxiReplyData data;
    if (!ActivateTaxiReplyParser::parse(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_ACTIVATETAXIREPLY");
        return;
    }

    // Whether a reply arrived at all is the first thing worth knowing when a
    // flight does not happen, and it was only ever said at info level.
    LOG_WARNING("SMSG_ACTIVATETAXIREPLY: result=", data.result,
                " pending=", taxiActivatePending_);

    if (!taxiActivatePending_) {
        LOG_DEBUG("Ignoring stray taxi reply: result=", data.result);
        return;
    }

    if (data.result == 0) {
        if (onTaxiFlight_ && !taxiActivatePending_) {
            return;
        }
        onTaxiFlight_ = true;
        taxiStartGrace_ = std::max(taxiStartGrace_, 2.0f);
        sanitizeMovementForTaxi();
        // Closed here rather than through closeTaxi, which would clear the taxi
        // mount that is about to be applied - but the event has to be sent all
        // the same, with closeTaxi's own guard: the flight map hides on this,
        // and setting the flag alone left FrameXML's open for the whole flight.
        const bool taxiWasOpen = taxiWindowOpen_;
        taxiWindowOpen_ = false;
        if (taxiWasOpen && owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("TAXIMAP_CLOSED", {});
        }
        taxiActivatePending_ = false;
        taxiActivateTimer_ = 0.0f;
        applyTaxiMountForCurrentNode();
        // Now that the server has confirmed, actually move the player to the path
        // start and start advancing the spline (see activateTaxi()'s comment).
        beginTaxiFlightMotion();
        if (owner_.getSocket()) {
            sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
        }
        LOG_INFO("Taxi flight started!");
    } else {
        if (onTaxiFlight_ || taxiClientActive_) {
            LOG_WARNING("Ignoring stale taxi failure reply while flight is active: result=", data.result);
            taxiActivatePending_ = false;
            taxiActivateTimer_ = 0.0f;
            return;
        }
        LOG_WARNING("Taxi activation failed, result=", data.result);
        static constexpr const char* kTaxiErrors[] = {
            nullptr,                          // 0 = ERR_TAXIOK
            "ERR_TAXIUNSPECIFIEDSERVERERROR", // 1
            "ERR_TAXINOSUCHPATH",             // 2
            "ERR_TAXINOTENOUGHMONEY",         // 3
            "ERR_TAXITOOFARAWAY",             // 4
            "ERR_TAXINOVENDORNEARBY",         // 5
            "ERR_TAXINOTVISITED",             // 6
            "ERR_TAXIPLAYERBUSY",             // 7
            "ERR_TAXIPLAYERALREADYMOUNTED",   // 8
            "ERR_TAXIPLAYERSHAPESHIFTED",     // 9
            "ERR_TAXIPLAYERMOVING",           // 10
            "ERR_TAXISAMENODE",               // 11
            "ERR_TAXINOTSTANDING",            // 12
        };
        if (data.result > 0 && data.result < std::size(kTaxiErrors)) {
            owner_.errorGlobal(kTaxiErrors[data.result]);
        } else {
            owner_.errorGlobal("ERR_TAXIUNSPECIFIEDSERVERERROR");
        }
        taxiActivatePending_ = false;
        taxiActivateTimer_ = 0.0f;
        // Clear the pending path data built speculatively by activateTaxi() -
        // it was never committed (taxiClientActive_ never went true), but drop it
        // explicitly so a retry can't somehow pick up stale waypoints.
        taxiClientPath_.clear();
        taxiClientIndex_ = 0;
        taxiClientSegmentProgress_ = 0.0f;
        taxiDestNodeId_ = 0;
        if (taxiMountActive_ && owner_.mountCallbackRef()) {
            owner_.mountCallbackRef()(0);
        }
        taxiMountActive_ = false;
        onTaxiFlight_ = false;
    }
}

void MovementHandler::closeTaxi() {
    const bool wasOpen = taxiWindowOpen_;
    taxiWindowOpen_ = false;
    // Only when it was actually open: closeTaxi is also reached on paths that
    // never opened a window, and the flight map hides itself on this.
    if (wasOpen && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("TAXIMAP_CLOSED", {});
    }

    if (taxiActivatePending_ || onTaxiFlight_ || taxiClientActive_) {
        return;
    }

    if (taxiMountActive_ && owner_.mountCallbackRef()) {
        LOG_INFO("closeTaxi: clearing taxi mount");
        owner_.mountCallbackRef()(0);
    }
    taxiMountActive_ = false;

    taxiActivatePending_ = false;
    onTaxiFlight_ = false;

    taxiLandingCooldown_ = 2.0f;
}

void MovementHandler::buildTaxiCostMap() {
    taxiCostMap_.clear();
    taxiPrevMap_.clear();
    uint32_t startNode = currentTaxiData_.nearestNode;
    if (startNode == 0) return;

    const float discountMulti = owner_.getTaxiReputationMultiplier(taxiNpcGuid_);
    struct AdjEntry { uint32_t node; uint32_t cost; };
    std::unordered_map<uint32_t, std::vector<AdjEntry>> adj;
    for (const auto& edge : taxiPathEdges_) {
        adj[edge.fromNode].push_back({
            .node = edge.toNode,
            .cost = discountedTaxiLegCost(edge.cost, discountMulti)
        });
    }

    std::deque<uint32_t> queue;
    queue.push_back(startNode);
    taxiCostMap_[startNode] = 0;

    while (!queue.empty()) {
        uint32_t cur = queue.front();
        queue.pop_front();
        for (const auto& next : adj[cur]) {
            // Flights only route through nodes the player has discovered -
            // the server rejects paths crossing unknown nodes, so a cost map
            // built over them would show routes/prices the server won't honor.
            if (!currentTaxiData_.isNodeKnown(next.node)) continue;
            if (taxiCostMap_.find(next.node) == taxiCostMap_.end()) {
                taxiCostMap_[next.node] = taxiCostMap_[cur] + next.cost;
                taxiPrevMap_[next.node] = cur;
                queue.push_back(next.node);
            }
        }
    }
}

uint32_t MovementHandler::getTaxiCostTo(uint32_t destNodeId) const {
    auto it = taxiCostMap_.find(destNodeId);
    return (it != taxiCostMap_.end()) ? it->second : 0;
}

bool MovementHandler::hasTaxiRouteTo(uint32_t destNodeId) const {
    return destNodeId != currentTaxiData_.nearestNode &&
           taxiCostMap_.find(destNodeId) != taxiCostMap_.end();
}

std::vector<uint32_t> MovementHandler::getTaxiRouteTo(uint32_t destNodeId) const {
    std::vector<uint32_t> route;
    if (!hasTaxiRouteTo(destNodeId)) return route;

    uint32_t startNode = currentTaxiData_.nearestNode;
    uint32_t cur = destNodeId;
    while (cur != startNode) {
        route.push_back(cur);
        auto it = taxiPrevMap_.find(cur);
        if (it == taxiPrevMap_.end() || route.size() > taxiPrevMap_.size()) {
            return {};  // broken chain - should not happen with a consistent BFS
        }
        cur = it->second;
    }
    route.push_back(startNode);
    std::reverse(route.begin(), route.end());
    return route;
}

void MovementHandler::activateTaxi(uint32_t destNodeId) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;

    if (taxiActivatePending_ || onTaxiFlight_) {
        return;
    }

    uint32_t startNode = currentTaxiData_.nearestNode;
    if (startNode == 0 || destNodeId == 0 || startNode == destNodeId) return;

    taxiDestNodeId_ = destNodeId;

    if (owner_.isMounted()) {
        LOG_INFO("Taxi activate: dismounting current mount");
        if (owner_.mountCallbackRef()) owner_.mountCallbackRef()(0);
        owner_.currentMountDisplayIdRef() = 0;
        dismount();
    }

    {
        auto destIt = taxiNodes_.find(destNodeId);
        if (destIt != taxiNodes_.end() && !destIt->second.name.empty()) {
            taxiDestName_ = destIt->second.name;
        } else {
            taxiDestName_.clear();
        }
    }

    // The route the cost map already worked out, rather than a second search of
    // the same graph.
    //
    // The one here searched every edge, including those reaching nodes the
    // player has never been to. The server refuses a flight the moment one
    // appears in the list - ERR_TAXINOTVISITED, checked node by node - so a
    // route through an undiscovered stop is turned down outright rather than
    // flown badly. buildTaxiCostMap already skips those, which is why the price
    // quoted came from a route this then declined to use.
    std::vector<uint32_t> path = getTaxiRouteTo(destNodeId);

    if (path.size() < 2) {
        LOG_WARNING("No taxi route through discovered nodes from ", startNode,
                    " to ", destNodeId);
        owner_.errorGlobal("ERR_TAXINOSUCHPATH");
        return;
    }

    LOG_INFO("Taxi path: ", path.size(), " nodes, from ", startNode, " to ", destNodeId);

    // At warning level: the log carries nothing below it, and a flight that
    // goes wrong is otherwise reported with the request that caused it
    // invisible. A guid of zero here means no flight master was recorded, and
    // the server has nothing to answer.
    LOG_WARNING("Taxi activate: npc=0x", std::hex, taxiNpcGuid_, std::dec,
                " start=", startNode, " dest=", destNodeId,
                " pathLen=", path.size());
    if (!path.empty()) {
        std::string pathStr;
        for (size_t i = 0; i < path.size(); i++) {
            pathStr += std::to_string(path[i]);
            if (i + 1 < path.size()) pathStr += "->";
        }
        LOG_INFO("Taxi path nodes: ", pathStr);
    }

    uint32_t totalCost = getTaxiCostTo(destNodeId);
    LOG_INFO("Taxi activate: start=", startNode, " dest=", destNodeId, " cost=", totalCost);

    // A route of more than two nodes has to go as ACTIVATETAXIEXPRESS with the
    // whole path. CMSG_ACTIVATETAXI carries only a source and a destination,
    // and the server answers it by looking for a single TaxiPath joining the
    // two - so anything needing an intermediate stop has no such path, gets no
    // reply, and times out. Stormwind to Westfall is one hop and worked;
    // everything further did not.
    if (path.size() > 2) {
        auto expressPkt =
            ActivateTaxiExpressPacket::build(taxiNpcGuid_, totalCost, path, isPreWotlk());
        owner_.getSocket()->send(expressPkt);
        LOG_WARNING("Taxi activate: sent EXPRESS for ", path.size(),
                    " nodes (a multi-hop route has no single path to ask for)");
    } else {
        auto basicPkt = ActivateTaxiPacket::build(taxiNpcGuid_, startNode, destNodeId);
        owner_.getSocket()->send(basicPkt);
    }

    // The window closes on the request, not on the reply, and FrameXML's taxi
    // frame only hides on the event. Clearing the flag alone closes this
    // client's own map and node list, which poll it, and leaves TaxiFrame up
    // for the whole flight - the reply's own send of this event cannot cover it,
    // because its guard reads the flag this line has already cleared.
    const bool taxiWasOpen = taxiWindowOpen_;
    taxiWindowOpen_ = false;
    if (taxiWasOpen && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("TAXIMAP_CLOSED", {});
    }
    taxiActivatePending_ = true;
    taxiActivateTimer_ = 0.0f;
    // Do NOT mount, set onTaxiFlight_, or activate the client spline here.
    // CMSG_ACTIVATETAXI can be rejected by the server (insufficient gold, invalid
    // route, distance/state restrictions). Starting the flight speculatively meant
    // a rejection reply became indistinguishable from a stale/duplicate one once
    // updateClientTaxi() started running unconditionally every frame - the client
    // would just keep flying an unauthorized route. Everything that actually starts
    // the flight (mount, onTaxiFlight_, taxiClientActive_) now happens only in the
    // success branch of handleActivateTaxiReply(), once the server confirms.
    // taxiClientPath_ is still built below as pending data - see
    // startClientTaxiPath()'s comment.
    if (owner_.getSocket()) {
        sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
    }

    if (owner_.taxiPrecacheCallbackRef()) {
        std::vector<glm::vec3> previewPath;
        for (size_t i = 0; i + 1 < path.size(); i++) {
            uint32_t fromNode = path[i];
            uint32_t toNode = path[i + 1];
            uint32_t pathId = 0;
            for (const auto& edge : taxiPathEdges_) {
                if (edge.fromNode == fromNode && edge.toNode == toNode) {
                    pathId = edge.pathId;
                    break;
                }
            }
            if (pathId == 0) continue;
            auto pathIt = taxiPathNodes_.find(pathId);
            if (pathIt != taxiPathNodes_.end()) {
                for (const auto& wpNode : pathIt->second) {
                    glm::vec3 serverPos(wpNode.x, wpNode.y, wpNode.z);
                    glm::vec3 canonical = core::coords::serverToCanonical(serverPos);
                    previewPath.push_back(canonical);
                }
            }
        }
        if (previewPath.size() >= 2) {
            owner_.taxiPrecacheCallbackRef()(previewPath);
        }
    }

    if (owner_.taxiFlightStartCallbackRef()) {
        owner_.taxiFlightStartCallbackRef()();
    }
    startClientTaxiPath(path);
}

// ============================================================
// Area Trigger Detection (moved from GameHandler)
// ============================================================

void MovementHandler::loadAreaTriggerDbc() {
    if (owner_.areaTriggerDbcLoadedRef()) return;

    auto* am = owner_.services().assetManager;
    // Don't latch "loaded" until the asset manager is actually ready - the
    // first checkAreaTriggers() tick can land well before asset manager
    // init finishes (observed in headless mode), and latching here first
    // would permanently strand areaTriggersRef() empty with no retry and
    // no warning, silently disabling every area trigger for the process's
    // lifetime.
    if (!am || !am->isInitialized()) return;
    owner_.areaTriggerDbcLoadedRef() = true;

    auto dbc = am->loadDBC("AreaTrigger.dbc");
    if (!dbc || !dbc->isLoaded()) {
        LOG_WARNING("Failed to load AreaTrigger.dbc");
        return;
    }

    owner_.areaTriggersRef().reserve(dbc->getRecordCount());
    for (uint32_t i = 0; i < dbc->getRecordCount(); i++) {
        GameHandler::AreaTriggerEntry at;
        at.id     = dbc->getUInt32(i, 0);
        at.mapId  = dbc->getUInt32(i, 1);
        // DBC stores positions in server/wire format (X=west, Y=north) - swap to canonical
        at.x = dbc->getFloat(i, 3);  // canonical X (north) = DBC field 3 (Y_wire)
        at.y = dbc->getFloat(i, 2);  // canonical Y (west)  = DBC field 2 (X_wire)
        at.z = dbc->getFloat(i, 4);
        at.radius    = dbc->getFloat(i, 5);
        at.boxLength = dbc->getFloat(i, 6);
        at.boxWidth  = dbc->getFloat(i, 7);
        at.boxHeight = dbc->getFloat(i, 8);
        at.boxYaw    = dbc->getFloat(i, 9);
        owner_.areaTriggersRef().push_back(at);
    }

    LOG_DEBUG("Loaded ", owner_.areaTriggersRef().size(), " area triggers from AreaTrigger.dbc");
}

void MovementHandler::checkAreaTriggers() {
    if (!owner_.isInWorld()) return;
    if (onTaxiFlight_ || taxiClientActive_) return;

    loadAreaTriggerDbc();
    if (owner_.areaTriggersRef().empty()) return;

    const float px = movementInfo.x;
    const float py = movementInfo.y;
    const float pz = movementInfo.z;

    // Sanity: if position is near map origin on Eastern Kingdoms (map 0),
    // something has corrupted movementInfo - skip area trigger check to
    // avoid firing Alterac/Hillsbrad triggers and causing a rogue teleport.
    if (isCorruptOriginPosition(owner_.getCurrentMapId(), px, py, pz)) {
        if (!restoreWorldTransferFallbackIfNearOrigin("checkAreaTriggers")) {
            LOG_WARNING("checkAreaTriggers: position near map origin (", px, ", ", py, ", ", pz,
                        ") on map 0 - skipping to avoid rogue teleport. onTransport=",
                        owner_.isOnTransport(), " transportGuid=0x", std::hex,
                        owner_.playerTransportGuidRef(), std::dec);
            return;
        }
    }

    const float checkedPx = movementInfo.x;
    const float checkedPy = movementInfo.y;
    const float checkedPz = movementInfo.z;

    // Swept-path samples: also test points between the previous check position
    // and the current one, so fast (mounted) movement cannot step across a
    // small portal box between 0.25s polls - the Deeprun entrance trigger only
    // fired intermittently when ridden into at mount speed.
    glm::vec3 sweepSamples[10];
    int sweepCount = 0;
    {
        const glm::vec3 cur(checkedPx, checkedPy, checkedPz);
        const bool sameMap = lastAreaTriggerCheckValid_ &&
                             lastAreaTriggerCheckMapId_ == owner_.currentMapIdRef();
        if (sameMap) {
            const glm::vec3 d = cur - lastAreaTriggerCheckPos_;
            const float movedSq = d.x * d.x + d.y * d.y + d.z * d.z;
            // Skip sweep on teleport-sized jumps; only bridge normal movement.
            if (movedSq > 1.0f && movedSq < 50.0f * 50.0f) {
                const float moved = std::sqrt(movedSq);
                const int steps = std::min(8, static_cast<int>(moved));
                for (int s = 1; s <= steps; ++s) {
                    const float t = static_cast<float>(s) / static_cast<float>(steps + 1);
                    sweepSamples[sweepCount++] = lastAreaTriggerCheckPos_ + d * t;
                }
            }
        }
        sweepSamples[sweepCount++] = cur;
        lastAreaTriggerCheckPos_ = cur;
        lastAreaTriggerCheckMapId_ = owner_.currentMapIdRef();
        lastAreaTriggerCheckValid_ = true;
    }

    // Time-based cooldown after teleport/world entry - suppress ALL trigger
    // firing (not just the first check) to prevent re-entry from immediately
    // sending us to a wrong destination.
    const bool cooldownActive = owner_.areaTriggerCooldownRef() > 0.0f;

    // On first check after map transfer, just mark which triggers we're inside
    // without firing them - prevents exit portal from immediately sending us back
    bool suppressFirst = owner_.areaTriggerSuppressFirstRef();
    if (suppressFirst) {
        owner_.areaTriggerSuppressFirstRef() = false;
    }

    for (const auto& at : owner_.areaTriggersRef()) {
        if (at.mapId != owner_.currentMapIdRef()) continue;

        auto insideTrigger = [&at](float qx, float qy, float qz) -> bool {
            if (at.radius > 0.0f) {
                // Sphere trigger - use actual DBC radius
                float dx = qx - at.x;
                float dy = qy - at.y;
                float dz = qz - at.z;
                float distSq = dx * dx + dy * dy + dz * dz;
                return distSq <= at.radius * at.radius;
            }
            if (at.boxLength > 0.0f || at.boxWidth > 0.0f || at.boxHeight > 0.0f) {
                // Box trigger. AreaTrigger.dbc stores box axes in server-space
                // X/Y. The trigger center is cached in canonical space, so swap
                // deltas back to server-space before applying length/width/yaw.
                float serverDx = qy - at.y;
                float serverDy = qx - at.x;
                float dz = qz - at.z;

                // Rotate into box-local space
                float cosYaw = std::cos(-at.boxYaw);
                float sinYaw = std::sin(-at.boxYaw);
                float localX = serverDx * cosYaw - serverDy * sinYaw;
                float localY = serverDx * sinYaw + serverDy * cosYaw;

                return std::abs(localX) <= at.boxLength * 0.5f &&
                       std::abs(localY) <= at.boxWidth * 0.5f &&
                       std::abs(dz) <= at.boxHeight * 0.5f;
            }
            return false;
        };

        bool inside = false;
        for (int s = 0; s < sweepCount && !inside; ++s) {
            inside = insideTrigger(sweepSamples[s].x, sweepSamples[s].y, sweepSamples[s].z);
        }

        // Near misses, once per trigger. A trigger that does not fire looks
        // exactly like a trigger that is not there, and the difference is a
        // number nobody can see: the sphere test is three-dimensional, so
        // standing on top of something with the right x and y and the wrong z
        // is outside it. Quest objectives that complete by walking somewhere
        // fail this way and say nothing at all.
        if (!inside && !nearMissLogged_.count(at.id)) {
            const float dx = checkedPx - at.x;
            const float dy = checkedPy - at.y;
            const float dz = checkedPz - at.z;
            const float flat = std::sqrt(dx * dx + dy * dy);
            const float extent = (at.radius > 0.0f)
                ? at.radius
                : std::max(at.boxLength, at.boxWidth) * 0.5f;
            // Walked past, not stood on. The margin used to be zero - the
            // player had to be inside the trigger's own flat extent for this
            // to say anything - and a portal box is three yards across, so
            // "I walked into it and nothing happened" was never the case this
            // reported. A few yards either side is what walking through one
            // looks like when the test refuses it.
            constexpr float kNearMissMargin = 5.0f;
            if (extent > 0.0f && flat <= extent + kNearMissMargin) {
                nearMissLogged_.insert(at.id);
                if (at.radius > 0.0f) {
                    LOG_WARNING("AreaTrigger near miss: AT", at.id,
                                " sphere r=", at.radius,
                                " flat=", flat, " dz=", dz,
                                " dist=", std::sqrt(dx * dx + dy * dy + dz * dz),
                                " (player=(", checkedPx, ", ", checkedPy, ", ", checkedPz,
                                ") trigger=(", at.x, ", ", at.y, ", ", at.z, "))");
                } else {
                    // The same rotation the test itself makes, so the numbers
                    // printed are the ones it compared: which of the three
                    // axes refused it, and by how much.
                    const float serverDx = checkedPy - at.y;
                    const float serverDy = checkedPx - at.x;
                    const float cosYaw = std::cos(-at.boxYaw);
                    const float sinYaw = std::sin(-at.boxYaw);
                    const float localX = serverDx * cosYaw - serverDy * sinYaw;
                    const float localY = serverDx * sinYaw + serverDy * cosYaw;
                    LOG_WARNING("AreaTrigger near miss: AT", at.id,
                                " box=(", at.boxLength, ", ", at.boxWidth, ", ", at.boxHeight,
                                ") yaw=", at.boxYaw,
                                " |local|=(", std::abs(localX), ", ", std::abs(localY),
                                ", ", std::abs(dz), ")",
                                " half=(", at.boxLength * 0.5f, ", ", at.boxWidth * 0.5f,
                                ", ", at.boxHeight * 0.5f, ")",
                                " (player=(", checkedPx, ", ", checkedPy, ", ", checkedPz,
                                ") trigger=(", at.x, ", ", at.y, ", ", at.z, "))");
                }
            }
        }

        if (inside) {
            if (owner_.activeAreaTriggersRef().count(at.id) == 0) {
                const bool suppressCurrentTrigger =
                    suppressFirst || cooldownActive || postTransferReturnAreaTriggerId_ == at.id;
                if (suppressFirst) {
                    // If we spawn already inside a portal trigger, arm it as
                    // active so cooldown expiry cannot immediately bounce us
                    // back through the destination portal. The player must
                    // leave and re-enter before it can fire.
                    if (postTransferReturnAreaTriggerId_ == at.id) {
                        postTransferReturnAreaTriggerSawNear_ = true;
                    }
                    owner_.activeAreaTriggersRef().insert(at.id);
                    LOG_INFO("AreaTrigger armed on post-transfer spawn: AT", at.id,
                                " cooldown=", owner_.areaTriggerCooldownRef());
                } else if (postTransferReturnAreaTriggerId_ == at.id) {
                    // After a map transfer, the destination can place or
                    // nudge the player into the paired return trigger after
                    // the normal grace window has elapsed. Arm that trigger
                    // until the player leaves it once; a later re-entry can
                    // then intentionally fire it.
                    postTransferReturnAreaTriggerSawNear_ = true;
                    owner_.activeAreaTriggersRef().insert(at.id);
                    LOG_WARNING("AreaTrigger armed for post-transfer return portal: AT", at.id,
                                " cooldown=", owner_.areaTriggerCooldownRef());
                } else if (cooldownActive) {
                    // Do not mark ordinary cooldown-suppressed triggers active.
                    // If the player walks into a trigger during the cooldown,
                    // it should fire once the grace window ends.
                    //
                    // Said out loud rather than at debug level. From the chair
                    // a suppressed portal and a portal that does not work are
                    // the same thing - the player walks in and nothing
                    // happens - and the window is ten seconds, which is long
                    // enough to walk into one after arriving.
                    LOG_WARNING("AreaTrigger cooldown suppressed: AT", at.id,
                                " cooldown=", owner_.areaTriggerCooldownRef(),
                                "s left - the player is inside it and it will "
                                "not fire until they leave and re-enter");
                } else {
                    owner_.activeAreaTriggersRef().insert(at.id);
                }

                if (suppressCurrentTrigger) {
                    // Suppressed above; if suppressFirst inserted the trigger,
                    // it will not fire until the player leaves/re-enters.
                } else {
                    network::Packet pkt(wireOpcode(Opcode::CMSG_AREATRIGGER));
                    pkt.writeUInt32(at.id);
                    lastAreaTriggerId_ = at.id;
                    if (const auto* dest = findKnownAreaTriggerDestinationByTrigger(at.id)) {
                        pendingAreaTriggerDestinationValid_ = true;
                        pendingAreaTriggerDestinationMapId_ = dest->mapId;
                        pendingAreaTriggerDestinationServerPos_ =
                            glm::vec3(dest->serverX, dest->serverY, dest->serverZ);
                        pendingAreaTriggerDestinationServerO_ = dest->serverO;
                    }
                    owner_.getSocket()->send(pkt);
                    const float dx = checkedPx - at.x;
                    const float dy = checkedPy - at.y;
                    LOG_WARNING("Fired CMSG_AREATRIGGER: id=", at.id,
                                " pos=(", checkedPx, ", ", checkedPy, ", ", checkedPz, ")",
                                " trigger=(", at.x, ", ", at.y, ", ", at.z, ")",
                                " dist2d=", std::sqrt(dx * dx + dy * dy));
                }
            }
        } else {
            if (postTransferReturnAreaTriggerId_ == at.id) {
                const float dx = checkedPx - at.x;
                const float dy = checkedPy - at.y;
                const float dz = checkedPz - at.z;
                const float distSq = dx * dx + dy * dy + dz * dz;
                const float triggerExtent = std::max({
                    at.radius,
                    at.boxLength * 0.5f,
                    at.boxWidth * 0.5f,
                    at.boxHeight * 0.5f,
                    12.0f
                });
                const float clearDistance = triggerExtent + 8.0f;
                if (distSq <= clearDistance * clearDistance) {
                    postTransferReturnAreaTriggerSawNear_ = true;
                    // A single outside sample near a destination portal is not
                    // enough to prove the player intentionally left it. Deeprun
                    // can report one outside tick and then drift back inside,
                    // which causes an immediate bounce. Keep the return portal
                    // armed until the player is comfortably clear.
                    owner_.activeAreaTriggersRef().insert(at.id);
                    LOG_DEBUG("AreaTrigger post-transfer return portal retained near trigger: AT", at.id,
                              " dist=", std::sqrt(distSq),
                              " clear=", clearDistance);
                    continue;
                }

                // Only while the post-transfer window is still open. The
                // distance test alone never expires: a player who has not been
                // near the portal and is far from it stays that way, so the
                // guard held for the rest of the session and that portal could
                // never be used again.
                //
                // Dying inside is exactly that shape. The release teleports the
                // player to a graveyard nowhere near the portal they came
                // through, without ever standing at it, so walking back as a
                // ghost was suppressed every time. The cooldown is ten seconds
                // and a destination position arrives in one, so anything still
                // far away after it has genuinely left.
                if (!postTransferReturnAreaTriggerSawNear_ && distSq > 1000.0f * 1000.0f &&
                    owner_.areaTriggerCooldownRef() > 0.0f) {
                    // During map transfer there can be a tick where the current
                    // map has switched but movementInfo still contains the old
                    // map's coordinates. That looks thousands of yards away
                    // from the destination trigger and must not clear the guard
                    // before the destination position arrives.
                    owner_.activeAreaTriggersRef().insert(at.id);
                    // Fires every frame for the brief window between a map switch and
                    // the destination position arriving - routine, not exceptional.
                    LOG_DEBUG("AreaTrigger post-transfer return portal waiting for destination position: AT",
                                at.id, " dist=", std::sqrt(distSq));
                    continue;
                }

                postTransferReturnAreaTriggerId_ = 0;
                postTransferReturnAreaTriggerSawNear_ = false;
                LOG_INFO("AreaTrigger post-transfer return portal cleared after leaving: AT", at.id,
                            " dist=", std::sqrt(distSq));
            }

            // Player left the trigger - allow re-fire on re-entry
            owner_.activeAreaTriggersRef().erase(at.id);
        }
    }
}

// ============================================================
// Transport Attachments (moved from GameHandler)
// ============================================================

void MovementHandler::setTransportAttachment(uint64_t childGuid, ObjectType type, uint64_t transportGuid,
                                             const glm::vec3& localOffset, bool hasLocalOrientation,
                                             float localOrientation,
                                             bool offsetNeedsTransportResolution) {
    if (childGuid == 0 || transportGuid == 0) {
        return;
    }

    GameHandler::TransportAttachment& attachment = owner_.transportAttachmentsRef()[childGuid];
    attachment.type = type;
    attachment.transportGuid = transportGuid;
    attachment.localOffset = localOffset;
    attachment.hasLocalOrientation = hasLocalOrientation;
    attachment.localOrientation = localOrientation;
    attachment.offsetNeedsTransportResolution = offsetNeedsTransportResolution;
}

void MovementHandler::clearTransportAttachment(uint64_t childGuid) {
    if (childGuid == 0) {
        return;
    }
    owner_.transportAttachmentsRef().erase(childGuid);
}

void MovementHandler::updateAttachedTransportChildren(float /*deltaTime*/) {
    if (!owner_.getTransportManager() || owner_.transportAttachmentsRef().empty()) {
        return;
    }

    constexpr float kPosEpsilonSq = 0.0001f;
    constexpr float kOriEpsilon = 0.001f;
    std::vector<uint64_t> stale;
    stale.reserve(8);

    for (auto& [childGuid, attachment] : owner_.transportAttachmentsRef()) {
        auto entity = owner_.getEntityManager().getEntity(childGuid);
        if (!entity) {
            stale.push_back(childGuid);
            continue;
        }

        ActiveTransport* transport = owner_.getTransportManager()->getTransport(attachment.transportGuid);
        if (!transport) {
            continue;
        }

        if (attachment.offsetNeedsTransportResolution) {
            attachment.localOffset = owner_.getTransportManager()->serverToTransportLocal(
                attachment.transportGuid, attachment.localOffset);
            attachment.offsetNeedsTransportResolution = false;
        }

        glm::vec3 composed = owner_.getTransportManager()->getPlayerWorldPosition(
            attachment.transportGuid, attachment.localOffset);

        float composedOrientation = entity->getOrientation();
        if (attachment.hasLocalOrientation) {
            // Client-owned ship routes do not retain hasServerYaw, but their
            // live quaternion still carries the tangent/dock rotation. Using
            // zero made attached NPCs face in a fixed world direction while
            // their deck turned beneath them.
            float baseYaw = 2.0f * std::atan2(transport->rotation.z, transport->rotation.w);
            composedOrientation = baseYaw + attachment.localOrientation;
        }

        glm::vec3 oldPos(entity->getX(), entity->getY(), entity->getZ());
        float oldOrientation = entity->getOrientation();
        glm::vec3 delta = composed - oldPos;
        const bool positionChanged = glm::dot(delta, delta) > kPosEpsilonSq;
        const bool orientationChanged = std::abs(composedOrientation - oldOrientation) > kOriEpsilon;
        if (!positionChanged && !orientationChanged) {
            continue;
        }

        entity->setPosition(composed.x, composed.y, composed.z, composedOrientation);

        if (attachment.type == ObjectType::UNIT) {
            if (owner_.creatureMoveCallbackRef()) {
                owner_.creatureMoveCallbackRef()(childGuid, composed.x, composed.y, composed.z, 0);
            }
        } else if (attachment.type == ObjectType::GAMEOBJECT) {
            if (owner_.gameObjectMoveCallbackRef()) {
                const auto go = std::static_pointer_cast<GameObject>(entity);
                const glm::quat rot = gameObjectRotationFromCanonicalYaw(composedOrientation);
                go->setRotation(rot);
                owner_.gameObjectMoveCallbackRef()(childGuid, composed.x, composed.y, composed.z,
                                                   composedOrientation, rot);
            }
        }
    }

    for (uint64_t guid : stale) {
        owner_.transportAttachmentsRef().erase(guid);
    }
}

// ============================================================
// Follow target (moved from GameHandler)
// ============================================================

void MovementHandler::followTarget(uint64_t guid) {
    if (owner_.getState() != WorldState::IN_WORLD) {
        LOG_WARNING("Cannot follow: not in world");
        return;
    }

    if (guid == 0) guid = owner_.getTargetGuid();
    if (guid == 0) {
        owner_.errorGlobal("ERR_GENERIC_NO_TARGET");
        return;
    }

    auto target = owner_.getEntityManager().getEntity(guid);
    if (!target) {
        owner_.raiseUiError("Invalid target.");
        return;
    }

    // Set follow target
    owner_.followTargetGuidRef() = guid;
    followMoveMoving_ = false;

    // Initialize render-space position and target motion state from entity
    owner_.followRenderPosRef() = core::coords::canonicalToRender(glm::vec3(target->getX(), target->getY(), target->getZ()));
    const bool targetMoving = target->isActivelyMoving();
    const float walkRef = target->groundWalkSpeed > 0.1f ? target->groundWalkSpeed : 2.5f;
    owner_.followTargetMovingRef() = targetMoving;
    owner_.followTargetWalkingRef() =
        targetMoving && target->getLocomotionSpeed() > 0.1f && target->getLocomotionSpeed() <= walkRef + 0.75f;

    // Tell camera controller to start auto-following
    if (owner_.autoFollowCallbackRef()) {
        owner_.autoFollowCallbackRef()(&owner_.followRenderPosRef());
    }

    // Get target name
    std::string targetName = "Target";
    if (target->getType() == ObjectType::PLAYER) {
        auto player = std::static_pointer_cast<Player>(target);
        if (!player->getName().empty()) {
            targetName = player->getName();
        }
    } else if (target->getType() == ObjectType::UNIT) {
        auto unit = std::static_pointer_cast<Unit>(target);
        targetName = unit->getName();
    }

    LOG_INFO("Following target: ", targetName, " (GUID: 0x", std::hex, guid, std::dec, ")");
    // The name goes with it: the status text is formatted from this argument,
    // and without one it formats a nil.
    owner_.fireAddonEvent("AUTOFOLLOW_BEGIN", {targetName});
}

void MovementHandler::cancelFollow() {
    if (owner_.followTargetGuidRef() == 0) {
        return;
    }
    owner_.followTargetGuidRef() = 0;
    owner_.followTargetMovingRef() = false;
    owner_.followTargetWalkingRef() = false;
    if (followMoveMoving_) {
        sendMovement(Opcode::MSG_MOVE_STOP);
        followMoveMoving_ = false;
    }
    if (owner_.autoFollowCallbackRef()) {
        owner_.autoFollowCallbackRef()(nullptr);
    }
    owner_.fireAddonEvent("AUTOFOLLOW_END", {});
}

// Same straight-line step used by the headless client's single-shot
// /movement/goto (updateMovementTask() in tools/headless_client/main.cpp),
// but the target position is read fresh from the live entity every call
// instead of a stored waypoint, and stops at kFollowStopDistance rather
// than snapping onto the target.
void MovementHandler::updateFollowMovement(float deltaTime) {
    // The graphical controller owns collision, movement and packet emission.
    // Direct position stepping is only for clients without that controller.
    if (owner_.autoFollowCallbackRef()) return;
    const uint64_t guid = owner_.followTargetGuidRef();
    if (guid == 0) {
        return;
    }
    if (owner_.getState() != WorldState::IN_WORLD) {
        return;
    }
    if (isPlayerRooted() || !isServerMovementAllowed() || isOnTaxiFlight()) {
        if (followMoveMoving_) {
            sendMovement(Opcode::MSG_MOVE_STOP);
            followMoveMoving_ = false;
        }
        return;
    }

    auto target = owner_.getEntityManager().getEntity(guid);
    if (!target) {
        // cancelFollow() (called from GameHandler::update()'s
        // followRenderPos_ refresh) handles the disappeared-target case;
        // just stay quiet here rather than duplicate that check.
        return;
    }

    const float dx = target->getX() - movementInfo.x;
    const float dy = target->getY() - movementInfo.y;
    const float dz = target->getZ() - movementInfo.z;
    const float horizontalDist = std::sqrt(dx * dx + dy * dy);
    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    const float distanceThreshold = followMoveMoving_ ? kFollowStopDistance : kFollowResumeDistance;

    if (horizontalDist <= distanceThreshold) {
        if (followMoveMoving_) {
            sendMovement(Opcode::MSG_MOVE_STOP);
            followMoveMoving_ = false;
        } else if (horizontalDist > 0.25f) {
            setOrientation(std::atan2(-dy, dx));
            sendMovement(Opcode::MSG_MOVE_SET_FACING);
        }
        return;
    }

    if (horizontalDist > 0.001f) {
        setOrientation(std::atan2(-dy, dx));
    }
    if (!followMoveMoving_) {
        sendMovement(Opcode::MSG_MOVE_START_FORWARD);
        followMoveMoving_ = true;
    } else if (horizontalDist > 0.001f) {
        sendMovement(Opcode::MSG_MOVE_SET_FACING);
    }

    const float speed = std::max(0.1f, getServerRunSpeed());
    const float step = std::min(distance - kFollowStopDistance, speed * std::max(0.0f, deltaTime));
    const float t = distance > 0.001f ? (step / distance) : 0.0f;
    setPosition(movementInfo.x + dx * t, movementInfo.y + dy * t, movementInfo.z + dz * t);
    sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
}

} // namespace game
} // namespace wowee
