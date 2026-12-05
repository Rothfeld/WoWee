# CMaNGOS workspace performance measurements

These measurements use the external CMaNGOS TBC comparison workspace, its stepped server, policy workers and X11 viewer. Paths beginning with `tools/client-loop/`, `gamewam-wow/`, `wsr-action-learning/`, `worktrees/` and `_experiments/` are relative to that workspace. Client hardware, replay scenes and client-side settings are listed in the [performance guide](performance.md).

## End-to-End RL Rollout Wall-Clock Split (`wsr-action-learning`, `14,721` Episodes / `32,591,445` Ticks)

In closed-loop training rollouts (client + stepped `mangosd` + GPU policy server), client execution is ~`36.5%` of total step time:

| Rollout Phase | Mean `ms/tick` | Share (`%`) | Component |
| --- | ---: | ---: | --- |
| `decide` | `5.166` | `51.3%` | PyTorch policy server inference & action sampling (`wsr_serve` / `look_server.py`) |
| `client_record` | `3.679` | `36.5%` | `wowee` step execution + periodic frame readback + `.wsr` record flush |
| `server_step` | `0.830` | `8.2%` | Stepped `mangosd` world server tick |
| `client_frame` | `0.268` | `2.7%` | Unix domain socket `tick` IPC round-trip |
| `read_records` | `0.125` | `1.2%` | Python `.wsr` incremental record read |
| **Total per worker** | **`10.068`** | **`100.0%`** | **`99.3 ticks/s`** per rollout worker |

## Private X11 Desktop Viewer (`tools/client-loop/viewer.cpp`)

When viewing private Xvfb desktops (`:91`, `:92`, `:330`) interactively on host `DISPLAY=:0` via `tools/client-loop/desktops.py`, `client-viewer` uses remote `XShmGetImage` (`IPC_RMID` guarded), `XDamage` dirty-frame skipping, `XFixesDisplayCursorNotifyMask` + `XQueryPointer`, and SDL3 `"vulkan"` presentation (`"software"` fallback or `WOWEE_VIEWER_SOFTWARE=1`).

Measured at `1280x720` (`_experiments/20261203T192005Z.perf4_client_viewer_xshm/`):

| Viewer Mode | Static Window (`0 fps`) | Active `30 fps` | Active `60 fps` |
| --- | ---: | ---: | ---: |
| `xshm` + `xdamage` + `vulkan` on host `DISPLAY=:0` (GPU Xorg) | `0.40%` CPU | `~2.0%` CPU | `4.1%` CPU (`0.677 ms/frame` present) |
| `xshm` + `xdamage` + `software` (`WOWEE_VIEWER_SOFTWARE=1`) | `0.40%` CPU | `2.00%` CPU | `3.20%` CPU (`1.301 ms/frame` present on `:0`) |
| `xshm` + `xdamage` + `vulkan` targeting a **software Xvfb** display | `0.40%` CPU | `49.20%` CPU | `92.39%` CPU (Vulkan WSI software readback) |

Set `WOWEE_VIEWER_SOFTWARE=1` for the viewer's SDL software renderer.

## Server-Side Performance, Settings, and Scaling (`mangosd` & `mysqld`)

Agent realms run CMaNGOS TBC (`worktrees/mangos-agent`, `gamewam-wow/src/server.py`) with lockstep clock stepping (`MANGOS_STEP_SOCKET`, `src/mangosd/WorldRunnable.cpp`), stepped cooldown advancement (`WorldTimer::msAheadOfWall`), and optional state keyframes (`MANGOS_KEYFRAME_SECONDS`, `Player::SendStateKeyframe` opcodes `0x4F0..0x4F1`).

### Server Step Bimodality, Keyframes, and Episode Reset Latency (`server-30`)

`MapManager::Update` (`src/game/Maps/MapManager.cpp`) gates `Map::Update` behind `MapUpdateInterval` (`100 ms` default, `MIN_MAP_UPDATE_DELAY = 50 ms`), while `World::UpdateSessions` runs on every step:

