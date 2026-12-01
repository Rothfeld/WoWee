# Session record and replay

```sh
WOWEE_SESSION_REPLAY=~/.wowee/replays/WoWee_20261128_085239.wsr ./build/bin/wowee
```

plays back, with no realm and no world server, a session saved while playing
with `/replay 60` (the last minute) or Ctrl-PrintScreen (the last five).

`core::SessionReplay` (`include/core/session_replay.hpp`,
`src/core/session_replay.cpp`) keeps a play session as the streams that reach
the client from outside, and runs the client from them again. The feature and
its first tests come from the gamewam agent-link work
(`_experiments/20261127T100000Z.session_replay/` in the workspace).

## What is kept

Recording is off by default: a client started without `WOWEE_SESSION_KEEP=1`
or `WOWEE_SESSION_RECORD` keeps nothing, and Save Replay and `/replay` answer
that recording is off. With recording on, from the moment the client connects
to a world server, in memory:

| record | when | content |
|---|---|---|
| header | the world connect | account name, expansion, build, realm id |
| frame | top of each tick | the tick's delta time in nanoseconds |
| input event | as the tick takes it from SDL | key, pointer motion, button, wheel, text, focus and pointer enter/leave of the main window |
| held input | after the tick's events | modifiers, pointer position and buttons, scancodes held |
| server packet | the tick it is handed to `GameHandler` | opcode and payload, decrypted |
| client packet | when sent | opcode and payload (for comparison; a replay sends nothing) |
| character | the tick it is chosen on the character screen | guid |
| pose | four times a second in the world | map, position, facing, camera yaw, pitch and distance, target |

The session key and the password are not kept. The account name, the
character and everything the server sent (chat included) are: treat a `.wsr`
file like a packet capture.

A new world connect starts a new session and drops the one before. The
records are kept up to 512 MB; past that the session is no longer kept and
saving is refused until the next connect (a warning says so once).

## Saving while playing

- key binding "Save Replay of the Last Minutes" (`WOWEESAVEREPLAY`,
  Ctrl-PrintScreen by default, listed in the key binding panel): the last
  300 seconds;
- `/replay [seconds]`: that many seconds back from now, 300 without a number.

What a saved file holds: the connect and character choice, then the session from the last state keyframe before the
window on (a server that sends keyframes: CMaNGOS agent realm with `MANGOS_KEYFRAME_SECONDS`). The chat line names how
far before the window the file begins. With no keyframe before the window (a server that sends none) the whole
session is written, the window marked in it, and the chat line says "Whole session saved".

Both need recording on (`WOWEE_SESSION_KEEP=1` or `WOWEE_SESSION_RECORD`). Both write `~/.wowee/replays/WoWee_YYYYMMDD_HHMMSS.wsr` and say so in the
chat frame. The client plays on.

A saved file is the whole session so far plus a mark: the frame the window
begins at, which is the latest recorded pose at least that many seconds
back. A session shorter than the window is saved whole, with no mark.

## Switches

| variable | effect |
|---|---|
| `WOWEE_SESSION_KEEP=1` | keep the session in memory from the world connect on, so that Save Replay and `/replay` can write a file |
| `WOWEE_SESSION_REPLAY=/path/session.wsr` | replay the file; the main loop ends with the recording |
| `WOWEE_SESSION_RECORD=/path/session.wsr` | keep the session and write every record to this file as it is made, flushed once per tick: a client that is killed leaves a recording |
| `WOWEE_SESSION_TRACE=/path/trace.txt` | one line per tick in the world: frame number, position, facing, health, target guid, entity count. Written while playing and while replaying (from the window on), with the same frame numbers, so two traces show where a replay leaves its recording |

Setting both `WOWEE_SESSION_RECORD` and `WOWEE_SESSION_REPLAY` ends the
client with a message. A file that cannot be read, has another version, or
does not begin with a header does the same. A recording cut off inside a
record (the client was killed) replays up to the last whole record.

