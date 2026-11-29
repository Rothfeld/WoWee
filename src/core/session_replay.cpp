#include "core/session_replay.hpp"

#include "core/logger.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <system_error>

namespace wowee::core {

namespace {

constexpr int kVersion = 1;

class Writer {
public:
    template <class T>
    void put(T value) {
        const size_t at = bytes.size();
        bytes.resize(at + sizeof(T));
        std::memcpy(bytes.data() + at, &value, sizeof(T));
    }
    void putBytes(const uint8_t* data, size_t size) { bytes.insert(bytes.end(), data, data + size); }
    std::vector<uint8_t> bytes;
};

class Reader {
public:
    explicit Reader(const std::vector<uint8_t>& bytes) : bytes_(bytes) {}
    template <class T>
    T get() {
        if (at_ + sizeof(T) > bytes_.size()) throw std::runtime_error("session recording: record shorter than its fields");
        T value;
        std::memcpy(&value, bytes_.data() + at_, sizeof(T));
        at_ += sizeof(T);
        return value;
    }
    [[nodiscard]] size_t left() const { return bytes_.size() - at_; }
    [[nodiscard]] const uint8_t* rest() const { return bytes_.data() + at_; }

private:
    const std::vector<uint8_t>& bytes_;
    size_t at_ = 0;
};

}  // namespace

SessionReplay& SessionReplay::instance() {
    static SessionReplay replay;
    return replay;
}

void SessionReplay::configureFromEnv() {
    const char* record = std::getenv("WOWEE_SESSION_RECORD");
    const char* replay = std::getenv("WOWEE_SESSION_REPLAY");
    if (record && *record && replay && *replay) {
        throw std::runtime_error("WOWEE_SESSION_RECORD and WOWEE_SESSION_REPLAY are both set");
    }
    const char* keep = std::getenv("WOWEE_SESSION_KEEP");
    const bool keepAsked = keep && std::string(keep) == "1";
    if (keep && *keep && !keepAsked) {
        throw std::runtime_error(std::string("WOWEE_SESSION_KEEP is \"") + keep + "\"; the only value it takes is 1");
    }
    if (keepAsked && replay && *replay) {
        throw std::runtime_error("WOWEE_SESSION_KEEP and WOWEE_SESSION_REPLAY are both set");
    }
    if (record && *record) {
        file_ = std::fopen(record, "wb");
        if (!file_) throw std::runtime_error(std::string("session recording: cannot write ") + record);
        enableRecording();
        LOG_INFO("Session recording to ", record, " from the world connect on");
    } else if (replay && *replay) {
        openReplay(replay);
    } else if (keepAsked) {
        enableRecording();
        LOG_INFO("Session recording in memory from the world connect on (WOWEE_SESSION_KEEP=1)");
    }
    if (const char* trace = std::getenv("WOWEE_SESSION_TRACE"); trace && *trace) {
        trace_ = std::fopen(trace, "w");
        if (!trace_) throw std::runtime_error(std::string("session trace: cannot write ") + trace);
    }
}

void SessionReplay::write(Tag tag, const std::vector<uint8_t>& payload) {
    const auto length = static_cast<uint32_t>(payload.size());
    const uint8_t head[5] = {static_cast<uint8_t>(tag), static_cast<uint8_t>(length), static_cast<uint8_t>(length >> 8),
                             static_cast<uint8_t>(length >> 16), static_cast<uint8_t>(length >> 24)};
    if (!overflowed_ && log_.size() + sizeof(head) + payload.size() > kMaxLogBytes) {
        overflowed_ = true;
        LOG_WARNING("Session recording: the session has passed ", kMaxLogBytes, " bytes of records; it is no longer kept, and "
                    "saving a replay is refused until the next world connect");
    }
    if (!overflowed_) {
        log_.insert(log_.end(), head, head + sizeof(head));
        log_.insert(log_.end(), payload.begin(), payload.end());
    }
    if (file_ && (std::fwrite(head, 1, sizeof(head), file_) != sizeof(head) ||
                  (length && std::fwrite(payload.data(), 1, length, file_) != length))) {
        throw std::runtime_error("session recording: write failed");
    }
}

void SessionReplay::openReplay(const std::string& path) {
    std::error_code sizeError;
    const std::uintmax_t fileSize = std::filesystem::file_size(path, sizeError);
    std::FILE* in = sizeError ? nullptr : std::fopen(path.c_str(), "rb");
    if (!in) throw std::runtime_error("session replay: cannot read " + path);
    bool haveHeader = false;
    std::uintmax_t consumed = 0;
    for (;;) {
        uint8_t head[5];
        const size_t got = std::fread(head, 1, sizeof(head), in);
        if (got == 0) break;
        if (got != sizeof(head)) {
            // A recording cut off mid-record (the client was killed): what came before it is whole.
            LOG_WARNING("Session replay: ", path, " ends inside a record head; replaying up to there");
            break;
        }
        consumed += sizeof(head);
        // Every other record belongs to a frame, and the first frame is the header's.
        if (!haveHeader && head[0] != kHeader) {
            std::fclose(in);
            throw std::runtime_error("session replay: " + path + " does not begin with a header");
        }
        const uint32_t length = head[1] | (head[2] << 8) | (head[3] << 16) | (static_cast<uint32_t>(head[4]) << 24);
        // Checked against the file before the payload is allocated: a length read from a damaged record can say
        // four gigabytes.
        if (length > fileSize - consumed) {
            LOG_WARNING("Session replay: ", path, " ends inside a record; replaying up to there");
            break;
        }
        std::vector<uint8_t> payload(length);
        if (length && std::fread(payload.data(), 1, length, in) != length) {
            std::fclose(in);
            throw std::runtime_error("session replay: reading " + path + " failed");
        }
        consumed += length;
        Reader reader(payload);
        switch (head[0]) {
            case kHeader: {
                const auto header = nlohmann::json::parse(payload.begin(), payload.end());
                if (header.at("version").get<int>() != kVersion) {
                    std::fclose(in);
                    throw std::runtime_error("session replay: " + path + " has version " + header.at("version").dump() +
                                             ", this client reads " + std::to_string(kVersion));
                }
                connectInfo_.account = header.at("account").get<std::string>();
                connectInfo_.expansion = header.at("expansion").get<std::string>();
                connectInfo_.build = header.at("build").get<uint32_t>();
                connectInfo_.realmId = header.at("realm").get<uint32_t>();
                if (header.contains("setup")) connectInfo_.setup = header.at("setup").dump();
                haveHeader = true;
                frames_.emplace_back();  // what happens between the connect and the next frame's top
                break;
            }
            case kFrame:
                frames_.emplace_back();
                frames_.back().deltaNs = reader.get<int64_t>();
                break;
            case kEvent:
                frames_.back().events.push_back(std::move(payload));
                break;
            case kInputState:
                frames_.back().inputState = std::move(payload);
                break;
            case kServerPacket: {
                PacketRecord packet;
                packet.opcode = reader.get<uint16_t>();
                packet.data.assign(reader.rest(), reader.rest() + reader.left());
                frames_.back().serverPackets.push_back(std::move(packet));
                break;
            }
            case kClientPacket: {
                PacketRecord packet;
                packet.opcode = reader.get<uint16_t>();
                packet.data.assign(reader.rest(), reader.rest() + reader.left());
                frames_.back().clientPackets.push_back(std::move(packet));
                break;
            }
            case kWindow:
                windowFirstFrame_ = reader.get<uint64_t>();
                break;
            case kPose: {
                Pose pose;
                pose.mapId = reader.get<uint32_t>();
                pose.x = reader.get<float>();
                pose.y = reader.get<float>();
                pose.z = reader.get<float>();
                pose.orientation = reader.get<float>();
                pose.cameraYaw = reader.get<float>();
                pose.cameraPitch = reader.get<float>();
                pose.cameraDistance = reader.get<float>();
                pose.target = reader.get<uint64_t>();
                if (reader.left() >= 4 * sizeof(float)) {
                    pose.hasAhead = true;
                    pose.aheadX = reader.get<float>();
                    pose.aheadY = reader.get<float>();
                    pose.aheadZ = reader.get<float>();
                    pose.aheadYawDeg = reader.get<float>();
                }
                frames_.back().pose = pose;
                break;
            }
            case kEnterWorld:
                frames_.back().enterWorld = reader.get<uint64_t>();
                break;
            default:
                std::fclose(in);
                throw std::runtime_error("session replay: " + path + " has a record of unknown kind " + std::to_string(head[0]));
        }
    }
    std::fclose(in);
    if (!haveHeader) throw std::runtime_error("session replay: " + path + " is empty");
    if (windowFirstFrame_ > frames_.size() || (windowFirstFrame_ > 0 && !frames_[windowFirstFrame_ - 1].pose)) {
        throw std::runtime_error("session replay: " + path + " marks frame " + std::to_string(windowFirstFrame_) +
                                 " as the window's first, and has no pose there");
    }
    applyKeyframes();
    frameStartNs_.assign(frames_.size() + 1, 0);
    for (size_t frame = 0; frame < frames_.size(); ++frame) frameStartNs_[frame + 1] = frameStartNs_[frame] + frames_[frame].deltaNs;
    mode_ = Mode::Replay;
    LOG_INFO("Session replay of ", path, ": ", frames_.size(), " frames, window from frame ", windowFirstFrame_,
             ", account ", connectInfo_.account, ", expansion ", connectInfo_.expansion, ", build ", connectInfo_.build);
}

void SessionReplay::enableRecording() {
    if (mode_ == Mode::Replay) throw std::runtime_error("session recording cannot be turned on during a replay");
    mode_ = Mode::Record;
}

void SessionReplay::beginRecording(const ConnectInfo& info) {
    if (mode_ != Mode::Record) return;
    // A new world connect is a new session: what a replay needs begins here.
    log_.clear();
    overflowed_ = false;
    poseMarks_.clear();
    entryMarks_.clear();
    keyframeMarks_.clear();
    frameOffset_ = 0;
    afterFirstEntryOffset_.reset();
    elapsedNs_ = 0;
    lastPoseNs_ = 0;
    connectInfo_ = info;
    nlohmann::json headerJson{{"version", kVersion}, {"account", info.account}, {"expansion", info.expansion},
                              {"build", info.build}, {"realm", info.realmId}};
    if (!info.setup.empty()) headerJson["setup"] = nlohmann::json::parse(info.setup);
    const std::string header = headerJson.dump();
    write(kHeader, std::vector<uint8_t>(header.begin(), header.end()));
    headerBytes_ = log_.size();
    started_ = true;
    frameIndex_ = 1;  // as in a replay: the header's frame is the first
    LOG_INFO("Session recording begins: account ", info.account, ", expansion ", info.expansion, ", build ", info.build);
}

void SessionReplay::applyKeyframes() {
    // Where the state keyframes lie: (frame, packet) of each begin and end marker.
    struct Mark {
        size_t frame;
        size_t packet;
    };
    std::vector<std::pair<Mark, Mark>> keyframes;
    std::optional<Mark> open;
    std::optional<size_t> entered;
    for (size_t frame = 0; frame < frames_.size(); ++frame) {
        if (frames_[frame].enterWorld && !entered) entered = frame;
        const auto& packets = frames_[frame].serverPackets;
        for (size_t packet = 0; packet < packets.size(); ++packet) {
            if (packets[packet].opcode == kKeyframeBeginOpcode) {
                // A begin inside a keyframe (a server fault) opens nothing new: the playing client left out
                // everything from the first begin to the end marker, and so does the replay.
                if (open) LOG_WARNING("Session replay: keyframe begin inside a keyframe, frame ", frame);
                else open = Mark{frame, packet};
            } else if (packets[packet].opcode == kKeyframeEndOpcode && open) {
                keyframes.push_back({*open, Mark{frame, packet}});
                open.reset();
            }
        }
    }
    // The last whole keyframe that ends before the window's first frame (frames_[windowFirstFrame_ - 1]) is where
    // the replay starts; without a window, or without one before it, the replay starts at the connect.
    std::optional<size_t> chosen;
    if (windowFirstFrame_ > 0 && entered) {
        for (size_t i = 0; i < keyframes.size(); ++i) {
            if (keyframes[i].first.frame > *entered && keyframes[i].second.frame + 1 < windowFirstFrame_) chosen = i;
        }
    }
    // Last to first, so that earlier packet positions stay valid while packets are taken out.
    for (size_t i = keyframes.size(); i-- > 0;) {
        const auto [begin, end] = keyframes[i];
        if (chosen && i == *chosen) {
            // Kept: what lies between the markers, and all that follows. Gone: the markers and what the keyframe's
            // first frame brought before it, which belongs to the state the keyframe replaces.
            auto& last = frames_[end.frame].serverPackets;
            last.erase(last.begin() + static_cast<std::ptrdiff_t>(end.packet));
            auto& first = frames_[begin.frame].serverPackets;
            first.erase(first.begin(), first.begin() + static_cast<std::ptrdiff_t>(begin.packet) + 1);
            // The replay enters the world once, as the character the keyframe describes: the last one chosen before
            // it (a session may log out and enter with another character any number of times).
            for (size_t frame = begin.frame + 1; frame-- > *entered;) {
                if (frames_[frame].enterWorld) {
                    frames_[*entered].enterWorld = frames_[frame].enterWorld;
                    break;
                }
            }
            skipFrom_ = *entered + 1;
            skipTo_ = begin.frame;
            continue;
        }
        // As the playing client did: the keyframe is left out, markers included.
        for (size_t frame = end.frame + 1; frame-- > begin.frame;) {
            auto& packets = frames_[frame].serverPackets;
            const size_t from = frame == begin.frame ? begin.packet : 0;
            const size_t to = frame == end.frame ? end.packet + 1 : packets.size();
            packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(from), packets.begin() + static_cast<std::ptrdiff_t>(to));
        }
    }
    if (open) {
        // A recording cut off inside a keyframe: its part is left out like a whole one.
        for (size_t frame = frames_.size(); frame-- > open->frame;) {
            auto& packets = frames_[frame].serverPackets;
            packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(frame == open->frame ? open->packet : 0), packets.end());
        }
    }
    LOG_INFO("Session replay: ", keyframes.size(), " state keyframes in the recording",
             chosen ? ", starting from the one at frame " + std::to_string(skipTo_ + 1) + " (frames " + std::to_string(skipFrom_ + 1) + ".." +
                          std::to_string(skipTo_) + " left out)"
                    : std::string(", starting from the connect"));
}

