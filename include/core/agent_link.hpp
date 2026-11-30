#pragma once

#include <SDL3/SDL.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace wowee {
namespace core {

/**
 * Tells one local program what the client showed and what input it consumed,
 * frame by frame, over a Unix socket. For recording gameplay demonstrations
 * and running learned policies: tools/agent in the workspace is the other end.
 *
 * Off unless WOWEE_AGENT_SOCKET names the socket path. The client listens;
 * one program connects at a time.
 *
 * Every message is a 4-byte little-endian length, that many bytes of JSON, and
 * then as many raw bytes as the JSON's "bytes" says (absent means none).
 *
 * Client to program:
 *   {"type":"hello","pid":1234}
 *   {"type":"tick","frame":812,"tick_ns":...,"dt":0.0333,"frames_dropped":0,
 *    "events":[{"kind":"key_down","scancode":26,"repeat":false},
 *              {"kind":"mouse_motion","x":640.0,"y":360.0,"xrel":3.0,"yrel":0.0},
 *              {"kind":"mouse_down","button":1,"x":640.0,"y":360.0},
 *              {"kind":"wheel","y":1.0}]}
 *       one per frame; the events are the keyboard and mouse events the frame
 *       took from SDL's queue, in order. tick_ns is std::chrono::steady_clock
 *       (CLOCK_MONOTONIC on Linux, the clock of Python's time.monotonic_ns)
 *       read where the frame begins.
 *       Every tick also carries "load": what the client is still bringing
 *       in, so a program can wait for a finished scene before it starts:
 *       {"world":false,"tiles":0,"spawns":0} - a world load in progress,
 *       terrain tiles not yet finalized, creatures not yet spawned.
 *       During a session replay a tick also carries "replay": {"frame":812,"seconds":13.52} - the recorded
 *       frames run so far and the recorded time at this tick's end. A program that connects after the replay
 *       began, or steps it, has the recording's own clock from this and not from summing "dt".
 *   {"type":"frame","frame":812,"width":640,"height":360,"stride":2560,"bytes":921600}
 *       followed by BGRA rows: the finished picture of that frame, interface
 *       included. Arrives two frames after its tick, when the GPU has it.
 *
 *   {"type":"view_reset_done","frame":813}
 *       the frame a view_reset was applied in.
 *
 * With state asked for, each tick also carries "state": what the game knows
 * beyond the picture, for scripted experts and for labels - never an input a
 * policy playing from pixels may use. Positions are server coordinates.
 *   {"in_world":true,"player":{"x":..,"y":..,"z":..,"orientation":..},
 *    "camera":{"yaw":..,"pitch":..,"distance":..},"target":"0xf130...",
 *    "units":[{"guid":"0xf130...","entry":6,"name":"Kobold Vermin","x":..,"y":..,"z":..,
 *              "health":42,"max_health":42,"level":1,
 *              "screen_feet":[0.52,0.61],"screen_pick":[0.52,0.57]}]}
 * health and max_health are what the server tells this client, often a
 * percentage for units outside the party. screen_* are fractions of the
 * window from its top left. screen_feet is the unit's position, null behind
 * the camera. screen_pick is a point whose pick ray hits the unit's drawn
 * model at its current pose, null when none was found.
 *
 * Program to client:
 *   {"type":"frames","height":360}   send pictures scaled to this height; 0 stops
 *   {"type":"state","radius":60}     add state to ticks, units within radius yards; 0 stops
 *   {"type":"view_reset","view":4}   camera view 1-5 behind the character, no target,
 *                                    interface windows closed, chat windows emptied
 *
 * Pictures are dropped, and counted in frames_dropped, when the program reads
 * too slowly; ticks never are - a queue of ticks that long ends the connection.
 */
/// Whether this client runs under an agent (WOWEE_AGENT_SOCKET set). The lines that say why a click, a swing or a
/// cast did nothing, and the search behind the click ones, are written only then: an ordinary client pays nothing.
inline bool agentDiagnostics() {
    static const bool enabled = std::getenv("WOWEE_AGENT_SOCKET") != nullptr;
    return enabled;
}

class AgentLink {
public:
    /// The link WOWEE_AGENT_SOCKET asks for, or nothing.
    static std::unique_ptr<AgentLink> fromEnvironment();