## Watching a replay

    python tools/client-loop/replay_view.py ~/.wowee/replays/WoWee_20261128_162130.wsr

starts a replaying client on its own desktop (`:331`) with `WOWEE_REPLAY_VIEWER=1` and a viewer window for it on the
host display. With `WOWEE_REPLAY_VIEWER=1` the replaying client draws a bar at the top (position and length, speed,
a red mark at every kill, the keys and buttons the recorded player holds), takes these keys from the live keyboard,
and stays open when the recording has ended:

| key | does |
|---|---|
| Space | pause, play on |
| Up / Down | twice / half the speed (0.25 to 16) |
| Right | run on by 30 s (with Shift: 5 min) |
| PageDown | run on to ten seconds before the next kill (`SMSG_PARTYKILLLOG`) |

Running on works as the part before a saved window does: merged, unpaced, undrawn frames, then the recorded pose,
then a wait for the world to load. On the character screen (a recording with a logout and a second character) the
frames are run one by one, and the replay stands while a world loads. There is no way back in a replay: start it
again. Checked with `_experiments/20261128T180000Z.replay_viewer/viewer_test.py` (workspace): pause passes no
recorded frame, speed 4 passes about four times the frames, PageDown across a character change reaches the kill.

## How a replay runs

`Application::run` makes the world connect itself at the top of its first
tick, with the recorded account, build and realm id and nothing behind the
socket; the login and realm screens are not shown. From there:

- `WorldSocket::connect` opens nothing, `WorldSocket::update` hands the game
  handler the packets recorded for the tick, `WorldSocket::send` drops what
  the client sends;
- the tick's delta time is the recorded one;
- the recorded input events stand in for SDL's queue. Of the live queue only
  a request to close the window gets through;
- `core::inputstate::keyboard`, `mouse` and `mods` return the recorded held
  state. Client code asks these instead of `SDL_GetKeyboardState`,
  `SDL_GetMouseState` and `SDL_GetModState`; new code that asks SDL directly
  sees the live devices during a replay;
- the character screen enters the recorded character in the recorded tick;
- each tick is paced to its recorded length, so what the client times by the
  wall clock (asynchronous loading, sound) runs about as it did.

A file with a window mark runs the part before the window merged and
unpaced: recorded ticks are joined up to 200 ms per tick, and these ticks do
not draw (`core::DrawSchedule::request(false)`, [draw-schedule.md](draw-schedule.md)).
Input merged that coarsely does not walk the same path, so at the window's
first frame the player, the camera and the target are put where the pose
recorded there says. The replay then waits until no world load, terrain tile
or creature spawn is pending for 30 ticks in a row, and plays the window
tick by tick at the recorded pace.

A replay works with `WOWEE_DRAW_EVERY` as playing does: ticks that do not
draw run input, update and interface the same.

## What a replay does again, and what it does not reproduce

Everything the client does locally in answer to input happens again: a
recorded screenshot key writes a new screenshot, a recorded `/replay` answers
"Could not save a replay" (nothing is recorded during a replay), settings and
interface variables are written as they were during the session. Use a
separate `WOWEE_CONFIG_ROOT` to keep a replay from touching the playing
configuration.

Not reproduced:

- what the client decides from the wall clock or thread timing: the tick an
  asynchronously loaded terrain tile or model appears in, the phase of
  creature animations, particle randomness, chat lines that carry the time of
  day or a file name with a time stamp;
- at the start of a window, what only the client knew and no packet carries.
  The merged part before the window runs the recorded input too, so a panel
  opened by a key before the window is open in it (seen with the character
  panel), but only the player's position, facing, camera orbit and target
  are set from the recording. Where a creature stood along a path the merged
  part ran through, and where the camera stands relative to the character
  (see "Checked"), can differ;
- a different client: another interface scale, window size, key binding file
  or addon set makes the recorded pointer positions and keys mean something
  else. The recording holds no settings;
