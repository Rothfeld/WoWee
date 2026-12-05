// SessionReplay: what a session's records say when read back, and how a
// replay of a saved window walks them (core/session_replay.hpp).

#include <catch_amalgamated.hpp>

#include "core/session_replay.hpp"
#include "core/session_setup.hpp"

#include <filesystem>
#include <string>
#include <vector>

using wowee::core::SessionReplay;

namespace {

constexpr int64_t kFrameNs = 50'000'000;  // 20 frames a second

std::string tempFile(const char* name) {
    return (std::filesystem::temp_directory_path() / name).string();
}

/// A session of `frames` frames: one server packet per frame whose opcode is
/// the frame's number, a pose every frame the recorder accepts one, the
/// character entered in frame 5.
void play(SessionReplay& session, int frames) {
    session.enableRecording();
    session.beginRecording({.account = "TESTER", .expansion = "tbc", .build = 8606, .realmId = 1});
    for (int i = 0; i < frames; ++i) {
        session.beginFrame(kFrameNs);
        const auto frame = static_cast<uint16_t>(session.frameIndex());
        session.recordServerPacket(frame, {static_cast<uint8_t>(frame & 0xFF), 0xAB});
        session.recordClientPacket(0x00B5, {1, 2, 3});
        if (frame == 5) session.recordEnterWorld(0x1234);
        session.recordPose({.mapId = 1, .x = static_cast<float>(frame), .y = 2.0f, .z = 3.0f, .orientation = 0.5f,
                            .cameraYaw = 90.0f, .cameraPitch = -20.0f, .cameraDistance = 12.0f, .target = 0xF00D});
    }
}

SessionReplay load(const std::string& path) {
    SessionReplay replay;
    replay.openReplay(path);
    return replay;
}

}  // namespace

TEST_CASE("a whole session replays frame by frame", "[session_replay]") {
    const std::string path = tempFile("wowee_test_session_whole.wsr");
    SessionReplay session;
    play(session, 40);
    const auto saved = session.saveWindow(path, 3600.0);  // longer than the session: from the connect
    REQUIRE(saved.firstFrame == 0);
    REQUIRE(saved.lastFrame == 41);  // the header's frame and 40 more

    SessionReplay replay = load(path);
    REQUIRE(replay.replaying());
    REQUIRE(replay.connectInfo().account == "TESTER");
    REQUIRE(replay.connectInfo().build == 8606);
    replay.beginReplay();
    REQUIRE_FALSE(replay.fastForwarding());
    REQUIRE(replay.takeServerPackets().empty());  // nothing between the connect and the first frame's top
    for (uint64_t frame = 2; frame <= 41; ++frame) {
        REQUIRE(replay.beginFrame(1) == kFrameNs);
        REQUIRE(replay.frameIndex() == frame);
        const auto packets = replay.takeServerPackets();
        REQUIRE(packets.size() == 1);
        REQUIRE(packets[0].opcode == frame);
        REQUIRE(packets[0].data == std::vector<uint8_t>{static_cast<uint8_t>(frame & 0xFF), 0xAB});
        REQUIRE(replay.takeServerPackets().empty());  // handed out once
        const auto entered = replay.takeEnterWorld();
        REQUIRE(entered.has_value() == (frame == 5));
        if (entered) REQUIRE(*entered == 0x1234);
        REQUIRE_FALSE(replay.takeWindowPose().has_value());
    }
    REQUIRE(replay.finished());
    REQUIRE(replay.beginFrame(777) == 777);  // past the recording: the live delta
    std::filesystem::remove(path);
}

