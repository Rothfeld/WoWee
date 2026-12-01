#include "core/agent_link.hpp"
#include "core/logger.hpp"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#if defined(__linux__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#define WOWEE_AGENT_LINK_AVAILABLE 1
#endif

namespace wowee {
namespace core {

namespace {
// Pictures wait here while the program reads; past this they are dropped.
constexpr size_t kMaxQueuedBytes = 64u * 1024u * 1024u;
// Ticks are a few hundred bytes. This many unread means the program stopped reading.
constexpr size_t kMaxQueuedMessages = 20000;
}

std::unique_ptr<AgentLink> AgentLink::fromEnvironment() {
    const char* path = std::getenv("WOWEE_AGENT_SOCKET");
    if (!path || !*path) return nullptr;
#ifdef WOWEE_AGENT_LINK_AVAILABLE
    return std::make_unique<AgentLink>(path);
#else
    throw std::runtime_error("WOWEE_AGENT_SOCKET is set, and this build has no agent link (Linux only)");
#endif
}

#ifdef WOWEE_AGENT_LINK_AVAILABLE

AgentLink::AgentLink(const std::string& path) : path_(path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) throw std::runtime_error("WOWEE_AGENT_SOCKET path too long: " + path);
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    listenFd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listenFd_ < 0) throw std::runtime_error(std::string("agent link socket: ") + std::strerror(errno));
    ::unlink(path.c_str());
    if (::bind(listenFd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listenFd_, 1) != 0) {
        const std::string reason = std::strerror(errno);
        ::close(listenFd_);
        throw std::runtime_error("agent link cannot listen on " + path + ": " + reason);
    }
    sender_ = std::thread([this] { senderLoop(); });
    LOG_INFO("Agent link listening on ", path);
}

AgentLink::~AgentLink() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (const int fd = connectionFd_.load(); fd >= 0) ::shutdown(fd, SHUT_RDWR);
    if (sender_.joinable()) sender_.join();
    if (const int fd = connectionFd_.exchange(-1); fd >= 0) ::close(fd);
    if (listenFd_ >= 0) ::close(listenFd_);
    // The path stays: a client started while this one shuts down has already
    // bound it again, and the next bind removes a stale one.
}

void AgentLink::closeConnection(const char* reason) {
    const int fd = connectionFd_.exchange(-1);
    if (fd < 0) return;
    {
        // The sender may be inside send() on this descriptor: shutdown makes
        // that return, and the descriptor is closed only once it has.
        std::unique_lock<std::mutex> lock(mutex_);
        ::shutdown(fd, SHUT_RDWR);
        queue_.clear();
        queuedBytes_ = 0;
        idle_.wait(lock, [this] { return !sending_; });
    }
    ::close(fd);
    inbound_.clear();
    frameHeight_ = 0;
    viewReset_ = 0;
    stateRadius_ = 0.0f;
    stepMode_ = false;
    pendingStepMs_ = 0;
    // What the program that left had asked for goes with it; the next one starts from the defaults.
    pendingStepRender_ = true;
    stepRender_ = true;
    pendingStepPicksGiven_ = false;
    stepPicksGiven_ = false;
    pendingStepPicks_.clear();
    stepPicks_.clear();
    saveReplay_.reset();
    sendFailed_ = false;
    LOG_WARNING("Agent link: connection closed: ", reason);
}

void AgentLink::enqueue(const std::string& json, const uint8_t* payload, size_t payloadBytes, bool droppable) {
    if (connectionFd_.load() < 0) return;
    Message message;
    message.droppable = droppable;
    message.bytes.resize(4 + json.size() + payloadBytes);
    const auto length = static_cast<uint32_t>(json.size());
    message.bytes[0] = static_cast<uint8_t>(length);
    message.bytes[1] = static_cast<uint8_t>(length >> 8);
    message.bytes[2] = static_cast<uint8_t>(length >> 16);
    message.bytes[3] = static_cast<uint8_t>(length >> 24);
    std::memcpy(message.bytes.data() + 4, json.data(), json.size());
    if (payloadBytes) std::memcpy(message.bytes.data() + 4 + json.size(), payload, payloadBytes);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (droppable && queuedBytes_ + message.bytes.size() > kMaxQueuedBytes) {
            ++framesDropped_;
            return;
        }
        queuedBytes_ += message.bytes.size();
        queue_.push_back(std::move(message));
    }
    wake_.notify_one();
}

void AgentLink::senderLoop() {
    for (;;) {
        Message message;
        int fd = -1;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) return;
            message = std::move(queue_.front());
            queue_.pop_front();
            queuedBytes_ -= message.bytes.size();
            fd = connectionFd_.load();
            sending_ = true;
        }
        size_t sent = 0;
        while (fd >= 0 && sent < message.bytes.size()) {
            const ssize_t wrote = ::send(fd, message.bytes.data() + sent, message.bytes.size() - sent, MSG_NOSIGNAL);
            if (wrote < 0 && errno == EINTR) continue;
            if (wrote <= 0) {
                // The frame loop closes the connection; this thread only reports.
                sendFailed_ = true;
                break;
            }
            sent += static_cast<size_t>(wrote);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sending_ = false;
        }
        idle_.notify_all();
    }
}

