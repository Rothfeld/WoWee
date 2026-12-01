#pragma once

// A play session as streams, and the same session played back from them.
//
// Off unless asked for: a client started without WOWEE_SESSION_KEEP=1 or
// WOWEE_SESSION_RECORD keeps nothing. When recording is on, from the moment
// the client connects to a world server it keeps, in memory, one record per
// thing that reaches it from outside:
//   - each frame's delta time,
//   - the input events the frame took from SDL, and the keyboard, pointer and
//     modifier state SDL reported after them (code that asks SDL for held keys
//     instead of following events sees the same),
//   - every packet the world server sent, in the frame it was handed to the
//     game handler,
//   - every packet the client sent (a replay sends nothing; it compares what it would send with these, see
//     ClientPacketCheck),
//   - the character chosen on the character screen,
//   - four times a second where the player stands and looks and what is
//     targeted (a "pose").
// That is about 2 KB per second of play.
//
// Saving ("keep the last five minutes"): saveWindow writes the whole session
// so far and marks the frame the window begins at. While playing: the key
// bound to "Save Replay" (Ctrl-PrintScreen) or /replay [seconds].
// docs/session-replay.md has the whole description and what was checked.
//
// Played back, there is no realm and no world server: the world socket hands
// out the recorded packets frame by frame, the frame loop runs on the recorded
// delta times and input, and the client rebuilds the session as it saw it. A
// replay of a window runs the session up to the window's first frame as fast
// as it can (frames merged to a fifth of a second, unpaced, undrawn), then puts the
// player, camera and target where the pose recorded there says - input merged
// that coarsely does not walk the same path - waits for terrain and spawns to
// finish loading, and plays on at the recorded pace.
//
//   WOWEE_SESSION_KEEP=1                     keep the session in memory, so
//                                            that Save Replay and /replay work
//   WOWEE_SESSION_REPLAY=/path/session.wsr   replay; the frame loop ends with
//                                            the recording
//   WOWEE_SESSION_RECORD=/path/session.wsr   keep the session and write every record to this
//                                            file as it is made (a client that
//                                            is killed leaves a recording)
//   WOWEE_SESSION_TRACE=/path/trace.txt      one line per frame in the world
//                                            (frame, position, facing, health,
//                                            target, entity count), while
//                                            playing and while replaying
//                                            (from the window on): two traces
//                                            of one session show how far a
//                                            replay drifts
//
// What a replay does not reproduce: anything the client decides from the wall
// clock or from thread timing (which frame a terrain tile finishes loading
// in, effect randomness), and at the start of a window what only the client
// knew and no packet carries (open interface windows, a creature's place
// along a path the fast part merged).
//
// File: records of [tag u8][length u32 little endian][payload]. Tags below.

#include <SDL3/SDL.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wowee::core {

/// State keyframes. A server built for it (CMaNGOS agent realm, `Player::SendStateKeyframe`, switched on with
/// MANGOS_KEYFRAME_SECONDS) sends, every so often, what a client logging in at that moment would be sent, between
/// these two opcodes, which no expansion uses. A client that is playing leaves out what lies between them (it has
/// that state); the recorder keeps it. A replay of a saved window then begins at the last keyframe before the
/// window with a blank client - the connect and character choice, then the keyframe in place of the original login,
/// then the stream from there - instead of running the whole session up to the window.
inline constexpr uint16_t kKeyframeBeginOpcode = 0x4F0;
inline constexpr uint16_t kKeyframeEndOpcode = 0x4F1;

class SessionReplay {
public:
    enum class Mode { Off, Record, Replay };

    /// What GameHandler::connect was called with, besides host and session key.
    struct ConnectInfo {
        std::string account;
        std::string expansion;
        uint32_t build = 0;
        uint32_t realmId = 0;
        // Application::sessionSetup of the recording client at the connect: window size, addons, configuration.
        // Empty in recordings made before the header carried it.
        std::string setup;
    };

    struct PacketRecord {
        uint16_t opcode = 0;
        std::vector<uint8_t> data;
    };

    /// Where the player stands and looks: canonical position and facing as in
    /// MovementInfo, the camera's orbit, the target.
    struct Pose {
        uint32_t mapId = 0;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        float orientation = 0.0f;
        float cameraYaw = 0.0f;
        float cameraPitch = 0.0f;
        float cameraDistance = 0.0f;
        uint64_t target = 0;
        // The character as the last physics step left it (canonical position, character yaw in degrees). The
        // fields above are MovementInfo's, which the frame loop fills from this state at the start of the next
        // update: one step behind. A replay needs both to go on exactly where the recording was. Recordings
        // made before these fields existed have hasAhead false.
        bool hasAhead = false;
        float aheadX = 0.0f;
        float aheadY = 0.0f;
        float aheadZ = 0.0f;
        float aheadYawDeg = 0.0f;
    };