TEST_CASE("a saved window is reached on merged frames and then played singly", "[session_replay]") {
    const std::string path = tempFile("wowee_test_session_window.wsr");
    SessionReplay session;
    play(session, 200);  // 10 seconds
    const auto saved = session.saveWindow(path, 3.0);
    // Poses are kept four times a second; the window begins at the latest one at least 3 s back.
    REQUIRE(saved.firstFrame > 0);
    REQUIRE(saved.seconds >= 3.0);
    REQUIRE(saved.seconds < 3.3);
    REQUIRE(saved.lastFrame == 201);

    SessionReplay replay = load(path);
    replay.beginReplay();
    REQUIRE(replay.fastForwarding());
    uint16_t lastOpcode = 1;
    int mergedFrames = 0;
    bool enteredAlone = false;
    while (replay.fastForwarding()) {
        const uint64_t before = replay.frameIndex();
        const int64_t delta = replay.beginFrame(1);
        const uint64_t merged = replay.frameIndex() - before;
        REQUIRE(delta == static_cast<int64_t>(merged) * kFrameNs);
        REQUIRE(delta <= 200'000'000);
        const auto packets = replay.takeServerPackets();
        REQUIRE(packets.size() == merged);  // every packet of the merged frames, in order
        for (const auto& packet : packets) {
            REQUIRE(packet.opcode == lastOpcode + 1);
            lastOpcode = packet.opcode;
        }
        if (replay.takeEnterWorld()) {
            // The frame the character is entered in is not merged with the one after it.
            REQUIRE(replay.frameIndex() == 5);
            enteredAlone = true;
        }
        ++mergedFrames;
    }
    REQUIRE(enteredAlone);
    REQUIRE(replay.frameIndex() == saved.firstFrame);
    REQUIRE(mergedFrames < static_cast<int>(saved.firstFrame) / 2);  // merged, not one by one

    const auto pose = replay.takeWindowPose();
    REQUIRE(pose.has_value());
    REQUIRE(pose->x == static_cast<float>(saved.firstFrame));  // the pose recorded in the window's first frame
    REQUIRE(pose->target == 0xF00D);
    REQUIRE(pose->cameraDistance == 12.0f);
    REQUIRE_FALSE(replay.takeWindowPose().has_value());  // once

    // Holding: frames pass on the live delta and nothing recorded is handed out.
    REQUIRE(replay.holding());
    REQUIRE(replay.beginFrame(16) == 16);
    REQUIRE(replay.frameIndex() == saved.firstFrame);
    REQUIRE(replay.takeServerPackets().empty());
    replay.release();

    for (uint64_t frame = saved.firstFrame + 1; frame <= 201; ++frame) {
        REQUIRE(replay.beginFrame(1) == kFrameNs);
        REQUIRE(replay.frameIndex() == frame);
        const auto packets = replay.takeServerPackets();
        REQUIRE(packets.size() == 1);
        REQUIRE(packets[0].opcode == frame);
    }
    REQUIRE(replay.finished());
    std::filesystem::remove(path);
}

TEST_CASE("key and pointer events and held state come back as recorded", "[session_replay]") {
    const std::string path = tempFile("wowee_test_session_events.wsr");
    constexpr SDL_WindowID kWindow = 7;
    SessionReplay session;
    session.enableRecording();
    session.beginRecording({.account = "TESTER", .expansion = "tbc", .build = 8606, .realmId = 1});
    session.beginFrame(kFrameNs);
    SDL_Event key{};
    key.type = SDL_EVENT_KEY_DOWN;
    key.key.windowID = kWindow;
    key.key.scancode = SDL_SCANCODE_W;
    key.key.key = SDLK_W;
    key.key.mod = SDL_KMOD_LSHIFT;
    key.key.down = true;
    session.recordEvent(key, kWindow);
    SDL_Event other = key;
    other.key.windowID = kWindow + 1;  // another window's: not kept
    session.recordEvent(other, kWindow);
    SDL_Event motion{};
    motion.type = SDL_EVENT_MOUSE_MOTION;
    motion.motion.windowID = kWindow;
    motion.motion.x = 321.5f;
    motion.motion.y = 123.25f;
    motion.motion.xrel = -4.0f;
    motion.motion.yrel = 2.0f;
    session.recordEvent(motion, kWindow);
    SDL_Event text{};
    text.type = SDL_EVENT_TEXT_INPUT;
    text.text.windowID = kWindow;
    text.text.text = "/replay 60";
    session.recordEvent(text, kWindow);
    session.saveWindow(path, 3600.0);

    SessionReplay replay = load(path);
    replay.beginReplay();
    replay.beginFrame(1);
    SDL_Event event{};
    constexpr SDL_WindowID kReplayWindow = 3;  // the replaying client's window has its own id
    REQUIRE(replay.nextEvent(&event, kReplayWindow));
    REQUIRE(event.type == SDL_EVENT_KEY_DOWN);
    REQUIRE(event.key.windowID == kReplayWindow);
    REQUIRE(event.key.scancode == SDL_SCANCODE_W);
    REQUIRE(event.key.mod == SDL_KMOD_LSHIFT);
    REQUIRE(event.key.down);
    REQUIRE(replay.nextEvent(&event, kReplayWindow));
    REQUIRE(event.type == SDL_EVENT_MOUSE_MOTION);
    REQUIRE(event.motion.x == 321.5f);
    REQUIRE(event.motion.yrel == 2.0f);
    REQUIRE(replay.nextEvent(&event, kReplayWindow));
    REQUIRE(event.type == SDL_EVENT_TEXT_INPUT);
    REQUIRE(std::string(event.text.text) == "/replay 60");
    REQUIRE_FALSE(replay.nextEvent(&event, kReplayWindow));
    std::filesystem::remove(path);
}