| Server Operation (`MANGOS_STEP_SOCKET` / Console FIFO) | Mean (`ms`) | p50 (`ms`) | p95 / Max (`ms`) | Notes |
| --- | ---: | ---: | ---: | --- |
| `STEP 50` overall (`Rogueforty` online, stock `mangosd.conf`, `MANGOS_KEYFRAME_SECONDS=15`) | `2.796` | `1.453` | `7.308` (`34.48` max) | `357.6 steps/s` (`17.9x` realtime @ `50 ms`). |
| `STEP 50` session-only even step (`i_timer < 100 ms`) | `~0.05` | `0.047` | `0.08` | Runs `World::UpdateSessions` only. |
| `STEP 50` map-update odd step (`i_timer >= 100 ms`, stock `Autoload.Active=1`) | `~5.5` | `5.472` | `8.4` | Ticks all `3` continents (`0`, `1`, `530`) across `MapUpdate.Threads = 3`. |
| `Player::SendStateKeyframe` step (every `MANGOS_KEYFRAME_SECONDS=15` game s) | `18.5` | `18.483` | `34.482` | Sends spells, action bars, reputations, all `m_clientObjects` create blocks + auras (`0x4F0..0x4F1`). Unset `MANGOS_KEYFRAME_SECONDS` when `.wsr` window slicing is not needed. |
| `debug episode` console FIFO command (`status` / `restore` / `respawn 60` / `place`) | `48.7..52.8` each | `40.6..60.7` | `60.7..81.1` | `~203 ms` total for a 4-command reset in `MODE realtime` (`WORLD_SLEEP_CONST = 50 ms` + `20 ms` FIFO log poll in `server.py`). |

### `mangosd.conf` Single-Setting & Bundle Ablation (`STEP 50`)

Measured in `_experiments/20261203T214530Z.server_perf_and_ablation/server_perf_results.json`:

#### 0-Player World Baseline (`1,000` Steps)

| Case | `mangosd.conf` Overrides | Boot (`s`) | RSS (`MiB`) | Threads | Mean `ms/step` | p50 `ms` | p95 `ms` | `steps/s` | `x RT` @ `50 ms` |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `00_default` | Stock `server/etc/mangosd.conf` (`Autoload.Active=1`, `MapUpdate.Threads=3`) | `4.52` | `1,112.4` | `14` | `2.9021` | `1.0319` | `8.3859` | `344.6` | `17.2x` |
| `01_autoload_active_0` | `Autoload.Active = 0` | `4.12` | **`790.1`** | `14` | **`0.0338`** | `0.0197` | `0.0775` | `29,624.2` | **`1,481.2x`** |
| `02_map_threads_0` | `MapUpdate.Threads = 0` (with `Autoload.Active=1`) | `4.17` | `1,112.4` | `11` | `3.6248` | `1.0374` | `11.8673` | `275.9` | `13.8x` |
| `03_map_interval_50` | `MapUpdateInterval = 50` (with `Autoload.Active=1`) | `4.94` | `1,112.5` | `14` | `3.8943` | `3.9519` | `6.3513` | `256.8` | `12.8x` |
| `04_outdoor_pvp_0` | `OutdoorPvp.{SI,EP,HP,ZM,TF,NA}Enabled = 0` | `4.27` | `1,112.3` | `14` | `2.7922` | `0.8625` | `8.3248` | `358.1` | `17.9x` |
| `05_fast_rl_server_bundle` | `Autoload.Active=0`, `MapUpdate.Threads=0`, `OutdoorPvp.*=0`, `GridCleanUpDelay=15000`, `Instance.UnloadDelay=60000`, `LogSQL=0`, `SaveRespawnTimeImmediately=0` | **`4.02`** | **`790.2`** | **`11`** | **`0.0292`** | `0.0239` | `0.0564` | **`34,251.5`** | **`1,712.6x`** |

