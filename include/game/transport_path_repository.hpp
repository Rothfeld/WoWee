// include/game/transport_path_repository.hpp
// Owns and manages transport path data - DBC, taxi, and custom paths.
// Uses CatmullRomSpline for spline evaluation (replaces duplicated evalTimedCatmullRom).
// Separated from TransportManager for SOLID-S (single responsibility).
#pragma once

#include "core/coordinates.hpp"
#include "math/spline.hpp"
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <vector>
#include <unordered_map>
#include <memory>
#include <string>
#include <utility>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace wowee::pipeline {
    class AssetManager;
}

namespace wowee::game {

class TaxiRouteSchedule;

/// Whether a displayId belongs to a vehicle that travels a route - a ship, a
/// zeppelin, an icebreaker, a gunship - as opposed to an elevator or a lift.
///
/// Both are transports and both animate, but they want opposite treatment: a
/// vehicle's route is long and mostly horizontal and often comes from the
/// server, while a lift travels a few metres straight up.
///
/// Named because the numbers were being written out at three call sites and
/// each list had picked up elevator displayIds along the way. 807 and 808 are
/// Gnomeregan's two lifts, 2454 the Searing Gorge scaffold cars, 1587 a
/// GameObject named "Elevator" - every one of them was being treated as a ship
/// or drawn as an airship. Values verified against gameobject_template: these
/// are the displayIds carried by type 15 (MO_TRANSPORT) rows.
constexpr bool isVehicleTransportDisplay(uint32_t displayId) {
    switch (displayId) {
        case 3015:  // ship
        case 3031:  // zeppelin
        case 6637:  // Naxxramas
        case 7087:  // night elf ship
        case 7446:  // icebreaker
        case 7546:  // horde zeppelin
        case 7570:  // Sister Mercy
        case 7636:  // turtle
        case 8253: case 8254:   // Orgrim's Hammer / The Skybreaker
        case 9001: case 9002:   // gunships
        case 9150: case 9151:   // Icecrown airships
            return true;
        default:
            return false;
    }
}

/// Vehicles whose route is a taxi path the server assigns, rather than a
/// TransportAnimation.dbc loop. Borrowing an animation path for one of these
/// sends it underwater, so they stay docked until the route arrives.
constexpr bool isOceanGoingTransportDisplay(uint32_t displayId) {
    switch (displayId) {
        case 3015:  // ship
        case 7087:  // night elf ship
        case 7446:  // icebreaker
        case 7636:  // turtle
            return true;
        default:
            return false;
    }
}

/// Metadata + CatmullRomSpline for a transport path.
struct PathEntry {
    math::CatmullRomSpline spline;
    uint32_t pathId = 0;
    bool zOnly = false;                // Elevator/bobbing - no meaningful XY travel
    bool fromDBC = false;              // Loaded from TransportAnimation.dbc
    bool worldCoords = false;          // TaxiPathNode absolute world positions (not local offsets)
    bool localAnimationCoords = false; // Authored TransportAnimation.dbc local (X, Y, Z) offsets (GO type 11)
    std::shared_ptr<const TaxiRouteSchedule> taxiSchedule;
    uint32_t taxiMapId = 0;

    /// Spans of the route's cycle during which the hull is on this slice's map.
    ///
    /// A taxi route crosses continents - the Undercity zeppelin spends half
    /// its cycle over Howling Fjord - and the slice held here covers the whole
    /// cycle so the server's published phase maps onto it directly. Outside
    /// these spans the hull is on another map and must not be drawn: the
    /// spline holds it still there, and the renderer hides it.
    ///
    /// Empty means always present, which is every path that never leaves one
    /// map and every TransportAnimation route.
    std::vector<std::pair<uint32_t, uint32_t>> presentMs;

    [[nodiscard]] bool presentAt(uint32_t timeMs) const {
        if (presentMs.empty()) return true;
        for (const auto& [from, to] : presentMs) {
            if (timeMs >= from && timeMs <= to) return true;
        }
        return false;
    }