void AgentLink::readCommands() {
    const int fd = connectionFd_.load();
    if (fd < 0) return;
    char buffer[4096];
    for (;;) {
        const ssize_t got = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (got > 0) {
            inbound_.append(buffer, static_cast<size_t>(got));
            continue;
        }
        if (got == 0) {
            closeConnection("program disconnected");
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        closeConnection(std::strerror(errno));
        return;
    }
    while (inbound_.size() >= 4) {
        const auto* raw = reinterpret_cast<const uint8_t*>(inbound_.data());
        const uint32_t length = raw[0] | (raw[1] << 8) | (raw[2] << 16) | (static_cast<uint32_t>(raw[3]) << 24);
        if (length > 65536) {
            closeConnection("command longer than 65536 bytes");
            return;
        }
        if (inbound_.size() < 4 + length) break;
        const std::string text = inbound_.substr(4, length);
        inbound_.erase(0, 4 + length);
        try {
            const nlohmann::json command = nlohmann::json::parse(text);
            const std::string type = command.at("type").get<std::string>();
            if (type == "frames") {
                const auto height = command.at("height").get<uint32_t>();
                if (height > 4320) throw std::runtime_error("frame height above 4320");
                frameHeight_ = height;
                LOG_INFO("Agent link: pictures at height ", height);
            } else if (type == "state") {
                const auto radius = command.at("radius").get<float>();
                if (!(radius >= 0.0f && radius <= 500.0f)) throw std::runtime_error("state radius outside 0..500");
                stateRadius_ = radius;
            } else if (type == "view_reset") {
                const auto view = command.at("view").get<int>();
                if (view < 1 || view > 5) throw std::runtime_error("view outside 1..5");
                viewReset_ = view;
                // Optional: the camera's distance and pitch in place of the view's own (a person's camera is not at one preset).
                viewDistance_ = command.contains("distance") ? command.at("distance").get<float>() : std::numeric_limits<float>::quiet_NaN();
                viewPitch_ = command.contains("pitch") ? command.at("pitch").get<float>() : std::numeric_limits<float>::quiet_NaN();
            } else if (type == "save_replay") {
                // Answered with replay_saved once the frame has made the file (Application::serviceAgentLink).
                const auto seconds = command.at("seconds").get<double>();
                if (!(seconds > 0.0)) throw std::runtime_error("save_replay seconds not above 0");
                saveReplay_ = SaveReplay{command.at("path").get<std::string>(), seconds};
            } else if (type == "step_mode") {
                const bool enabled = command.at("enabled").get<bool>();
                if (enabled && !stepMode_) {
                    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    virtualNs_ = std::max(virtualNs_, std::max(tickNs_, nowNs));
                }
                stepMode_ = enabled;
                pendingStepMs_ = 0;
                enqueue(nlohmann::json{{"type", "step_mode_done"}, {"enabled", enabled}, {"tick_ns", virtualNs_}}.dump(), nullptr, 0, false);
            } else if (type == "step") {
                const auto dtMs = command.at("dt_ms").get<uint32_t>();
                if (dtMs < 1 || dtMs > 1000) throw std::runtime_error("step dt_ms outside 1..1000");
                if (!stepMode_) {
                    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    virtualNs_ = std::max(virtualNs_, std::max(tickNs_, nowNs));
                    stepMode_ = true;
                }
                pendingStepRender_ = command.value("render", true);
                pendingStepPicksGiven_ = command.contains("picks");
                pendingStepPicks_.clear();
                if (pendingStepPicksGiven_) {
                    for (const auto& guid : command.at("picks")) pendingStepPicks_.insert(guid.get<std::string>());
                }
                pendingStepMs_ = dtMs;
            } else {
                throw std::runtime_error("unknown command type " + type);
            }
        } catch (const std::exception& error) {
            LOG_ERROR("Agent link: bad command ", text, ": ", error.what());
            closeConnection("bad command");
            return;
        }
    }
}

void AgentLink::beginFrame() {
    ++frame_;
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!stepMode_) {
        tickNs_ = std::max(nowNs, virtualNs_);
    }
    events_.clear();
    if (sendFailed_.load()) closeConnection("send failed");
    if (connectionFd_.load() < 0) {
        const int fd = ::accept4(listenFd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd >= 0) {
            connectionFd_ = fd;
            framesDropped_ = 0;
            LOG_INFO("Agent link: program connected");
            enqueue(nlohmann::json{{"type", "hello"}, {"pid", static_cast<int64_t>(::getpid())}}.dump(), nullptr, 0, false);
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            LOG_ERROR("Agent link: accept failed: ", std::strerror(errno));
        }
    }
    readCommands();
}