int64_t SessionReplay::beginFrame(int64_t liveDeltaNs) {
    if (!started_) return liveDeltaNs;
    if (mode_ == Mode::Record) {
        // The frame before is whole on disk from here on: a client that is killed leaves a recording that replays.
        if (file_) std::fflush(file_);
        if (trace_) std::fflush(trace_);
        Writer writer;
        writer.put<int64_t>(liveDeltaNs);
        frameOffset_ = log_.size();
        if (!entryMarks_.empty() && !afterFirstEntryOffset_) afterFirstEntryOffset_ = frameOffset_;
        write(kFrame, writer.bytes);
        ++frameIndex_;
        elapsedNs_ += liveDeltaNs;
        return liveDeltaNs;
    }
    if (trace_) std::fflush(trace_);
    eventCursor_ = 0;
    if (holding_ || waitingForWorld_ || frameIndex_ >= frames_.size()) {
        groupFirst_ = frameIndex_;  // nothing recorded belongs to this frame
        eventFrame_ = frameIndex_;
        return liveDeltaNs;
    }
    if (paused_) {
        groupFirst_ = frameIndex_;
        eventFrame_ = frameIndex_;
        return 0;  // no time passes: what is held in the recording moves nothing
    }
    // From the character's entry into the world straight to the state keyframe the replay starts from.
    if (skipTo_ > skipFrom_ && frameIndex_ == skipFrom_) frameIndex_ = skipTo_;
    groupFirst_ = frameIndex_;
    eventFrame_ = frameIndex_;
    int64_t deltaNs = 0;
    // Before the window: recorded frames merged up to kMergedFrameNs, and never across the character's entry into
    // the world (the character screen acts on it in the frame it is in). In the window: one recorded frame.
    constexpr int64_t kMergedFrameNs = 200'000'000;
    do {
        // From the window on, what the session sent in this frame waits for the replaying client to send it too.
        if (frameIndex_ >= windowFirstFrame_) {
            for (const PacketRecord& packet : frames_[frameIndex_].clientPackets) {
                const int64_t atNs = frameStartNs_[frameIndex_];
                auto partner = std::find_if(replayWaiting_.begin(), replayWaiting_.end(), [&](const WaitingPacket& waiting) {
                    return waiting.packet.opcode == packet.opcode && waiting.packet.data == packet.data;
                });
                if (partner == replayWaiting_.end()) {
                    sessionWaiting_.push_back({atNs, packet});
                } else {
                    ++checkCount(packet.opcode).same;
                    replayWaiting_.erase(partner);
                }
            }
            expireWaitingPackets(frameStartNs_[frameIndex_]);
        }
        deltaNs += frames_[frameIndex_].deltaNs;
        ++frameIndex_;
    } while (mergingFrames_ && frameIndex_ < windowFirstFrame_ && deltaNs + frames_[frameIndex_].deltaNs <= kMergedFrameNs &&
             !frames_[frameIndex_].enterWorld && !frames_[frameIndex_ - 1].enterWorld);
    return deltaNs;
}