    struct SavedWindow {
        uint64_t firstFrame = 0;   // in the file's numbering; 0: the whole session, from the connect
        uint64_t lastFrame = 0;
        double seconds = 0.0;      // length of the window
        size_t bytes = 0;
        // The file holds the connect and character choice, then the session from the last state keyframe before
        // the window on, `leadSeconds` before the window. False: no such keyframe, the file holds the whole session.
        bool fromKeyframe = false;
        double leadSeconds = 0.0;
    };

    static SessionReplay& instance();

    /// Reads the environment variables above. Throws std::runtime_error on a
    /// file that cannot be opened or is not a recording.
    void configureFromEnv();
    /// Makes this a replay of the recording at `path` (what
    /// WOWEE_SESSION_REPLAY does). Throws std::runtime_error on a file that
    /// cannot be read or is not a recording.
    void openReplay(const std::string& path);
    /// Turns recording on (what WOWEE_SESSION_KEEP=1 does): sessions are kept
    /// in memory from the next world connect on. Not during a replay.
    void enableRecording();

    [[nodiscard]] bool replaying() const { return mode_ == Mode::Replay; }
    /// Recording is switched on; records begin with the world connect.
    [[nodiscard]] bool recordingEnabled() const { return mode_ == Mode::Record; }
    /// Recording has begun (the client has connected to a world server).
    [[nodiscard]] bool recording() const { return mode_ == Mode::Record && started_; }
    /// A replay is in its last recorded frame, or past it.
    [[nodiscard]] bool finished() const { return mode_ == Mode::Replay && started_ && frameIndex_ >= frames_.size(); }
    /// A replay is running the part before its window, merged and unpaced.
    [[nodiscard]] bool fastForwarding() const { return mode_ == Mode::Replay && started_ && frameIndex_ < windowFirstFrame_; }
    /// A replay stands at the first frame of its window until release().
    [[nodiscard]] bool holding() const { return holding_; }
    void release() { holding_ = false; }

    // What a viewer of a replay steers (WOWEE_REPLAY_VIEWER=1, see docs/session-replay.md).
    /// The replay stands: frames pass with no time and nothing recorded in them.
    [[nodiscard]] bool paused() const { return paused_; }
    void setPaused(bool paused) { paused_ = paused; }
    /// The replay stands while the client loads a world it entered on the way to a frame it runs on to: unpaced
    /// frames would pass the recording by while the loading takes its wall-clock time.
    void setWaitingForWorld(bool waiting) { waitingForWorld_ = waiting; }
    /// Whether the part the replay runs through unwatched may merge recorded frames (the client is in the world).
    /// On the character screen every recorded frame is run by itself: what the client does there (list request,
    /// list, choice, entry) depends on the order of frames, and merged frames bring answers before their questions.
    void setMergingFrames(bool merging) { mergingFrames_ = merging; }
    /// How many recorded seconds pass per second watched (0.25 to 16).
    [[nodiscard]] double speed() const { return speed_; }
    void setSpeed(double speed);
    /// Recorded time up to the frame in progress, and of the whole recording.
    [[nodiscard]] double positionSeconds() const;
    [[nodiscard]] double lengthSeconds() const;
    /// Runs on as the part before a window does (merged, unpaced, undrawn) to the first frame at or after `seconds`
    /// that has a pose before it, then stands until the world has loaded. False, and nothing changes, while the
    /// replay stands or runs towards a frame already, or when no such frame lies ahead.
    bool seekTo(double seconds);
    /// The recorded times at which the server sent `opcode` (a wire opcode).
    [[nodiscard]] std::vector<double> serverPacketSeconds(uint16_t opcode) const;

    /// The world connect while playing: a new session's records begin here.
    void beginRecording(const ConnectInfo& info);
    /// Replay: what the recorded session connected with.
    [[nodiscard]] const ConnectInfo& connectInfo() const { return connectInfo_; }
    /// Replay: the frame loop has made the world connect; frames follow.
    void beginReplay() {
        started_ = true;
        frameIndex_ = 1;  // the header's frame: what was left of the frame the connect was made in
        groupFirst_ = 0;
    }
    [[nodiscard]] bool started() const { return started_; }