    explicit AgentLink(const std::string& path);
    ~AgentLink();
    AgentLink(const AgentLink&) = delete;
    AgentLink& operator=(const AgentLink&) = delete;

    /// Start of a frame: take a waiting connection, read what the program sent.
    void beginFrame();
    /// Whether explicit lockstep mode is active.
    bool stepMode() const { return stepMode_; }
    /// Block until the next `step` command arrives (or step mode is disabled / disconnected); returns dt_ms (0 if exited step mode).
    uint32_t waitForStepMs();
    /// Whether the current stepped frame should render and present graphics.
    bool stepShouldRender() const { return stepRender_; }
    /// Whether the state of the current frame carries a pick point for this
    /// unit (guid as the state writes it). A `step` command may name the
    /// units it wants pick points for (`picks`: array of guids); without that
    /// field, and outside step mode, every unit gets one.
    bool wantsPick(const std::string& guid) const { return !stepPicksGiven_ || stepPicks_.count(guid) != 0; }
    /// An event the frame took from SDL's queue.
    void noteEvent(const SDL_Event& event);
    /// End of the frame's event pump: send its tick. state is a JSON object,
    /// or empty for none.
    void endFrame(float deltaSeconds, const std::string& state, const std::string& load, const std::string& replay = {});

    /// The camera view a view_reset asked for since the last call; 0 for none.
    int takeViewReset() { const int view = viewReset_; viewReset_ = 0; return view; }
    /// Camera distance (yards) and pitch (degrees, negative looks down) a view reset asked for beside its view; NaN: the view's own.
    [[nodiscard]] float viewDistance() const { return viewDistance_; }
    [[nodiscard]] float viewPitch() const { return viewPitch_; }
    /// A session replay asked for with `save_replay` (path, seconds back from now), once.
    struct SaveReplay {
        std::string path;
        double seconds = 0.0;
    };
    std::optional<SaveReplay> takeSaveReplay() {
        std::optional<SaveReplay> request = std::move(saveReplay_);
        saveReplay_.reset();
        return request;
    }
    /// The radius state wants units within, in yards; 0 when state is off.
    float stateRadius() const { return stateRadius_; }
    /// A message of the client's own making, as JSON.
    void notify(const std::string& json) { enqueue(json, nullptr, 0, false); }

    /// The frame beginFrame last started, from 1.
    int64_t frame() const { return frame_; }
    /// The height the program wants pictures at; 0 for none.
    uint32_t frameHeight() const { return frameHeight_; }
    /// A finished picture of an earlier frame. Copied; the rows stay the caller's.
    void submitFrame(int64_t frame, const uint8_t* bgra, uint32_t width, uint32_t height, uint32_t stride);

private:
    struct Message {
        std::vector<uint8_t> bytes;
        bool droppable = false;
    };

    void enqueue(const std::string& json, const uint8_t* payload, size_t payloadBytes, bool droppable);
    void senderLoop();
    void closeConnection(const char* reason);
    void readCommands();

    std::string path_;
    int listenFd_ = -1;
    std::atomic<int> connectionFd_{-1};
    std::string inbound_;

    int64_t frame_ = 0;
    int64_t tickNs_ = 0;
    int64_t virtualNs_ = 0;
    bool stepMode_ = false;
    uint32_t pendingStepMs_ = 0;
    bool pendingStepRender_ = true;
    bool stepRender_ = true;
    bool pendingStepPicksGiven_ = false;
    bool stepPicksGiven_ = false;
    std::unordered_set<std::string> pendingStepPicks_;
    std::unordered_set<std::string> stepPicks_;
    uint32_t frameHeight_ = 0;
    int viewReset_ = 0;
    float viewDistance_ = std::numeric_limits<float>::quiet_NaN();
    float viewPitch_ = std::numeric_limits<float>::quiet_NaN();
    std::optional<SaveReplay> saveReplay_;
    float stateRadius_ = 0.0f;
    std::string events_;
    std::atomic<uint64_t> framesDropped_{0};

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Message> queue_;
    size_t queuedBytes_ = 0;
    bool stopping_ = false;
    bool sending_ = false;
    std::condition_variable idle_;
    std::atomic<bool> sendFailed_{false};
    std::thread sender_;
};

} // namespace core
} // namespace wowee