TEST_CASE("a recording cut off inside a record replays up to the last whole record", "[session_replay]") {
    const std::string path = tempFile("wowee_test_session_cut.wsr");
    SessionReplay session;
    play(session, 40);
    session.saveWindow(path, 3600.0);
    // A client that is killed can leave its last record unfinished. The file's last record is the last frame's
    // client packet, ten bytes: cut inside its payload, then inside the five bytes of its head.
    const auto whole = std::filesystem::file_size(path);
    for (const std::uintmax_t cut : {std::uintmax_t{3}, std::uintmax_t{7}}) {
        std::filesystem::resize_file(path, whole - cut);
        SessionReplay replay = load(path);
        replay.beginReplay();
        uint64_t frames = 0;
        uint16_t lastOpcode = 0;
        while (!replay.finished()) {
            replay.beginFrame(1);
            ++frames;
            for (const auto& packet : replay.takeServerPackets()) lastOpcode = packet.opcode;
        }
        REQUIRE(frames == 40);        // every frame's head was whole
        REQUIRE(lastOpcode == 41);    // and so was the last frame's packet
    }
    {
        // A record whose length says more than the file holds (four gigabytes here) ends the recording the same
        // way, and is not allocated first.
        std::FILE* out = std::fopen(path.c_str(), "ab");
        REQUIRE(out);
        const unsigned char damaged[] = {'P', 0xFF, 0xFF, 0xFF, 0xFF, 0x34, 0x12};
        std::fwrite(damaged, 1, sizeof(damaged), out);
        std::fclose(out);
        SessionReplay replay = load(path);
        replay.beginReplay();
        uint64_t frames = 0;
        while (!replay.finished()) {
            replay.beginFrame(1);
            ++frames;
        }
        REQUIRE(frames == 40);
    }
    std::filesystem::remove(path);
}