    PathEntry(math::CatmullRomSpline s, uint32_t id, bool zo, bool dbc, bool wc)
        : spline(std::move(s)), pathId(id), zOnly(zo), fromDBC(dbc), worldCoords(wc) {}
};

/// Transform a local TransportAnimation.dbc keyframe offset into canonical
/// world-space delta using the GameObject's placement rotation in server space:
///   serverOffset = q * localOffset;
///   serverWorldPos = stationaryServerPos + serverOffset;
/// Verified to <0.004 yd against live Native TBC 2.4.3 Telredor (183177)
/// passenger packets across bottom dock, outward slide, climb, and top dock,
/// while preserving exact travel for Deeprun Tram (176080..176085) and all
/// Z-only lifts.
[[nodiscard]] inline glm::vec3 transformTransportAnimationOffset(
    const glm::vec3& localOffset,
    const glm::quat& serverPlacementRot) {
    const float lenSq = glm::dot(serverPlacementRot, serverPlacementRot);
    const glm::quat q = (lenSq > 1e-8f)
        ? glm::normalize(serverPlacementRot)
        : glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
    const glm::vec3 serverOffset = q * localOffset;
    return core::coords::serverToCanonical(serverOffset);
}

[[nodiscard]] inline glm::vec3 transformTransportAnimationOffset(
    const glm::vec3& localOffset,
    float serverPlacementYaw) {
    return transformTransportAnimationOffset(
        localOffset,
        glm::angleAxis(serverPlacementYaw, glm::vec3(0.0f, 0.0f, 1.0f)));
}

/// One node of a taxi route, as TaxiPathNode.dbc authored it.
struct TaxiRouteNode {
    glm::vec3 position;      ///< canonical world coordinates
    uint32_t mapId = 0;
    uint32_t dwellMs = 0;    ///< authored stop at this node
    uint32_t flags = 0;      ///< TaxiPathNode action flags: teleport 1, stop 2
};

/// A transport's whole route, across every map it touches.
///
/// Kept whole rather than sliced per map, because the route's timeline is what
/// the server publishes a phase against. Sliced first and timed separately,
/// each map's piece got a cycle of its own and the hull flew laps of one shore
/// while the server's schedule ran elsewhere.
struct TaxiRoute {
    std::vector<TaxiRouteNode> nodes;   ///< NodeIndex order
    /// The route closes back on itself: the last node leads straight to the
    /// first. False for an open A-to-B run, which the hull flies out and back.
    bool circuit = false;
    /// Distance covered in one cycle, and time stopped in one cycle. A map
    /// change covers no distance - the server teleports the hull across.
    /// Together with a published route period these give the hull's real
    /// speed, which is otherwise a guess.
    float cycleDistance = 0.0f;
    uint32_t cycleDwellMs = 0;
};

/// Authored MO_TRANSPORT motion, including acceleration and inter-map jumps.
/// Its clock is the uint32 millisecond clock carried by UPDATEFLAG_TRANSPORT.
class TaxiRouteSchedule {
public:
    struct Sample {
        glm::vec3 position;
        glm::vec3 tangent;
        uint32_t mapId;
    };
    TaxiRouteSchedule(const TaxiRoute& route, float speed, float acceleration,
                      uint32_t serverPeriodMs = 0);
    [[nodiscard]] uint32_t durationMs() const { return durationMs_; }
    [[nodiscard]] Sample evaluate(uint32_t timeMs) const;
    [[nodiscard]] Sample evaluateForMap(uint32_t timeMs, uint32_t targetMapId) const;

private:
    struct Frame {
        TaxiRouteNode node;
        bool teleport = false;
        glm::vec3 p0{}, p1{}, p2{}, p3{};
        glm::vec3 stopTangent{};
        float nextDistance = 0;
        float sinceStop = 0, untilStop = 0;
        float timeFromStop = 0, timeToStop = 0;
        uint32_t arriveMs = 0, departMs = 0;
    };
    std::vector<Frame> frames_;
    float speed_, acceleration_;
    uint32_t durationMs_ = 0;
};

inline glm::vec3 taxiCurve(const glm::vec3& a, const glm::vec3& b,
                           const glm::vec3& c, const glm::vec3& d, float u) {
    return 0.5f * ((2.0f * b) + (-a + c) * u + (2.0f * a - 5.0f * b + 4.0f * c - d) * u * u +
                   (-a + 3.0f * b - 3.0f * c + d) * u * u * u);
}

inline glm::vec3 taxiTangent(const glm::vec3& a, const glm::vec3& b,
                             const glm::vec3& c, const glm::vec3& d, float u) {
    return 0.5f * ((-a + c) + 2.0f * (2.0f * a - 5.0f * b + 4.0f * c - d) * u +
                   3.0f * (-a + 3.0f * b - 3.0f * c + d) * u * u);
}

inline TaxiRouteSchedule::Sample TaxiRouteSchedule::evaluate(uint32_t timeMs) const {
    timeMs %= durationMs_;
    auto it = std::upper_bound(frames_.begin(), frames_.end(), timeMs,
        [](uint32_t time, const Frame& frame) { return time < frame.arriveMs; });
    const auto& frame = it == frames_.begin() ? frames_.front() : *std::prev(it);
    if (timeMs < frame.departMs || frame.teleport || frame.nextDistance == 0)
        return {frame.node.position, frame.stopTangent, frame.node.mapId};
    const float elapsed = (timeMs - frame.departMs) / 1000.0f;
    const float fromStop = frame.timeFromStop + elapsed;
    const float toStop = frame.timeToStop - elapsed;
    const float accelerationTime = speed_ / acceleration_;
    const auto distanceAt = [&](float time) {
        return time < accelerationTime ? 0.5f * acceleration_ * time * time
            : 0.5f * speed_ * accelerationTime + (time - accelerationTime) * speed_;
    };
    const float travelled = fromStop < toStop
        ? distanceAt(fromStop) - frame.sinceStop : frame.untilStop - distanceAt(toStop);
    const float u = std::clamp(travelled / frame.nextDistance, 0.0f, 1.0f);
    return {taxiCurve(frame.p0, frame.p1, frame.p2, frame.p3, u),
            taxiTangent(frame.p0, frame.p1, frame.p2, frame.p3, u), frame.node.mapId};
}

inline TaxiRouteSchedule::Sample TaxiRouteSchedule::evaluateForMap(
    uint32_t timeMs, uint32_t targetMapId) const {
    const Sample sample = evaluate(timeMs);
    if (sample.mapId == targetMapId) return sample;
    const uint32_t wrapped = timeMs % durationMs_;
    const Frame* best = nullptr;
    uint32_t bestDist = 0xFFFFFFFFu;
    const auto ringDist = [period = durationMs_](uint32_t a, uint32_t b) {
        const uint32_t diff = a >= b ? (a - b) : (b - a);
        return std::min(diff, period - diff);
    };
    for (const auto& frame : frames_) {
        if (frame.node.mapId != targetMapId) continue;
        uint32_t dist = 0;
        if (wrapped < frame.arriveMs || wrapped > frame.departMs) {
            dist = std::min(ringDist(wrapped, frame.arriveMs),
                            ringDist(wrapped, frame.departMs));
        }
        if (!best || dist < bestDist) {
            best = &frame;
            bestDist = dist;
        }
    }
    if (!best) return sample;
    return {best->node.position, best->stopTangent, targetMapId};
}

/// Owns and manages transport path data.
class TransportPathRepository {
public:
    void loadRealmTimetable(const std::string& json);
    [[nodiscard]] uint32_t realmTransportPeriod(uint32_t entry) const;
    TransportPathRepository() = default;