- three places still ask SDL about the live devices during a replay:
  ImGui's SDL backend takes the pointer position from the desktop when the
  pointer is outside the window, `GameScreen`'s cursor code asks
  `SDL_GetMouseFocus`, and `CameraController` asks SDL for the relative-mode
  state. Leave the pointer of the replaying desktop alone.

## Does a replay follow the session?

A replay feeds the recorded input to a client. What that input does depends on the client it is fed to: a click
carries window pixels, lands on whatever window is under it, and Escape closes the topmost one. A replaying client
with another window size, without an addon the session had, or with other bindings leaves the session's course
without any error: a click that pressed an addon's button in the session deselects the target in the replay, the
Escape that closed the addon's window opens the game menu, and a later click can land on Exit Game.

Two things say whether that happened.

**Setup.** At the world connect the recorder writes the client's setup into the header (`setup`,
`Application::sessionSetup`, `src/core/session_setup.cpp`): client version, window size, the addons that load with
the client (name, number of files, a hash over their names and contents) and the contents of the configuration
files under the config root (bindings, cvars, interface state, settings, macros, saved variables; not `logs/`,
`lua_errors.txt`, `login.cfg`). A replaying client compares it with its own at the replayed connect and logs

    Session replay: setup differs: addon 'MangAdmin': the recording client had it, this client does not
    Session replay: setup compared with the recording's, 1 differences

A recording from a client before this has no setup; the replay logs that it cannot tell. Whoever starts a replay
can read the header (first record: `H`, u32 length, JSON) and give the client that configuration and window;
`gamewam-wow/src/replay_export.py` does.

**Sent packets.** The recording holds every packet the session's client sent. A replaying client sends nothing,
and compares what it would send with those (`SessionReplay::checkClientPacket`), from the window's first frame
on, per wire opcode:

    same     sent here and in the session within 2 s of recorded time, with the same bytes
    changed  the same opcode on both sides, other bytes
    missing  sent in the session, not here
    extra    sent here, not in the session

Per opcode, the first 12 packets without a partner are logged as they are found (`Session replay check: at 20.7 s this replay
would send opcode 0x13d (8 bytes), the session did not`), and the counts at the replay's end:

    Session replay check, sent packets by opcode: {"0x13d":{"changed":0,"extra":2,"missing":0,"same":48}, ...}

This works for recordings without a setup too. Which opcodes count is for the reader to decide. Seen on five
sessions of a rogue killing and looting creatures (34 min, replayed with the session's addons):

- `changed` in every replay: movement packets, speed change acks, `CMSG_TIME_SYNC_RESP`, `CMSG_CAST_SPELL` (they
  carry the client's clock or a cast counter).
- `extra` selections and casts: none. A replay without the session's addon had them (the click that fell
  through to the world).
- `missing` `CMSG_SET_SELECTION` / `CMSG_LOOT`: 0 of 6 loots in one session, 7 of 16 in another. A right click on
  a creature that is still falling dead is tested against its drawn triangles, and the replay's pose of the
  falling body is not the session's. The loot window opens all the same (the server's answer is in the
  recording). Open: why the pose differs.
- `missing` `CMSG_GET_CHANNEL_MEMBER_COUNT`, `extra` `CMSG_ITEM_QUERY_SINGLE`: interface timers and caches.

## Cost while playing

The records are appended to one byte vector on the main thread; there is no
file access unless `WOWEE_SESSION_RECORD` is set. Each tick costs 34 bytes
(its delta and the held input with nothing held), so the size follows the
frame rate: 2.2 KB per second of play at 30 ticks a second and 5.1 KB at 107
in the sessions below (8 and 18 MB per hour), of which the server's packets
were 0.9 to 1.1 KB per second in quiet starting zones. A busy city sends
more. The measured frame cost is in "Checked".

## Tests