void SessionReplay::recordEvent(const SDL_Event& event, SDL_WindowID mainWindow) {
    if (!recording()) return;
    Writer writer;
    writer.put<uint32_t>(event.type);
    switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            if (event.key.windowID != mainWindow) return;
            writer.put<uint32_t>(event.key.which);
            writer.put<uint32_t>(event.key.scancode);
            writer.put<uint32_t>(event.key.key);
            writer.put<uint16_t>(event.key.mod);
            writer.put<uint16_t>(event.key.raw);
            writer.put<uint8_t>(event.key.down);
            writer.put<uint8_t>(event.key.repeat);
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (event.motion.windowID != mainWindow) return;
            writer.put<uint32_t>(event.motion.which);
            writer.put<uint32_t>(event.motion.state);
            writer.put<float>(event.motion.x);
            writer.put<float>(event.motion.y);
            writer.put<float>(event.motion.xrel);
            writer.put<float>(event.motion.yrel);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (event.button.windowID != mainWindow) return;
            writer.put<uint32_t>(event.button.which);
            writer.put<uint8_t>(event.button.button);
            writer.put<uint8_t>(event.button.down);
            writer.put<uint8_t>(event.button.clicks);
            writer.put<float>(event.button.x);
            writer.put<float>(event.button.y);
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            if (event.wheel.windowID != mainWindow) return;
            writer.put<uint32_t>(event.wheel.which);
            writer.put<float>(event.wheel.x);
            writer.put<float>(event.wheel.y);
            writer.put<uint32_t>(event.wheel.direction);
            writer.put<float>(event.wheel.mouse_x);
            writer.put<float>(event.wheel.mouse_y);
            writer.put<int32_t>(event.wheel.integer_x);
            writer.put<int32_t>(event.wheel.integer_y);
            break;
        case SDL_EVENT_TEXT_INPUT:
            if (event.text.windowID != mainWindow) return;
            writer.putBytes(reinterpret_cast<const uint8_t*>(event.text.text), std::strlen(event.text.text));
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
        case SDL_EVENT_WINDOW_MOUSE_ENTER:
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
            if (event.window.windowID != mainWindow) return;
            break;
        default:
            return;  // resizes, device changes, quit: the replaying client has its own
    }
    write(kEvent, writer.bytes);
}