    // ── DBC loading ─────────────────────────────────────────
    bool loadTransportAnimationDBC(pipeline::AssetManager* assetMgr);
    bool loadTaxiPathNodeDBC(pipeline::AssetManager* assetMgr);

    // ── Path construction ───────────────────────────────────
    /// One TransportAnimation.dbc route (GO type 11: lifts, Deeprun Tram) from
    /// its (TimeSeg, offset) rows. Linear between keys; the cycle is the last
    /// key's TimeSeg. Example: entry 80023 "Vator" (Gnomeregan), 15 rows,
    /// 26667 ms cycle. Static so it can be tested without a DBC.
    [[nodiscard]] static PathEntry buildTransportAnimationPath(
        uint32_t transportEntry, std::vector<std::pair<uint32_t, glm::vec3>> waypoints);

    void loadPathFromNodes(uint32_t pathId, const std::vector<glm::vec3>& waypoints,
                           bool looping = true, float speed = 18.0f);

    // ── Lookup ──────────────────────────────────────────────
    [[nodiscard]] const PathEntry* findPath(uint32_t pathId) const;
    // Taxi paths are stored per-map: a continent-crossing boat path has nodes on
    // two maps, and only the segment on the transport's current map is valid world
    // geometry. mapId selects that segment.
    [[nodiscard]] const PathEntry* findTaxiPath(uint32_t taxiPathId, uint32_t mapId) const;
    [[nodiscard]] bool hasPathForEntry(uint32_t entry) const;
    [[nodiscard]] bool hasTaxiPath(uint32_t taxiPathId) const;              // exists on any map
    [[nodiscard]] bool hasTaxiPathForMap(uint32_t taxiPathId, uint32_t mapId) const;