`tests/test_session_replay.cpp`: a session read back frame by frame, merged
frames before a window and single ones after, the pose and the hold at the
window's first frame, events and held state, refused files.

```sh
./build/bin/test_session_replay
```

## Checked

`_experiments/20261128T084525Z.session_replay_integration/` in the workspace,
on the base of this commit, with a private client driven by real X input
(XTEST) on its own display. One scripted session of 205 s: movement and
turning by keys, a jump, mouse look by right-drag, the wheel, Tab targeting,
a fight with a kobold, a death to guards, the character, bag, spellbook,
quest log and map panels with hovers and a click, typed chat, four saves of a
window while playing (`/replay` three times, Ctrl-PrintScreen once), two
cross-map teleports, twelve presses of the screenshot key. Recorded at a cap
of 30 ticks a second (5736 ticks, 443 KB) and again uncapped (21957 ticks of
4.2 to 14.7 ms, 1040 KB; this take without the death).

Traces (`WOWEE_SESSION_TRACE`) of recording and replay, tick by tick:

| replay | ticks compared | position, facing | health, target, entity count |
|---|---|---|---|
| whole session, 30 a second | 5720 | equal in all | equal in all |
| the same with `WOWEE_DRAW_EVERY=4` | 5720 | equal in all | equal in all |
| window of 25 s (starts and ends on the first map) | 718 | equal in all | equal in all |
| window of 20 s (after a cross-map teleport, in the fight) | 583 | equal in all | equal in all |
| window of 6 s | 188 | equal in all | equal in all |
| Ctrl-PrintScreen (session shorter than 300 s: whole) | 4701 | equal in all | equal in all |
| whole session, uncapped | 21867 | equal in all | equal in all |
| uncapped, window of 25 s | 2417 | equal in all | equal in all |
| uncapped, window of 20 s | 2636 | equal in all | equal in all |

The trace holds the player only (position to a thousandth of a yard, facing,
health, target, number of entities); it does not show other units or the
interface. The replaying client had no TCP socket open.

The part before a window: 142 s of play took 24 s, client start and two
world loads included.

Pictures: the replay presses the recorded screenshot key in the same ticks.
Over the twelve screenshots of a whole-session replay the mean absolute
difference per 8-bit channel is 0.00 to 1.38, and 0 to 2.2 % of the pixels
are more than 24 apart: chat lines that name a file or a time, the "Could
not save a replay" answer, and the animation phase of creatures. With one
tick in four drawn a screenshot is the last drawn frame, up to three ticks
old.

In a window replay, a screenshot 5 (capped) and 19 (uncapped) ticks after
the window's start differs from the recording's in 1.8 and 2.2 % of the
pixels (a guard stands elsewhere along its path). A screenshot 5 s into the
window that starts after the fights and mouse look differs in 30 % in both
recordings: the character stands about a yard beside the centre of the
picture, while its position and facing are equal in the trace. The cause is
not established.

Playing with none of the switches set, against the commit before this one,
runs alternated, the client standing in the world at a cap of 30 ticks a
second (stage report "frame budget over 10s"):

| stage, ms per tick (mean of 70 ten-second reports, five runs each) | before | with the recorder |
|---|---|---|
| `loop/events and input` (events and held input are recorded here) | 0.0470 | 0.0508 |
| `gameHandler->update` (packets are recorded here) | 0.0895 | 0.0922 |
| `loop/update` | 5.11 | 5.25 |
| `loop/render` | 6.33 | 6.65 |
| events and input + update + render + after render | 11.49 | 11.95 |

The 0.004 ms in events and input showed in each of the five pairs of runs.
The sum differs by 0.47 ms between the means; the runs of one build differ
among themselves by more (10.93 to 11.93 before, 11.03 to 13.06 with), on a
machine with a load average of 7 to 14 from other work, so a difference in
update and render is neither shown nor excluded by these runs. Resident
memory after 170 s in the world was 1.98 to 1.99 GB with either build.