bool SessionReplay::nextEvent(SDL_Event* out, SDL_WindowID mainWindow) {
    while (eventFrame_ < frameIndex_ && eventFrame_ < frames_.size() && eventCursor_ >= frames_[eventFrame_].events.size()) {
        ++eventFrame_;
        eventCursor_ = 0;
    }
    if (!started_ || eventFrame_ >= frameIndex_ || eventFrame_ >= frames_.size()) return false;
    Reader reader(frames_[eventFrame_].events[eventCursor_++]);
    SDL_Event event{};
    event.type = reader.get<uint32_t>();
    event.common.timestamp = SDL_GetTicksNS();
    switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            event.key.windowID = mainWindow;
            event.key.which = reader.get<uint32_t>();
            event.key.scancode = static_cast<SDL_Scancode>(reader.get<uint32_t>());
            event.key.key = reader.get<uint32_t>();
            event.key.mod = reader.get<uint16_t>();
            event.key.raw = reader.get<uint16_t>();
            event.key.down = reader.get<uint8_t>() != 0;
            event.key.repeat = reader.get<uint8_t>() != 0;
            break;
        case SDL_EVENT_MOUSE_MOTION:
            event.motion.windowID = mainWindow;
            event.motion.which = reader.get<uint32_t>();
            event.motion.state = reader.get<uint32_t>();
            event.motion.x = reader.get<float>();
            event.motion.y = reader.get<float>();
            event.motion.xrel = reader.get<float>();
            event.motion.yrel = reader.get<float>();
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            event.button.windowID = mainWindow;
            event.button.which = reader.get<uint32_t>();
            event.button.button = reader.get<uint8_t>();
            event.button.down = reader.get<uint8_t>() != 0;
            event.button.clicks = reader.get<uint8_t>();
            event.button.x = reader.get<float>();
            event.button.y = reader.get<float>();
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            event.wheel.windowID = mainWindow;
            event.wheel.which = reader.get<uint32_t>();
            event.wheel.x = reader.get<float>();
            event.wheel.y = reader.get<float>();
            event.wheel.direction = static_cast<SDL_MouseWheelDirection>(reader.get<uint32_t>());
            event.wheel.mouse_x = reader.get<float>();
            event.wheel.mouse_y = reader.get<float>();
            event.wheel.integer_x = reader.get<int32_t>();
            event.wheel.integer_y = reader.get<int32_t>();
            break;
        case SDL_EVENT_TEXT_INPUT:
            event.text.windowID = mainWindow;
            textStorage_.assign(reinterpret_cast<const char*>(reader.rest()), reader.left());
            event.text.text = textStorage_.c_str();
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
        case SDL_EVENT_WINDOW_MOUSE_ENTER:
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
            event.window.windowID = mainWindow;
            break;
        default:
            throw std::runtime_error("session replay: recorded event of a type this client does not replay: " + std::to_string(event.type));
    }
    *out = event;
    return true;
}