    /// Top of a frame. Playing: stores the delta. Replay: moves on in the
    /// recording and returns the delta to run the frame with (the live one
    /// once finished or while holding).
    int64_t beginFrame(int64_t liveDeltaNs);
    /// Number of the frame in progress, the same while playing and replaying.
    [[nodiscard]] uint64_t frameIndex() const { return frameIndex_; }

    /// An event the frame took from SDL. Events of windows other than the
    /// main one are not kept.
    void recordEvent(const SDL_Event& event, SDL_WindowID mainWindow);
    /// Replay: the frame's next recorded event, for the main window given.
    bool nextEvent(SDL_Event* out, SDL_WindowID mainWindow);

    /// After the frame's events. Playing: stores what SDL reports as held.
    /// Replay: makes the recorded state the one the functions below return.
    void syncInputState();
    [[nodiscard]] const bool* keyboardState(int* count) const;
    SDL_MouseButtonFlags mouseState(float* x, float* y) const;
    [[nodiscard]] SDL_Keymod modState() const;

    void recordServerPacket(uint16_t opcode, const std::vector<uint8_t>& data);
    void recordClientPacket(uint16_t opcode, const std::vector<uint8_t>& data);

    /// Does the replay follow the session? What the replaying client would send, against what the recording
    /// client sent. A replay that leaves the session's course (another window under a click, a key that means
    /// something else) sends other packets. Counted per wire opcode, from the window's first frame on:
    ///   same     sent here and in the session within kCheckSeconds of recorded time, with the same bytes
    ///   changed  the same opcode on both sides, other bytes (movement packets carry the client's clock)
    ///   missing  sent in the session, not here
    ///   extra    sent here, not in the session
    struct ClientPacketCount {
        uint64_t same = 0;
        uint64_t changed = 0;
        uint64_t missing = 0;
        uint64_t extra = 0;
    };
    /// Replay: a packet the client would send now.
    void checkClientPacket(uint16_t opcode, const std::vector<uint8_t>& data);
    /// Replay, at its end: the counts as JSON, {"0x13d": {"same": 1, "changed": 0, "missing": 0, "extra": 0}, ...}.
    /// What still waits for a partner is counted as without one.
    [[nodiscard]] std::string clientPacketCheck();
    /// Replay: the server packets of the frame in progress, once.
    std::vector<PacketRecord> takeServerPackets();

    void recordEnterWorld(uint64_t characterGuid);
    /// Replay: the character entered in the frame in progress, once.
    std::optional<uint64_t> takeEnterWorld();

    /// End of a frame in the world while playing; kept four times a second.
    void recordPose(const Pose& pose);
    /// Replay: once, in the last frame before the window, the pose to put the
    /// player in. The replay holds from then until release().
    std::optional<Pose> takeWindowPose();

    /// Writes the last `seconds` of the session to `path`: the connect and character choice, then everything from
    /// the last state keyframe before that window on (see kKeyframeBeginOpcode). A session without a keyframe
    /// before the window (a server that sends none, a window reaching back before the first) is written whole,
    /// with the window marked; SavedWindow says which. Throws std::runtime_error when nothing is being recorded
    /// or the file cannot be written.
    SavedWindow saveWindow(const std::string& path, double seconds);

    [[nodiscard]] bool tracing() const { return trace_ != nullptr; }
    void trace(const std::string& line);

    void close();

private:
    enum Tag : uint8_t {
        kHeader = 'H',       // JSON: version, account, expansion, build, realm, setup
        kWindow = 'M',       // u64 first frame of the window (directly after the header; absent: whole session)
        kFrame = 'F',        // i64 delta time in nanoseconds
        kEvent = 'E',        // u32 SDL event type, then fields by type (see .cpp)
        kInputState = 'S',   // u16 modifiers, f32 x, f32 y, u32 buttons, u16 count, u16 scancodes held
        kServerPacket = 'P', // u16 opcode, bytes
        kClientPacket = 'O', // u16 opcode, bytes
        kEnterWorld = 'W',   // u64 character guid
        kPose = 'C',         // u32 map, f32 x y z facing, f32 camera yaw pitch distance, u64 target, then f32 x y z yaw of the last physics step
    };

    struct Frame {
        int64_t deltaNs = 0;
        std::vector<std::vector<uint8_t>> events;
        std::vector<uint8_t> inputState;
        std::vector<PacketRecord> serverPackets;
        std::vector<PacketRecord> clientPackets;
        std::optional<uint64_t> enterWorld;
        std::optional<Pose> pose;
    };

    struct PoseMark {
        uint64_t frame = 0;
        int64_t elapsedNs = 0;
    };