    // ── Query ───────────────────────────────────────────────
    [[nodiscard]] bool hasUsableMovingPathForEntry(uint32_t entry, float minXYRange = 1.0f) const;
    [[nodiscard]] uint32_t inferDbcPathForSpawn(const glm::vec3& spawnWorldPos, float maxDistance,
                                  bool allowZOnly) const;
    [[nodiscard]] uint32_t inferMovingPathForSpawn(const glm::vec3& spawnWorldPos,
                                     float maxDistance = 1200.0f) const;
    [[nodiscard]] uint32_t pickFallbackMovingPath(uint32_t entry, uint32_t displayId) const;

    // ── Mutation ─────────────────────────────────────────────
    /// Store or overwrite a path entry (used by assignTaxiPathToTransport).
    void storePath(uint32_t pathId, PathEntry entry);

    // Build the cyclic CatmullRomSpline for one map's slice of a TaxiPathNode route.
    //
    // The transport clock samples the result modulo its duration, so the slice must be
    // position-closed (end where it began) or the hull teleport-snaps at the wrap. Two
    // topologies:
    //   - closed loop (endpoints coincide): append the first point to close the ring;
    //   - open route: append the outbound points in reverse so the slice is one continuous
    //     there-and-back ferry (offshore-in -> dock -> offshore-out -> U-turn -> back).
    // A slice is NEVER made to hold stationary offshore for the time the boat "spends" on
    // another continent: a rider aboard experiences that as the boat sitting dead at sea.
    // The cross-continent handoff is the server's SMSG_NEW_WORLD teleport at the offshore
    // node, independent of this client animation. pts are canonical world positions in
    // NodeIndex order; nodeDelaysMs is the authored per-node dock dwell in milliseconds
    // (0 where none), matched by index to pts. Static and dependency-free so the wrap
    // behaviour can be unit-tested without a DBC.
    // fullRouteCycleMs is the whole route's period across every map it touches,
    // in the same terms this function accounts in (legs twice, dwells once).
    // Anything left over after this slice's own cost is spent waiting at the
    // pier, so the boat makes one departure per server cycle rather than lapping
    // its shore until the transfer comes due. 0 disables the stretch.
    /// One map's view of a whole taxi route, over the route's own timeline.
    ///
    /// Every slice of a route shares one cycle length and one phase, so a
    /// phase the server publishes lands in the same place on every map. Where
    /// the route is on another map the hull holds still and `presentMs` says
    /// it is not here.
    ///
    /// speed is yards per second. Pass the hull's real speed when it is known
    /// - solved from the server's published period, see taxiRouteSpeedFor -
    /// because the authored dwells are absolute and the legs are not, so a
    /// wrong speed does not merely stretch the cycle, it moves the dock stop
    /// relative to it.
    ///
    /// Static and dependency-free so the timeline can be unit-tested without
    /// a DBC.
    [[nodiscard]] static PathEntry buildTaxiRouteSlice(const TaxiRoute& route,
                                                      uint32_t mapId,
                                                      float speed = kDefaultTransportSpeed);

    /// Whether the route closes back on itself rather than running A to B.
    ///
    /// A route that ends on a different map than it began always does: the
    /// closing leg is the server's teleport home. On one map it is measured
    /// against the route's own length - the Undercity zeppelin comes in from
    /// the north-east, docks, circles the tower and leaves the same way, its
    /// ends 118 units apart on a 787-unit circuit, while a harbour shuttle's
    /// ends are most of its length apart.
    [[nodiscard]] static bool taxiRouteIsCircuit(const TaxiRoute& route);

    /// The speed that makes this route take periodMs, or 0 if there is none.
    ///
    /// The dwells are fixed and the legs are not, so this is the only way to
    /// make the client's timeline proportional to the server's rather than
    /// merely the same length.
    [[nodiscard]] static float taxiRouteSpeedFor(const TaxiRoute& route, uint32_t periodMs);

    [[nodiscard]] const TaxiRoute* findTaxiRoute(uint32_t taxiPathId) const;

    static constexpr float kDefaultTransportSpeed = 28.0f;


private:
    bool hasRealmTimetable_ = false;
    std::unordered_map<uint32_t, uint32_t> realmTransportPeriods_;
    std::unordered_map<uint32_t, PathEntry> paths_;
    // taxiPathId -> mapId -> world-coordinate path segment for that map.
    std::unordered_map<uint32_t, std::unordered_map<uint32_t, PathEntry>> taxiPaths_;
    // taxiPathId -> the whole route, every map, as authored. Kept so a slice
    // can be rebuilt at the hull's real speed once the server publishes its
    // route period.
    std::unordered_map<uint32_t, TaxiRoute> taxiRoutes_;
};

} // namespace wowee::game