#### 1-Player Active in Dense Stranglethorn Vale (`Rogueforty` Online at Kurzen's Compound `(-11310, -485, 36.5)`, `600` Steps)

| Case | RSS (`MiB`) | Threads | Mean `ms/step` | Session-Only `p50 ms` | `Map::Update` `p50 ms` | p95 `ms` | `steps/s` | `x RT` @ `50 ms` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `inworld_stv_default` | `1,144.9` | `14` | `3.4818` | `0.0406` | `6.6760` | `10.1913` | `287.2` | `14.4x` |
| `inworld_stv_autoload0_thr0` | **`821.0`** (`-323.9 MiB`) | **`11`** | **`0.0312`** (`-99.1%`, **`111x` faster**) | `0.0061` | **`0.0359`** | **`0.0721`** | **`32,030.7`** | **`1,601.5x`** |

Why `Autoload.Active = 0` + `MapUpdate.Threads = 0` cuts server step cost by `99.1%`:
- With `Autoload.Active = 1`, `ObjectMgr` pre-activates every `CREATURE_EXTRA_FLAG_ACTIVE` and `GAMEOBJECT_EXTRA_FLAG_ACTIVE` entity across Maps `0`, `1`, and `530`, spending `~3.45 ms/step` and `+324 MiB` RSS ticking distant world bosses and cross-zone patrols on empty continents. (Ships and zeppelins are `GenericTransport` map objects and continue operating regardless of `Autoload.Active`.)
- Once `Autoload.Active = 0` leaves non-player continents empty, `MapUpdate.Threads = 0` runs the single active continent inline on `WorldRunnable`, eliminating `3` worker threads per `mangosd` and the per-`Map::Update` condition-variable barrier (`m_updater.wait()`).
- With `Autoload.Active = 0`, setting `MapUpdateInterval = 50` (so creature AI, melee swings, and spells tick on every `50 ms` RL step instead of every second step) adds only `~0.03 ms/step`.

### Recommended RL / Evaluation Server & MySQL Configurations

`mangosd.conf` overrides (`gamewam-wow/src/server.py` `config('mangosd.conf', ...)`):
```ini
Autoload.Active = 0
MapUpdate.Threads = 0
MapUpdateInterval = 50
GridCleanUpDelay = 15000
Instance.UnloadDelay = 60000
OutdoorPvp.SIEnabled = 0
OutdoorPvp.EPEnabled = 0
OutdoorPvp.HPEnabled = 0
OutdoorPvp.ZMEnabled = 0
OutdoorPvp.TFEnabled = 0
OutdoorPvp.NAEnabled = 0
LogSQL = 0
SaveRespawnTimeImmediately = 0
```
*(Keep `anticheat.conf` `Enable = 0` and `Movement.SpeedHack.Enable = 0` as `server.py` already configures.)*

`mysql.cnf` (`server/etc/mysql.cnf`) for multi-worker realms:
```ini
skip-log-bin
innodb_flush_log_at_trx_commit = 2
innodb_buffer_pool_size = 2G
max_connections = 512
```

### Multi-Server Memory & Connection Scaling

- **Per-worker server RSS**:
  - `realmd`: `10..14 MiB` RSS, `0.0..0.1%` CPU.
  - Stock `mangosd` (`Autoload.Active = 1`, `GridCleanUpDelay = 300000`): starts at `1,145 MiB` RSS (`1` zone) and grows to **`1,480..1,577 MiB` RSS** (`~11.4%` CPU at `~100 steps/s`) across 15-biome episode teleports (`~12.2 GiB` for `8` servers, `~24.5 GiB` for `16` servers).
  - Tuned `mangosd` (`Autoload.Active = 0`, `MapUpdate.Threads = 0`, `GridCleanUpDelay = 15000`): starts at **`821 MiB` RSS** (`11` threads instead of `14`) and unloads prior-episode grids after `15s` of game time instead of `300s`, saving `~325..650 MiB` RAM per server.