TEST_CASE("saving is refused when no session is recorded, and a broken file is refused", "[session_replay]") {
    SessionReplay idle;
    REQUIRE_THROWS_AS(idle.saveWindow(tempFile("wowee_test_session_none.wsr"), 10.0), std::runtime_error);

    const std::string path = tempFile("wowee_test_session_broken.wsr");
    {
        std::FILE* out = std::fopen(path.c_str(), "wb");
        REQUIRE(out);
        const unsigned char frameWithoutHeader[] = {'F', 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        std::fwrite(frameWithoutHeader, 1, sizeof(frameWithoutHeader), out);
        std::fclose(out);
    }
    SessionReplay replay;
    REQUIRE_THROWS_AS(replay.openReplay(path), std::runtime_error);
    REQUIRE_FALSE(replay.replaying());
    {
        // A record that belongs to a frame, with no header and so no frame before it.
        std::FILE* out = std::fopen(path.c_str(), "wb");
        REQUIRE(out);
        const unsigned char packetWithoutHeader[] = {'P', 3, 0, 0, 0, 0x34, 0x12, 0xAB};
        std::fwrite(packetWithoutHeader, 1, sizeof(packetWithoutHeader), out);
        std::fclose(out);
    }
    SessionReplay second;
    REQUIRE_THROWS_AS(second.openReplay(path), std::runtime_error);
    REQUIRE_THROWS_AS(second.openReplay(tempFile("wowee_test_session_missing.wsr")), std::runtime_error);
    std::filesystem::remove(path);
}

TEST_CASE("a session is kept only when recording was turned on", "[session_replay]") {
    SessionReplay off;
    REQUIRE_FALSE(off.recordingEnabled());
    off.beginRecording({.account = "TESTER", .expansion = "tbc", .build = 8606, .realmId = 1});
    REQUIRE_FALSE(off.recording());
    REQUIRE_THROWS_AS(off.saveWindow(tempFile("wowee_test_session_off.wsr"), 10.0), std::runtime_error);

    SessionReplay on;
    on.enableRecording();
    REQUIRE(on.recordingEnabled());
    REQUIRE_FALSE(on.recording());
    on.beginRecording({.account = "TESTER", .expansion = "tbc", .build = 8606, .realmId = 1});
    REQUIRE(on.recording());
}

TEST_CASE("a window replay from a keyframe enters as the character chosen last before it", "[session_replay]") {
    const std::string path = tempFile("wowee_test_session_keyframe_characters.wsr");
    SessionReplay session;
    session.enableRecording();
    session.beginRecording({.account = "TESTER", .expansion = "tbc", .build = 8606, .realmId = 1});
    for (int i = 0; i < 200; ++i) {
        session.beginFrame(kFrameNs);
        const auto frame = static_cast<uint16_t>(session.frameIndex());
        if (frame == 5) session.recordEnterWorld(0x1);
        if (frame == 40) session.recordEnterWorld(0x6);   // logged out, back as another character
        if (frame == 100) {
            session.recordServerPacket(wowee::core::kKeyframeBeginOpcode, {});
            session.recordServerPacket(9100, {1});
            session.recordServerPacket(wowee::core::kKeyframeEndOpcode, {});
        }
        session.recordServerPacket(frame, {});
        session.recordPose({.mapId = 0, .x = static_cast<float>(frame)});
    }
    session.saveWindow(path, 50.0 * static_cast<double>(kFrameNs) * 1e-9);
    session.close();

    SessionReplay replay;
    replay.openReplay(path);
    replay.beginReplay();
    std::vector<uint64_t> entered;
    while (!replay.finished()) {
        replay.beginFrame(kFrameNs);
        if (const auto guid = replay.takeEnterWorld()) entered.push_back(*guid);
        replay.takeServerPackets();
        if (replay.takeWindowPose()) replay.release();
    }
    REQUIRE(entered == std::vector<uint64_t>{0x6});
    std::filesystem::remove(path);
}

TEST_CASE("a window replay starts from the last state keyframe before it", "[session_replay]") {
    const std::string path = tempFile("wowee_test_session_keyframe.wsr");
    const std::string whole = tempFile("wowee_test_session_keyframe_whole.wsr");
    SessionReplay session;
    session.enableRecording();
    session.beginRecording({.account = "TESTER", .expansion = "tbc", .build = 8606, .realmId = 1});
    for (int i = 0; i < 200; ++i) {
        session.beginFrame(kFrameNs);
        const auto frame = static_cast<uint16_t>(session.frameIndex());
        if (frame == 5) session.recordEnterWorld(0x1234);
        if (frame == 60 || frame == 100) {
            // The server's keyframe: markers around what a login at this moment would be sent.
            session.recordServerPacket(wowee::core::kKeyframeBeginOpcode, {});
            session.recordServerPacket(static_cast<uint16_t>(9000 + frame), {1});
            session.recordServerPacket(static_cast<uint16_t>(9500 + frame), {2});
            session.recordServerPacket(wowee::core::kKeyframeEndOpcode, {});
        }
        session.recordServerPacket(frame, {});
        session.recordPose({.mapId = 1, .x = static_cast<float>(frame), .y = 0.0f, .z = 0.0f, .orientation = 0.0f,
                            .cameraYaw = 0.0f, .cameraPitch = 0.0f, .cameraDistance = 10.0f, .target = 0});
    }
    // The window begins near the session's frame 141. The file holds frames up to the entry (5) and from the
    // keyframe's (100) on: 94 frames fewer, and the window's first frame is numbered accordingly.
    const auto saved = session.saveWindow(path, 3.0);
    REQUIRE(saved.fromKeyframe);
    REQUIRE(saved.firstFrame > 40);
    REQUIRE(saved.firstFrame < 50);
    REQUIRE(saved.lastFrame == 201 - 94);
    REQUIRE(saved.leadSeconds > 0.0);
    const auto all = session.saveWindow(whole, 3600.0);
    REQUIRE_FALSE(all.fromKeyframe);
    REQUIRE(all.lastFrame == 201);
    REQUIRE(std::filesystem::file_size(path) < std::filesystem::file_size(whole) * 6 / 10);

    SECTION("with a window: connect and character choice, then the keyframe, then the stream after it") {
        SessionReplay replay = load(path);
        replay.beginReplay();
        std::vector<uint16_t> opcodes;
        std::vector<uint64_t> frames;
        while (replay.fastForwarding()) {
            replay.beginFrame(1);
            frames.push_back(replay.frameIndex());
            for (const auto& packet : replay.takeServerPackets()) opcodes.push_back(packet.opcode);
        }
        // Frames 2..5 (up to the character's entry), then straight to frame 100.
        REQUIRE(opcodes.size() > 6);
        REQUIRE(std::vector<uint16_t>(opcodes.begin(), opcodes.begin() + 7) == std::vector<uint16_t>{2, 3, 4, 5, 9100, 9600, 100});
        for (const uint16_t opcode : opcodes) {
            REQUIRE(opcode != wowee::core::kKeyframeBeginOpcode);
            REQUIRE(opcode != wowee::core::kKeyframeEndOpcode);
            REQUIRE(opcode != 9060);  // the earlier keyframe is left out like everything before the chosen one
            REQUIRE((opcode <= 5 || opcode >= 100));
        }
        REQUIRE(replay.frameIndex() == saved.firstFrame);
        REQUIRE(replay.takeWindowPose().has_value());
    }

    SECTION("without a window: every keyframe is left out, as the playing client left it out") {
        SessionReplay replay = load(whole);
        replay.beginReplay();
        for (uint64_t frame = 2; frame <= 201; ++frame) {
            replay.beginFrame(1);
            const auto packets = replay.takeServerPackets();
            REQUIRE(packets.size() == 1);
            REQUIRE(packets[0].opcode == frame);
        }
    }
    std::filesystem::remove(path);
    std::filesystem::remove(whole);
}

TEST_CASE("a replay counts what it would send against what the session sent", "[session_replay]") {
    const std::string path = tempFile("wowee_test_session_sent_check.wsr");
    SessionReplay session;
    session.enableRecording();
    session.beginRecording({.account = "TESTER", .expansion = "tbc", .build = 8606, .realmId = 1, .setup = R"({"window":[1280,720]})"});
    for (int i = 0; i < 200; ++i) {
        session.beginFrame(kFrameNs);
        const auto frame = session.frameIndex();
        if (frame == 10) session.recordClientPacket(0x13D, {1, 2, 3});   // the replay sends the same, a frame later
        if (frame == 20) session.recordClientPacket(0x0B5, {7, 7});      // the replay sends it with other bytes
        if (frame == 30) session.recordClientPacket(0x12E, {4});         // the replay does not send it
        session.recordPose({.mapId = 0});
    }
    session.saveWindow(path, 1e9);   // longer than the session: all of it
    session.close();

    SessionReplay replay;
    replay.openReplay(path);
    REQUIRE(replay.connectInfo().setup == R"({"window":[1280,720]})");
    replay.beginReplay();
    while (!replay.finished()) {
        replay.beginFrame(kFrameNs);
        const auto frame = replay.frameIndex();
        if (frame == 11) replay.checkClientPacket(0x13D, {1, 2, 3});
        if (frame == 20) replay.checkClientPacket(0x0B5, {7, 8});
        if (frame == 50) replay.checkClientPacket(0x141, {});            // the session did not send it
    }
    REQUIRE(replay.clientPacketCheck() ==
            R"({"0x12e":{"changed":0,"extra":0,"missing":1,"same":0},"0x13d":{"changed":0,"extra":0,"missing":0,"same":1},)"
            R"("0x141":{"changed":0,"extra":1,"missing":0,"same":0},"0xb5":{"changed":1,"extra":0,"missing":0,"same":0}})");
    std::filesystem::remove(path);
}

TEST_CASE("sessionSetupDifferences ignores last_world.cfg on either side while reporting real config diffs",
          "[session_replay]") {
    using wowee::core::isIgnoredSessionSetupConfigFile;
    using wowee::core::sessionSetupDifferences;

    REQUIRE(isIgnoredSessionSetupConfigFile("login.cfg"));
    REQUIRE(isIgnoredSessionSetupConfigFile("lua_errors.txt"));
    REQUIRE(isIgnoredSessionSetupConfigFile("last_world.cfg"));
    REQUIRE_FALSE(isIgnoredSessionSetupConfigFile("settings.cfg"));
    REQUIRE_FALSE(isIgnoredSessionSetupConfigFile("accounts/TEST/cvars.cfg"));

    const auto makeSetup = [](const nlohmann::json& config) {
        return nlohmann::json{
            {"client", "test-1.0"},
            {"window", {1280, 720}},
            {"addons", nlohmann::json::array()},
            {"config", config},
        }.dump();
    };

    const std::string base = makeSetup({{"settings.cfg", "shadows=0\n"}});
    const std::string withLastWorldA = makeSetup({
        {"settings.cfg", "shadows=0\n"},
        {"last_world.cfg", "map=Azeroth\ntile_x=33\ntile_y=53\n"},
    });
    const std::string withLastWorldB = makeSetup({
        {"settings.cfg", "shadows=0\n"},
        {"last_world.cfg", "map=Kalimdor\ntile_x=20\ntile_y=40\n"},
    });

    REQUIRE(sessionSetupDifferences(withLastWorldA, base).empty());
    REQUIRE(sessionSetupDifferences(base, withLastWorldA).empty());
    REQUIRE(sessionSetupDifferences(withLastWorldA, withLastWorldB).empty());

    const std::string changedSettings = makeSetup({
        {"settings.cfg", "shadows=1\n"},
        {"last_world.cfg", "map=Kalimdor\n"},
    });
    const auto changed = sessionSetupDifferences(base, changedSettings);
    REQUIRE(changed.size() == 1);
    REQUIRE(changed[0] == "configuration file settings.cfg: differs from the recording client's");

    const std::string extraConfig = makeSetup({
        {"settings.cfg", "shadows=0\n"},
        {"bindings.cfg", "W=MOVEFORWARD\n"},
        {"last_world.cfg", "map=Azeroth\n"},
    });
    const auto extra = sessionSetupDifferences(base, extraConfig);
    REQUIRE(extra.size() == 1);
    REQUIRE(extra[0] == "configuration file bindings.cfg: this client has it, the recording client did not");

    const auto missing = sessionSetupDifferences(extraConfig, base);
    REQUIRE(missing.size() == 1);
    REQUIRE(missing[0] == "configuration file bindings.cfg: the recording client had it, this client does not");
}