void SessionReplay::syncInputState() {
    if (recording()) {
        int count = 0;
        const bool* keys = SDL_GetKeyboardState(&count);
        float x = 0.0f;
        float y = 0.0f;
        const SDL_MouseButtonFlags buttons = SDL_GetMouseState(&x, &y);
        Writer writer;
        writer.put<uint16_t>(SDL_GetModState());
        writer.put<float>(x);
        writer.put<float>(y);
        writer.put<uint32_t>(buttons);
        std::vector<uint16_t> held;
        for (int i = 0; i < count; ++i) {
            if (keys[i]) held.push_back(static_cast<uint16_t>(i));
        }
        writer.put<uint16_t>(static_cast<uint16_t>(held.size()));
        for (const uint16_t scancode : held) writer.put<uint16_t>(scancode);
        write(kInputState, writer.bytes);
        return;
    }
    if (mode_ != Mode::Replay || !started_) return;
    // The last recorded state of the frame in progress.
    const Frame* frame = nullptr;
    for (size_t i = groupFirst_; i < frameIndex_ && i < frames_.size(); ++i) {
        if (!frames_[i].inputState.empty()) frame = &frames_[i];
    }
    if (!frame) return;
    Reader reader(frame->inputState);
    mods_ = static_cast<SDL_Keymod>(reader.get<uint16_t>());
    mouseX_ = reader.get<float>();
    mouseY_ = reader.get<float>();
    mouseButtons_ = reader.get<uint32_t>();
    keys_.fill(false);
    const uint16_t held = reader.get<uint16_t>();
    for (uint16_t i = 0; i < held; ++i) {
        const uint16_t scancode = reader.get<uint16_t>();
        if (scancode < keys_.size()) keys_[scancode] = true;
    }
}