- **MySQL connection count (`max_connections`)**:
  - Each `mangosd` opens `8` MySQL connections (`Login`, `World`, `Character`, `Logs` sync + async worker threads) and each `realmd` opens `2` = **`10` connections per worker** (`16` workers + shared realm = `170+` connections, exceeding MySQL's default `max_connections = 151` unless raised to `512`).
- **MySQL binary logs (`skip-log-bin`)**:
  - Leaving `log_bin = ON` + `innodb_flush_log_at_trx_commit = 1` performs two synchronous disk fsyncs per SQL commit and accumulated `4.1 GB` of `binlog.*` files (`67%` of `server/mysql/`). Pass `--skip-log-bin` (or `skip-log-bin` in `mysql.cnf`) and `innodb_flush_log_at_trx_commit = 2`.

## Workspace configuration notes

6. **Do not run `client-viewer` with `"vulkan"` renderer onto an Xvfb destination**:
   On GPU-backed host `DISPLAY=:0`, SDL3 `"vulkan"` presenter costs `0.677 ms/frame` (`4.1%` CPU at 60 Hz). On a headless `Xvfb` destination display, Vulkan WSI falls back to CPU readback (`92.4%` CPU at 60 Hz); set `WOWEE_VIEWER_SOFTWARE=1` if rendering the viewer into Xvfb.
7. **One GPU PyTorch context per rollout worker exhausts `24 GB` cards**:
   Keep neural policy inference in a single shared GPU server process (`look_server.py` / `wsr_serve`) rather than initializing CUDA inside each worker process alongside `N` Vulkan `wowee` clients (`~904 MiB` VRAM each).
8. **`MANGOS_STEP_SOCKET` path length must be under `108` bytes (`sockaddr_un.sun_path`)**:
   `StepSocketServer` (`WorldRunnable.cpp`) silently skips binding if `strlen(MANGOS_STEP_SOCKET) >= 108`. Keep socket paths short (for example `/tmp/mangos_step_<slot>.sock` or `state/server-<id>/step.sock`).
9. **When `Autoload.Active = 0`, distant `CREATURE_EXTRA_FLAG_ACTIVE` patrols outside loaded player grids stay asleep**:
   Any scenario that relies on a long-range patrol walking into the player's `100 yd` visibility grid from an unloaded cell needs `Autoload.Active = 1`; standard camp/grind/dungeon combat inside loaded player grids works identically with `Autoload.Active = 0`.

## Raw Benchmark Artifacts in Workspace

- `_experiments/20261203T170406Z.client_perf_bottlenecks/` (`profile_summary.json`, `steady_shadows_ab.json`, `steady_s2_shadows_ab.json`)
- `_experiments/20261203T192005Z.perf1_m2_cpu_cull_update/` (`bench_results.json`, `parity_results.json`)
- `_experiments/20261203T192005Z.perf2_undrawn_picks_and_nopresent/` (`verify_and_bench.json`, `probe_picks.py`)
- `_experiments/20261203T192005Z.perf3_fix_skip_shadows_hang/` (`README.md`)
- `_experiments/20261203T192005Z.perf4_client_viewer_xshm/` (`bench_results.json`)
- `_experiments/20261203T192005Z.fix_wmo_doodad_and_teleport_streaming/` (`black_temple_pair13_after.json`, `wsr_133221_after.json`)
- `_experiments/20261203T192005Z.settings_ablation_and_max_gamespeed_config/` (`ablation_results.json`, `max_gamespeed_visual_rl/`, `max_gamespeed_sim_eval/`)
- `_experiments/20261203T202456Z.multi_client_gamespeed_scaling/` (`scaling_results.json`, `bench_scaling.py`)
- `_experiments/20261203T214530Z.server_perf_and_ablation/` (`server_perf_results.json`, `bench_server.py`)
- `_experiments/20261202T204227Z.wsr_replay_ab_diff/` (`ab_diff.json`)