uint32_t AgentLink::waitForStepMs() {
    while (stepMode_ && pendingStepMs_ == 0) {
        if (sendFailed_.load()) {
            closeConnection("send failed");
            return 0;
        }
        const int fd = connectionFd_.load();
        if (fd < 0) {
            stepMode_ = false;
            return 0;
        }
        pollfd pfd{fd, POLLIN, 0};
        ::poll(&pfd, 1, 50);
        readCommands();
    }
    if (!stepMode_) {
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        tickNs_ = std::max(nowNs, virtualNs_);
        stepRender_ = true;
        stepPicksGiven_ = false;
        return 0;
    }
    const uint32_t stepMs = pendingStepMs_;
    stepRender_ = pendingStepRender_;
    stepPicksGiven_ = pendingStepPicksGiven_;
    stepPicks_.swap(pendingStepPicks_);
    pendingStepPicksGiven_ = false;
    pendingStepPicks_.clear();
    pendingStepMs_ = 0;
    pendingStepRender_ = true;
    virtualNs_ += static_cast<int64_t>(stepMs) * 1'000'000LL;
    tickNs_ = virtualNs_;
    return stepMs;
}

void AgentLink::noteEvent(const SDL_Event& event) {
    if (connectionFd_.load() < 0) return;
    nlohmann::json entry;
    switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            entry = {{"kind", event.type == SDL_EVENT_KEY_DOWN ? "key_down" : "key_up"},
                     {"scancode", static_cast<int>(event.key.scancode)}, {"repeat", event.key.repeat}};
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            entry = {{"kind", event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? "mouse_down" : "mouse_up"},
                     {"button", static_cast<int>(event.button.button)}, {"x", event.button.x}, {"y", event.button.y}};
            break;
        case SDL_EVENT_MOUSE_MOTION:
            entry = {{"kind", "mouse_motion"}, {"x", event.motion.x}, {"y", event.motion.y},
                     {"xrel", event.motion.xrel}, {"yrel", event.motion.yrel}};
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            entry = {{"kind", "wheel"}, {"y", event.wheel.y}};
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            // Without the keyboard focus the client ignores keys: a program that steers it has to see this.
            entry = {{"kind", event.type == SDL_EVENT_WINDOW_FOCUS_GAINED ? "focus_gained" : "focus_lost"}};
            break;
        default:
            return;
    }
    if (!events_.empty()) events_ += ',';
    events_ += entry.dump();
}

void AgentLink::endFrame(float deltaSeconds, const std::string& state, const std::string& load, const std::string& replay) {
    if (connectionFd_.load() < 0) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() > kMaxQueuedMessages) {
            // Outside the lock below: closeConnection takes it.
            sendFailed_ = true;
        }
    }
    if (sendFailed_.load()) {
        closeConnection("send failed, or the program stopped reading (queue full)");
        return;
    }
    std::string json = nlohmann::json{{"type", "tick"}, {"frame", frame_}, {"tick_ns", tickNs_}, {"dt", deltaSeconds},
                                      {"frames_dropped", framesDropped_.load()}}.dump();
    json.pop_back();
    json += ",\"events\":[" + events_ + "]";
    if (!state.empty()) json += ",\"state\":" + state;
    if (!load.empty()) json += ",\"load\":" + load;
    if (!replay.empty()) json += ",\"replay\":" + replay;
    json += "}";
    enqueue(json, nullptr, 0, false);
}

void AgentLink::submitFrame(int64_t frame, const uint8_t* bgra, uint32_t width, uint32_t height, uint32_t stride) {
    if (connectionFd_.load() < 0 || !bgra) return;
    const size_t bytes = static_cast<size_t>(stride) * height;
    enqueue(nlohmann::json{{"type", "frame"}, {"frame", frame}, {"width", width}, {"height", height},
                           {"stride", stride}, {"bytes", bytes}}.dump(), bgra, bytes, true);
}

#else

AgentLink::AgentLink(const std::string&) {}
AgentLink::~AgentLink() = default;
void AgentLink::beginFrame() {}
uint32_t AgentLink::waitForStepMs() { return 0; }
void AgentLink::noteEvent(const SDL_Event&) {}
void AgentLink::endFrame(float, const std::string&, const std::string&) {}
void AgentLink::submitFrame(int64_t, const uint8_t*, uint32_t, uint32_t, uint32_t) {}
void AgentLink::enqueue(const std::string&, const uint8_t*, size_t, bool) {}
void AgentLink::senderLoop() {}
void AgentLink::closeConnection(const char*) {}
void AgentLink::readCommands() {}

#endif

} // namespace core
} // namespace wowee