const bool* SessionReplay::keyboardState(int* count) const {
    if (count) *count = static_cast<int>(keys_.size());
    return keys_.data();
}

SDL_MouseButtonFlags SessionReplay::mouseState(float* x, float* y) const {
    if (x) *x = mouseX_;
    if (y) *y = mouseY_;
    return mouseButtons_;
}

SDL_Keymod SessionReplay::modState() const { return mods_; }

void SessionReplay::recordServerPacket(uint16_t opcode, const std::vector<uint8_t>& data) {
    if (!recording()) return;
    Writer writer;
    writer.put<uint16_t>(opcode);
    writer.putBytes(data.data(), data.size());
    if (opcode == kKeyframeBeginOpcode && (keyframeMarks_.empty() || keyframeMarks_.back().whole)) {
        keyframeMarks_.push_back({.frame = frameIndex_ - 1, .frameOffset = frameOffset_, .elapsedNs = elapsedNs_});
    } else if (opcode == kKeyframeEndOpcode && !keyframeMarks_.empty() && !keyframeMarks_.back().whole) {
        keyframeMarks_.back().endFrame = frameIndex_ - 1;
        keyframeMarks_.back().whole = true;
    }
    write(kServerPacket, writer.bytes);
}

void SessionReplay::recordClientPacket(uint16_t opcode, const std::vector<uint8_t>& data) {
    if (!recording()) return;
    Writer writer;
    writer.put<uint16_t>(opcode);
    writer.putBytes(data.data(), data.size());
    write(kClientPacket, writer.bytes);
}

SessionReplay::ClientPacketCount& SessionReplay::checkCount(uint16_t opcode) {
    for (auto& [counted, count] : checkCounts_) {
        if (counted == opcode) return count;
    }
    checkCounts_.emplace_back(opcode, ClientPacketCount{});
    return checkCounts_.back().second;
}

void SessionReplay::checkClientPacket(uint16_t opcode, const std::vector<uint8_t>& data) {
    if (mode_ != Mode::Replay || !started_ || holding_ || frameIndex_ < windowFirstFrame_ || frameIndex_ > frames_.size()) return;
    const int64_t nowNs = frameStartNs_[std::min<size_t>(frameIndex_, frames_.size())];
    auto partner = std::find_if(sessionWaiting_.begin(), sessionWaiting_.end(), [&](const WaitingPacket& waiting) {
        return waiting.packet.opcode == opcode && waiting.packet.data == data;
    });
    if (partner != sessionWaiting_.end()) {
        ++checkCount(opcode).same;
        sessionWaiting_.erase(partner);
        return;
    }
    replayWaiting_.push_back({nowNs, PacketRecord{opcode, data}});
}