    void write(Tag tag, const std::vector<uint8_t>& payload);
    void applyKeyframes();

    Mode mode_ = Mode::Off;
    bool started_ = false;
    std::FILE* file_ = nullptr;
    std::FILE* trace_ = nullptr;
    ConnectInfo connectInfo_;

    // Playing: every record since the connect, as it would stand in a file.
    std::vector<uint8_t> log_;
    static constexpr size_t kMaxLogBytes = size_t{512} << 20;  // about three days at 2 KB per second
    bool overflowed_ = false;
    size_t headerBytes_ = 0;
    int64_t elapsedNs_ = 0;
    int64_t lastPoseNs_ = 0;
    std::vector<PoseMark> poseMarks_;
    // What saveWindow needs to leave out the part before a keyframe. Frames here are numbered as a replay holds
    // them (frames_ index: the header's frame is 0).
    struct EntryMark {
        uint64_t frame = 0;
        uint64_t guid = 0;
        size_t guidOffset = 0;      // of the guid in log_
    };
    struct KeyframeMark {
        uint64_t frame = 0;         // the begin marker's
        size_t frameOffset = 0;     // of that frame's kFrame record in log_
        int64_t elapsedNs = 0;
        uint64_t endFrame = 0;
        bool whole = false;         // the end marker has come
    };
    std::vector<EntryMark> entryMarks_;
    std::vector<KeyframeMark> keyframeMarks_;
    size_t frameOffset_ = 0;                        // of the kFrame record of the frame in progress
    std::optional<size_t> afterFirstEntryOffset_;   // of the kFrame record after the first entry's frame

    // Replay.
    std::vector<Frame> frames_;
    uint64_t windowFirstFrame_ = 0;
    // A replay that starts from a state keyframe leaves out frames_[skipFrom_ .. skipTo_): everything between the
    // character's entry into the world and the keyframe (see applyKeyframes).
    size_t skipFrom_ = 0;
    size_t skipTo_ = 0;
    bool windowPoseTaken_ = false;
    bool holding_ = false;
    bool paused_ = false;
    bool waitingForWorld_ = false;
    bool mergingFrames_ = true;
    double speed_ = 1.0;
    std::vector<int64_t> frameStartNs_;  // recorded time before frames_[i]; one more entry than frames
    size_t groupFirst_ = 0;          // frames_[groupFirst_ .. frameIndex_) are the frame in progress
    size_t eventFrame_ = 0;
    size_t eventCursor_ = 0;
    std::string textStorage_;        // a replayed text event points into this

    // The sent-packet check: packets of either side that wait for their partner on the other.
    static constexpr int64_t kCheckNs = 2'000'000'000;
    struct WaitingPacket {
        int64_t atNs = 0;            // recorded time
        PacketRecord packet;
    };
    void expireWaitingPackets(int64_t nowNs);
    std::vector<WaitingPacket> sessionWaiting_;   // sent in the session, not yet here
    std::vector<WaitingPacket> replayWaiting_;    // sent here, not yet in the session
    std::vector<std::pair<uint16_t, ClientPacketCount>> checkCounts_;
    ClientPacketCount& checkCount(uint16_t opcode);
    static constexpr uint64_t kCheckLinesPerOpcode = 12;   // packets without a partner that are logged, per opcode

    uint64_t frameIndex_ = 0;        // frames begun, the header's included

    std::array<bool, SDL_SCANCODE_COUNT> keys_{};
    float mouseX_ = 0.0f;
    float mouseY_ = 0.0f;
    SDL_MouseButtonFlags mouseButtons_ = 0;
    SDL_Keymod mods_ = SDL_KMOD_NONE;
};

/// Held keys, pointer and modifiers as the frame is to see them: SDL's own
/// while playing, the recorded ones during a replay. Client code asks here
/// instead of SDL_GetKeyboardState, SDL_GetMouseState and SDL_GetModState.
namespace inputstate {
inline const bool* keyboard(int* count) {
    const auto& replay = SessionReplay::instance();
    return replay.replaying() ? replay.keyboardState(count) : SDL_GetKeyboardState(count);
}
inline SDL_MouseButtonFlags mouse(float* x, float* y) {
    const auto& replay = SessionReplay::instance();
    return replay.replaying() ? replay.mouseState(x, y) : SDL_GetMouseState(x, y);
}
inline SDL_Keymod mods() {
    const auto& replay = SessionReplay::instance();
    return replay.replaying() ? replay.modState() : SDL_GetModState();
}
}  // namespace inputstate

}  // namespace wowee::core