void SessionReplay::expireWaitingPackets(int64_t nowNs) {
    // What has waited kCheckNs has no partner with the same bytes. One of the same opcode on the other side, waiting
    // as long: the same packet with other bytes. None: sent on one side only.
    const auto old = [&](const WaitingPacket& waiting) { return nowNs - waiting.atNs > kCheckNs; };
    for (size_t i = 0; i < sessionWaiting_.size();) {
        if (!old(sessionWaiting_[i])) {
            ++i;
            continue;
        }
        const uint16_t opcode = sessionWaiting_[i].packet.opcode;
        auto partner = std::find_if(replayWaiting_.begin(), replayWaiting_.end(),
                                    [&](const WaitingPacket& waiting) { return waiting.packet.opcode == opcode; });
        if (partner != replayWaiting_.end()) {
            ++checkCount(opcode).changed;
            replayWaiting_.erase(partner);
        } else {
            ClientPacketCount& count = checkCount(opcode);
            if (++count.missing + count.extra <= kCheckLinesPerOpcode) {
                LOG_WARNING("Session replay check: at ", static_cast<double>(sessionWaiting_[i].atNs) * 1e-9, " s the session sent opcode 0x",
                            std::hex, opcode, std::dec, " (", sessionWaiting_[i].packet.data.size(), " bytes), this replay did not");
            }
        }
        sessionWaiting_.erase(sessionWaiting_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    for (size_t i = 0; i < replayWaiting_.size();) {
        if (!old(replayWaiting_[i])) {
            ++i;
            continue;
        }
        const uint16_t opcode = replayWaiting_[i].packet.opcode;
        ClientPacketCount& count = checkCount(opcode);
        if (count.missing + ++count.extra <= kCheckLinesPerOpcode) {
            LOG_WARNING("Session replay check: at ", static_cast<double>(replayWaiting_[i].atNs) * 1e-9, " s this replay would send opcode 0x",
                        std::hex, opcode, std::dec, " (", replayWaiting_[i].packet.data.size(), " bytes), the session did not");
        }
        replayWaiting_.erase(replayWaiting_.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

std::string SessionReplay::clientPacketCheck() {
    expireWaitingPackets(frameStartNs_.back() + 2 * kCheckNs);
    nlohmann::json counts = nlohmann::json::object();
    for (const auto& [opcode, count] : checkCounts_) {
        char name[8];
        std::snprintf(name, sizeof(name), "0x%x", static_cast<unsigned>(opcode));
        counts[name] = {{"same", count.same}, {"changed", count.changed}, {"missing", count.missing}, {"extra", count.extra}};
    }
    return counts.dump();
}

std::vector<SessionReplay::PacketRecord> SessionReplay::takeServerPackets() {
    std::vector<PacketRecord> packets;
    if (!started_) return packets;
    for (size_t i = groupFirst_; i < frameIndex_ && i < frames_.size(); ++i) {
        for (auto& packet : frames_[i].serverPackets) packets.push_back(std::move(packet));
        frames_[i].serverPackets.clear();
    }
    return packets;
}

void SessionReplay::recordEnterWorld(uint64_t characterGuid) {
    if (!recording()) return;
    Writer writer;
    writer.put<uint64_t>(characterGuid);
    entryMarks_.push_back({.frame = frameIndex_ - 1, .guid = characterGuid, .guidOffset = log_.size() + 5});
    write(kEnterWorld, writer.bytes);
}

std::optional<uint64_t> SessionReplay::takeEnterWorld() {
    if (!started_) return std::nullopt;
    for (size_t i = groupFirst_; i < frameIndex_ && i < frames_.size(); ++i) {
        if (frames_[i].enterWorld) {
            const std::optional<uint64_t> guid = frames_[i].enterWorld;
            frames_[i].enterWorld.reset();
            return guid;
        }
    }
    return std::nullopt;
}

void SessionReplay::recordPose(const Pose& pose) {
    if (!recording() || (!poseMarks_.empty() && elapsedNs_ - lastPoseNs_ < 250'000'000)) return;
    Writer writer;
    writer.put<uint32_t>(pose.mapId);
    writer.put<float>(pose.x);
    writer.put<float>(pose.y);
    writer.put<float>(pose.z);
    writer.put<float>(pose.orientation);
    writer.put<float>(pose.cameraYaw);
    writer.put<float>(pose.cameraPitch);
    writer.put<float>(pose.cameraDistance);
    writer.put<uint64_t>(pose.target);
    if (pose.hasAhead) {
        writer.put<float>(pose.aheadX);
        writer.put<float>(pose.aheadY);
        writer.put<float>(pose.aheadZ);
        writer.put<float>(pose.aheadYawDeg);
    }
    write(kPose, writer.bytes);
    poseMarks_.push_back({frameIndex_, elapsedNs_});
    lastPoseNs_ = elapsedNs_;
}

void SessionReplay::setSpeed(double speed) {
    speed_ = std::clamp(speed, 0.25, 16.0);
}

double SessionReplay::positionSeconds() const {
    if (frameStartNs_.empty()) return 0.0;
    return static_cast<double>(frameStartNs_[std::min<size_t>(frameIndex_, frames_.size())]) * 1e-9;
}

double SessionReplay::lengthSeconds() const {
    return frameStartNs_.empty() ? 0.0 : static_cast<double>(frameStartNs_.back()) * 1e-9;
}

bool SessionReplay::seekTo(double seconds) {
    if (mode_ != Mode::Replay || !started_ || holding_ || fastForwarding() || frameIndex_ >= frames_.size()) return false;
    const auto wantedNs = static_cast<int64_t>(seconds * 1e9);
    for (size_t frame = frameIndex_ + 1; frame < frames_.size(); ++frame) {
        if (frameStartNs_[frame] >= wantedNs && frames_[frame - 1].pose) {
            windowFirstFrame_ = frame;
            windowPoseTaken_ = false;
            paused_ = false;
            LOG_INFO("Session replay: running on from frame ", frameIndex_, " to frame ", frame, " (", seconds, " s)");
            return true;
        }
    }
    return false;
}

std::vector<double> SessionReplay::serverPacketSeconds(uint16_t opcode) const {
    std::vector<double> seconds;
    for (size_t frame = 0; frame < frames_.size(); ++frame) {
        for (const PacketRecord& packet : frames_[frame].serverPackets) {
            if (packet.opcode == opcode) seconds.push_back(static_cast<double>(frameStartNs_[frame]) * 1e-9);
        }
    }
    return seconds;
}

std::optional<SessionReplay::Pose> SessionReplay::takeWindowPose() {
    if (mode_ != Mode::Replay || !started_ || windowPoseTaken_ || windowFirstFrame_ == 0 || frameIndex_ != windowFirstFrame_) {
        return std::nullopt;
    }
    windowPoseTaken_ = true;
    holding_ = true;
    // What was held in the frame before the window stays held while the replay stands (the caller keeps the
    // character from moving meanwhile): a key that is let go and found down again is taken up a frame late by
    // code that follows key transitions, and the window would begin a frame behind the recording.
    return frames_[windowFirstFrame_ - 1].pose;
}

SessionReplay::SavedWindow SessionReplay::saveWindow(const std::string& path, double seconds) {
    if (mode_ == Mode::Off) throw std::runtime_error("session recording is off; start the client with WOWEE_SESSION_KEEP=1 to keep sessions for replays");
    if (!recording()) throw std::runtime_error("no session is being recorded (not connected to a world server, or replaying)");
    if (overflowed_) throw std::runtime_error("this session is longer than the recorder keeps (" + std::to_string(kMaxLogBytes >> 20) + " MB of records)");
    SavedWindow saved;
    saved.lastFrame = frameIndex_;
    const auto wantedNs = static_cast<int64_t>(seconds * 1e9);
    // The latest pose at least `seconds` back; none that far back: the whole session.
    int64_t firstNs = 0;
    for (const PoseMark& mark : poseMarks_) {
        if (elapsedNs_ - mark.elapsedNs < wantedNs) break;
        saved.firstFrame = mark.frame;
        firstNs = mark.elapsedNs;
    }
    saved.seconds = static_cast<double>(elapsedNs_ - firstNs) * 1e-9;
    // The last whole keyframe that a replay of this window would start from (the rule of applyKeyframes): after
    // the first entry into the world, ended before the window's first frame.
    const KeyframeMark* keyframe = nullptr;
    if (saved.firstFrame > 0 && afterFirstEntryOffset_) {
        for (const KeyframeMark& mark : keyframeMarks_) {
            if (mark.whole && mark.frame > entryMarks_.front().frame && mark.endFrame + 1 < saved.firstFrame) keyframe = &mark;
        }
    }
    // Head: header, window mark, the frames up to the first entry into the world. Then, with a keyframe, the
    // session from the keyframe's frame on; without, all of it.
    std::vector<uint8_t> head(log_.begin(), log_.begin() + static_cast<std::ptrdiff_t>(headerBytes_));
    size_t headEnd = headerBytes_;
    size_t restBegin = headerBytes_;
    if (keyframe) {
        const uint64_t leftOut = keyframe->frame - entryMarks_.front().frame - 1;
        saved.firstFrame -= leftOut;
        saved.lastFrame -= leftOut;
        saved.fromKeyframe = true;
        saved.leadSeconds = static_cast<double>(firstNs - keyframe->elapsedNs) * 1e-9;
        headEnd = *afterFirstEntryOffset_;
        restBegin = keyframe->frameOffset;
    }
    Writer window;
    window.put<uint8_t>(kWindow);
    window.put<uint32_t>(sizeof(uint64_t));
    window.put<uint64_t>(saved.firstFrame);
    head.insert(head.end(), window.bytes.begin(), window.bytes.end());
    const size_t entriesBegin = head.size();
    head.insert(head.end(), log_.begin() + static_cast<std::ptrdiff_t>(headerBytes_), log_.begin() + static_cast<std::ptrdiff_t>(headEnd));
    if (keyframe) {
        // The one entry the file keeps is made as the character the keyframe describes: the last chosen before it.
        uint64_t guid = entryMarks_.front().guid;
        for (const EntryMark& entry : entryMarks_) {
            if (entry.frame <= keyframe->frame) guid = entry.guid;
        }
        std::memcpy(head.data() + entriesBegin + (entryMarks_.front().guidOffset - headerBytes_), &guid, sizeof(guid));
    }
    std::FILE* out = std::fopen(path.c_str(), "wb");
    if (!out) throw std::runtime_error("cannot write " + path);
    const bool written = std::fwrite(head.data(), 1, head.size(), out) == head.size() &&
                         std::fwrite(log_.data() + restBegin, 1, log_.size() - restBegin, out) == log_.size() - restBegin;
    const bool closed = std::fclose(out) == 0;
    if (!written || !closed) throw std::runtime_error("writing " + path + " failed");
    saved.bytes = head.size() + log_.size() - restBegin;
    LOG_INFO("Session replay saved: ", path, ", ", saved.bytes, " bytes, frames ", saved.firstFrame, "..", saved.lastFrame,
             " (", saved.seconds, " s)", saved.fromKeyframe ? ", from the state keyframe " + std::to_string(saved.leadSeconds) + " s before the window"
                                                              : std::string(", whole session (no state keyframe before the window)"));
    return saved;
}

void SessionReplay::trace(const std::string& line) {
    if (!trace_) return;
    std::fputs(line.c_str(), trace_);
    std::fputc('\n', trace_);
}

void SessionReplay::close() {
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    if (trace_) {
        std::fclose(trace_);
        trace_ = nullptr;
    }
}

}  // namespace wowee::core
