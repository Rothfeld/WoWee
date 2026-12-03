# Performance, Settings, and Multi-Client Scaling

```sh
SDL_AUDIODRIVER=dummy WOWEE_SKIP_SHADOWS=1 WOWEE_NO_PRESENT=1 WOWEE_DRAW_EVERY=4 WOWEE_FRAME_PROFILE=1 ./build/bin/wowee
```

Runs the client without audio device output, shadow pass, or window swapchain blit, drawing every fourth tick in the world and logging a per-stage CPU/GPU frame budget report every 10 seconds.

For Tracy zone names and `WOWEE_FRAME_PROFILE=1` field definitions, see [perf_baseline.md](perf_baseline.md). For what runs on undrawn ticks, see [draw-schedule.md](draw-schedule.md). For `.wsr` setup matching rules, see [session-replay.md](session-replay.md).

---

## 1. Frame Time & Subsystem Breakdown

All measurements below were recorded on **AMD Ryzen 9 9950X3D** (`16` physical cores / `32` threads, `89 GiB` RAM) + **NVIDIA RTX PRO 6000 Blackwell Workstation Edition** (`96 GB` VRAM) using TBC 2.4.3 data in two dense outdoor scenes:
- **Scene 1 (STV)**: Stranglethorn Vale, Kurzen's Compound (`WoWee_20261128_220938.wsr`, `15,882` M2 instances at default clutter, `12,703` at `gamewam` clutter, `11,754` at `clutter=0`).
- **Scene 2 (S2)**: Outdoor zone replay (`WoWee_20261130_182550.wsr`, `17,501` M2 instances at default clutter, `11,937` at `clutter=0`).

### 1.1 GPU vs CPU Split (`1280x720`, All Settings Default, Drawn Every Tick)

GPU execution is **`0.122..0.148 ms/frame`** (`~1.1%` of frame wall time). Client frame rate is CPU-bound:

| GPU Pass (Vulkan Timestamp Queries) | Scene 1 (STV) `ms/frame` | Scene 2 `ms/frame` |
| --- | ---: | ---: |
| Shadow depth pass (`renderShadowPass`) | `0.033` | `0.034` |
| Scene + post-process (`PostProcess::execute`) | `0.058` | `0.071` |
| Interface (`ImGui` + `WidgetRenderer`) | `0.032` | `0.038` |
| **Total GPU time** | **`0.122`** | **`0.143`** |

### 1.2 Per-Stage CPU Timings

| CPU Stage (`WOWEE_FRAME_PROFILE=1`) | Source Path | Drawn Tick (`ms`) | Undrawn Tick (`ms`) | Notes |
| --- | --- | ---: | ---: | --- |
| `renderWorld` (parallel world workers) | `src/rendering/renderer.cpp` | `0.484` (`clutter` on) / `0.230` (`Profile A`) | skipped (`passWorldUndrawn`) | Waits on slowest worker (`M2`, `terrain`, `WMO`). |
| `m2 worker` total (`12,703` M2s in STV) | `src/rendering/m2_renderer_render.cpp` | `0.442..0.747` | skipped | `m2 cull`: `0.022..0.031 ms` (`48 B` `cullEntries_`); `m2 draws`: `0.341..0.645 ms`; `m2 ribbons`: `0.0017..0.0022 ms` (`ribbonInstanceIndices_`). |
| `terrain` / `WMO` world workers | `src/rendering/terrain_renderer.cpp`, `wmo_renderer.cpp` | `0.31..0.39` / `0.30..0.31` | skipped | Run in parallel with `m2 worker`. |
| `renderer->update` (`doodad wait` + `characters` + `terrain`) | `src/rendering/renderer.cpp` | `0.683` (`0.388` `doodad wait`) | `0.518` (`0.323` `doodad wait`) | Uses `gameObjectInstanceIndices_` & `clockedInstanceIndices_`; decorative doodad bones defer on undrawn ticks into `prepareRender()`. `characterRenderer->update`: `0.39 ms`; `terrain`: `0.26 ms`. |
| `addonWidgets` (`WidgetRenderer::layout`) | `src/ui/widget_renderer.cpp` | `0.30..1.22` | `0.30..0.93` | Walks full widget tree every tick (`21,962` widgets with `MangAdmin=1`, `20,193` with `MangAdmin=0`; `401..508` visible). `anchor walk`: `0.20..0.78 ms`; `draw order`: `0.11 ms`. |
| `addons->update` (Lua `OnUpdate`) | `src/addons/addon_manager.cpp` | `0.77..0.78` | `0.53..0.77` | `~31.5` `OnUpdate` scripts/tick (`0.37 ms` total: `UIParent 0.107 ms`, `TimeManagerClockButton 0.040 ms`, `WorldFrame 0.032 ms`, `__WoweeHudPanels 0.024 ms`). |
| `uiManager->render` + `frameXml->draw` | `src/ui/ui_manager.cpp`, `widget_renderer.cpp` | `0.54` + `0.35` | `0.51` + `0.35` | Runs on undrawn ticks too so tooltips, chat link rects, nameplate hit-boxes, and hover state match drawn runs. |
| `creature render sync` | `src/core/application.cpp` | `0.51..0.62` | `0.51..0.56` | Syncs game entity state to renderer instances. |
| `beginFrame` / `unit shadows` / `events & input` | `src/rendering/renderer.cpp`, `application.cpp` | `0.40..0.53` / `0.02` / `0.44` | `passFrameUndrawn` / `0.00` / `0.44` | `passFrameUndrawn` settles submitted GPU frames and updates WMO room visibility (`WMORenderer::roomHides`). |
| `endFrame/present` (`WOWEE_NO_PRESENT=0`, Xvfb `1280x720`) | `src/rendering/vk_context.cpp` | `0.508..1.84` | skipped | `presentThroughSharedMemory`: `vkCmdCopyImageToBuffer` + fence wait + `3.68 MB` `memcpy` + `XShmPutImage`. |
| `endFrame/present` (`WOWEE_NO_PRESENT=1`, Xvfb `1280x720`) | `src/rendering/vk_context.cpp` | `0.222` (`endFrame` `0.339`) | skipped | Skips `3.68 MB` readback buffer, `memcpy`, and `XShmPutImage`; releases acquired image via `vkReleaseSwapchainImagesEXT` (`3`-image swapchain). |

### 1.3 `AgentLink` Step & Capture Overhead (`WOWEE_AGENT_SOCKET`)

| `AgentLink` Feature | Cost (`ms/tick`) | Details |
| --- | ---: | --- |
| `state(radius=60)` (`agentLink/state`) | `0.58..1.46` | `agentLink/state/pick/scene picks`: `0.22..0.85 ms`; `agentLink/state/pick/grid`: `0.25..0.50 ms`. Verified `79/79` scene pick hits across `render=True`, `render=False`, and `render=(i % 4 == 0)`. |
| `frames(height=180)` (`agentCapture` `320x180` RGB24) | `+0.25..0.32` (drawn ticks only) | Reads back `230,400` bytes (`320x180x3`). Works identically under `WOWEE_NO_PRESENT=1`. |

### 1.4 End-to-End RL Rollout Wall-Clock Split (`wsr-action-learning`, `14,721` Episodes / `32,591,445` Ticks)

In closed-loop training rollouts (client + stepped `mangosd` + GPU policy server), client execution is ~`36.5%` of total step time:

| Rollout Phase | Mean `ms/tick` | Share (`%`) | Component |
| --- | ---: | ---: | --- |
| `decide` | `5.166` | `51.3%` | PyTorch policy server inference & action sampling (`wsr_serve` / `look_server.py`) |
| `client_record` | `3.679` | `36.5%` | `wowee` step execution + periodic frame readback + `.wsr` record flush |
| `server_step` | `0.830` | `8.2%` | Stepped `mangosd` world server tick |
| `client_frame` | `0.268` | `2.7%` | Unix domain socket `tick` IPC round-trip |
| `read_records` | `0.125` | `1.2%` | Python `.wsr` incremental record read |
| **Total per worker** | **`10.068`** | **`100.0%`** | **`99.3 ticks/s`** per rollout worker |

---

## 2. Environment Variables

| Variable | Effect |
| --- | --- |
| `WOWEE_FRAME_PROFILE=1` | Logs 10-second CPU stage averages/maxima and Vulkan GPU pass timestamps at warning level. |
| `WOWEE_PASS_ABLATION=1` | Disables world passes (`terrain`, `grass`, `WMO`, `M2`, `ground clutter`, `far doodads`, `characters`, `sky`, `shadows`) one at a time for several seconds each and logs a comparison table. |
| `WOWEE_SINGLE_THREAD_RECORD=1` | Records world passes inline on the main thread instead of parallel secondary command buffers so per-pass GPU timestamps are separated. |
| `WOWEE_PRESENT_CHECK=1` | Reads back the X11 window every 30th frame to verify `X11ShmPresenter` pixel parity (`incompatible` with `WOWEE_NO_PRESENT=1`; setting both exits with code `1`). |
| `WOWEE_CVAR_CHECK=1` | Cross-checks cached CVar lookups against `cvars.cfg` on disk. |
| `WOWEE_DRAW_EVERY=N` | Draws `1` tick in `N` while in the world (`core::DrawSchedule`, `include/core/draw_schedule.hpp`). Overridden per step when `AgentLink` `step_mode` passes `render`. |
| `WOWEE_NO_PRESENT=1` | Skips swapchain presentation (`vkQueuePresentKHR` and X11 shared-memory copy) in `VkContext::endFrame` (`src/rendering/vk_context.cpp`), releasing images via `VK_EXT_swapchain_maintenance1`. Keeps `agentCapture` and `WOWEE_SCREENSHOT` active. |
| `WOWEE_SKIP_SHADOWS=1` | Skips `Renderer::renderShadowPass()` (`src/rendering/renderer.cpp`). Safe at `1x`, `2x`, and `4x` MSAA (`shouldRunReflectionPass` skips empty `1x` reflection render passes). |
| `WOWEE_PREVIEW_MSAA=1` | Uses `1x` sample count instead of `4x` for offscreen character/model preview render targets. |
| `WOWEE_M2_NO_PARTICLES=1` | Skips M2 particle simulation and draw submission (`src/rendering/m2_renderer_particles.cpp`). |
| `WOWEE_M2_NO_RIBBONS=1` | Skips M2 ribbon trail simulation and draw submission. |
| `WOWEE_M2_NO_SKINNING=1` | Skips CPU M2 skeletal bone matrix evaluation (models stay in bind pose; use only for non-visual sim/eval). |
| `WOWEE_M2_ANIM_THREADS=N` | Overrides M2 animation worker count (default `max(1, (hardware_concurrency - 1) / 2)` = `15` on 32-thread CPU). |
| `WOWEE_CHAR_ANIM_THREADS=N` | Overrides character animation worker count (default `max(1, (hardware_concurrency - 1) / 4)` = `7` on 32-thread CPU). |
| `WOWEE_WMO_CULL_THREADS=N` | Overrides WMO culling worker count. |
| `SDL_AUDIODRIVER=dummy` | Disables OS audio device output. Combine with `sound_muted=1` (`settings.cfg`) and `sound_enableallsound=0` (`cvars.cfg`) to also disable CPU audio/zone queries. |
| `WOWEE_VIEWER_SOFTWARE=1` | Forces `tools/client-loop/viewer.cpp` onto SDL3 `"software"` renderer instead of `"vulkan"`. |

---

## 3. Complete Single-Setting Impact Table (18 OFAT Runs, Dense STV)

Measured on isolated Xvfb (`WoWee_20261128_220938.wsr`, `AgentLink` `step_mode=true`, `4.5s` steady-state after 20-step warmup; raw data in `_experiments/20261203T192005Z.settings_ablation_and_max_gamespeed_config/ablation_results.json`).

Baseline (`00_baseline_default`): `1280x720`, `shadows=1`, `view_distance=477`, `ground_clutter_density=100`, `ground_clutter_distance=140`, `grass_enabled=0`, `antialiasing=1` (`2x` MSAA), `light_shafts=2`, `sun_shafts=1`, `water_refraction=1`, `normal_mapping=1`, `pom=1`, `particle_density=100`, `weather_detail=2`, `MangAdmin=1`, `sound_enableallsound=1`, `SDL_AUDIODRIVER=dummy`, `render_every=1`, `dt_ms=16`.

| Rank | Case ID | Setting Changed | Mean `ms/tick` | p50 `ms/tick` | p95 `ms/tick` | Delta vs Baseline | `ticks/s` | `x realtime` |
| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | `00_baseline_default` | Baseline (`1280x720`, `dt=16 ms`, `r=1`) | `6.009` | `5.676` | `9.457` | `0.0%` | `166.4` | `2.66x` |
| 1 | `17_dt_100ms` | `dt_ms=100` (`10 Hz` step) | `5.250` | `4.889` | `8.219` | `+616% xRT` | `190.5` | **`19.05x`** |
| 2 | `16_dt_50ms` | `dt_ms=50` (`20 Hz` step) | `5.023` | `4.731` | `7.638` | `+274% xRT` | `199.1` | **`9.95x`** |
| 3 | `15_render_false` | `render=False` (`render_every=0`) | `2.079` | `1.782` | `3.655` | **`-3.930 ms (-65.4%)`** | `481.0` | **`7.70x`** |
| 4 | `06_clutter_off` | `ground_clutter_density=0, distance=0` | `3.747` | `3.533` | `5.565` | **`-2.262 ms (-37.6%)`** | `266.9` | **`4.27x`** |
| 5 | `03_res_320x180` | `resolution_width=320, height=180` | `4.013` | `3.731` | `6.321` | **`-1.996 ms (-33.2%)`** | `249.2` | **`3.99x`** |
| 6 | `14_render_every_4` | `render_every=4` | `4.671` (`2.659`*) | `3.849` | `10.410` | **`-1.338 ms (-22.3%)`** | `214.1` | **`3.43x`** (`6.02x`*) |
| 7 | `12_m2_no_skinning` | `WOWEE_M2_NO_SKINNING=1` | `4.810` | `4.629` | `7.376` | **`-1.199 ms (-20.0%)`** | `207.9` | **`3.33x`** |
| 8 | `02_res_640x360` | `resolution_width=640, height=360` | `4.864` | `4.447` | `8.054` | **`-1.145 ms (-19.1%)`** | `205.6` | **`3.29x`** |
| 9 | `10_post_effects_off` | `light_shafts=0, sun_shafts=0, water_refraction=0, normal_mapping=0, pom=0, lens_flare=0, ffxglow=0` | `4.967` | `4.709` | `7.578` | **`-1.042 ms (-17.3%)`** | `201.3` | **`3.22x`** |
| 10 | `13_audio_off` | `sound_muted=1, sound_enableallsound=0, music/ambience/sfx=0` | `5.024` | `4.680` | `8.561` | **`-0.985 ms (-16.4%)`** | `199.0` | **`3.18x`** |
| 11 | `04_disable_mangadmin` | `addons.cfg`: `MangAdmin=0` | `5.219` | `5.068` | `7.553` | **`-0.790 ms (-13.1%)`** | `191.6` | **`3.07x`** |
| 12 | `05_view_dist_177` | `view_distance=177`, `farclip=177` | `5.222` | `4.998` | `7.445` | **`-0.787 ms (-13.1%)`** | `191.5` | **`3.06x`** |
| 13 | `01_shadows_off` | `shadows=0`, `WOWEE_SKIP_SHADOWS=1` | `4.315`* (`7.124` contended) | `4.115`* | `15.957` | **`-0.516 ms (-10.7%)`** | `231.8`* | **`3.71x`*** |
| 14 | `11_particles_ribbons_off` | `particle_density=0, weather_detail=0, WOWEE_M2_NO_PARTICLES/RIBBONS=1` | `5.371` | `4.869` | `9.200` | **`-0.638 ms (-10.6%)`** | `186.2` | **`2.98x`** |
| 15 | `09_aa_4x` | `antialiasing=2` (`4x` MSAA) | `5.572` | `5.251` | `9.014` | `-7.3%` (noise) | `179.5` | `2.87x` |
| 16 | `08_aa_off` | `antialiasing=0` (MSAA OFF) | `5.689` | `5.382` | `8.899` | `-5.3%` (noise) | `175.8` | `2.81x` |
| 17 | `07_grass_on` | `grass_enabled=1` | `5.389` | `4.961` | `9.441` (`11.7`*) | p95 spikes | `185.6` | `2.97x` |

`*` Uncontended single-run measurement when no parallel build was active on the host.

---

## 4. Configuration Bundles & Per-Stage Comparison (10 Bundle Runs)

### 4.1 Measured Bundle Comparison (`11.5s` Runs with `WOWEE_FRAME_PROFILE=1`)

| Bundle | Scene | `dt` / `r` | `frames` / `state` | Mean `ms` | p50 `ms` | p95 `ms` | `ticks/s` | **`x RT`** | Speedup | Vis / Total M2 | Vis / Total Widgets | `loop/update` (`ms`) | `loop/render` (`ms`) | `renderer->update` (`ms`) | `agentLink/state` (`ms`) |
| --- | --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Default User** | STV | `16 / 1` | `0 / 0` | `7.027` | `5.962` | `13.292` | `142.3` | **`2.28x`** | `1.00x` | `446 / 15,882` | `447 / 21,962` | `6.214` | `4.510` | `1.622` | `0.000` |
| **Default User** | S2 | `16 / 1` | `0 / 0` | `6.263` | `5.865` | `9.509` | `159.7` | **`2.55x`** | `1.00x` | `991 / 17,501` | `428 / 21,963` | `4.667` | `3.574` | `1.231` | `0.000` |
| **`gamewam` (`1280x720`, `MangAdmin=1`)** | STV | `16 / 3` | `180 / 60` | `5.216` | `4.495` | `9.967` | `191.7` | **`3.07x`** | `1.35x` | `407 / 12,700` | `506 / 21,962` | `3.595` | `1.720` | `0.926` | `0.747` |
| **`gamewam` (`1280x720`, `MangAdmin=1`)** | S2 | `16 / 3` | `180 / 60` | `3.715` | `3.428` | `6.224` | `269.2` | **`4.31x`** | `1.69x` | `238 / 13,064` | `405 / 21,968` | `2.971` | `1.565` | `0.844` | `0.606` |
| **Profile A (`max_gamespeed_visual_rl`)** | STV | `16 / 3` | `180 / 60` | `4.470` (`2.946`**) | `3.367` (`1.874`**) | `8.915` (`8.001`**) | `223.7` (`338.2`**) | **`3.58x` (`5.41x`**) | `1.57x` (`2.37x`**) | **`76 / 11,754`** | `406 / 20,193` | `2.513` | `1.153` | `0.570` | `1.169` |
| **Profile A (`max_gamespeed_visual_rl`)** | S2 | `16 / 3` | `180 / 60` | `2.730` | `2.497` | `4.589` | `366.3` | **`5.86x`** | `2.30x` | **`74 / 11,937`** | `407 / 20,194` | `1.840` | `1.040` | `0.458` | `0.577` |
| **Profile A (`max_gamespeed_visual_rl`)** | STV | `50 / 1` | `180 / 60` | `5.187` | `3.950` | `9.685` | `192.8` | **`9.64x`** | `4.23x` | **`77 / 11,750`** | `464 / 20,188` | `2.794` | `1.930` | `0.605` | `0.759` |
| **Profile B (`max_gamespeed_sim_eval`)** | STV | `16 / 0` | `0 / 60` | `3.908` | `3.007` | `7.283` | `255.9` | **`4.09x`** | `1.79x` | `n/a` (undrawn) | `409 / 20,198` | `2.243` | `0.626` | `0.505` | `1.461` |
| **Profile B (`max_gamespeed_sim_eval`)** | STV | `50 / 0` | `0 / 60` | `4.347` (`2.517`**) | `3.006` (`1.468`**) | `8.104` (`6.087`**) | `230.0` (`395.9`**) | **`11.50x` (`19.79x`**) | `5.04x` (`8.68x`**) | `n/a` (undrawn) | `388 / 20,198` | `2.612` | `0.787` | `0.669` | `1.285` |
| **Profile B (`max_gamespeed_sim_eval`)** | S2 | `50 / 0` | `0 / 60` | `2.451` | `2.293` | `3.650` | `408.0` | **`20.40x`** | `8.00x` | `n/a` (undrawn) | `386 / 20,194` | `2.003` | `0.711` | `0.577` | `0.611` |

`**` Measured with `WOWEE_NO_PRESENT=1` + M2 dense index/cull/bone-deferral optimizations (`184dd0b4f`).

### 4.2 Ready-to-Use Config Files

Reference copies are stored under `_experiments/20261203T192005Z.settings_ablation_and_max_gamespeed_config/max_gamespeed_visual_rl/` and `max_gamespeed_sim_eval/`. Place them in an isolated `WOWEE_CONFIG_ROOT` directory.

#### Profile A: `max_gamespeed_visual_rl/` (`640x360`, `frames(180)` + `state(60)`)

`env.sh`:
```sh
export SDL_AUDIODRIVER=dummy
export WOWEE_SKIP_SHADOWS=1
export WOWEE_PREVIEW_MSAA=1
export WOWEE_DRAW_EVERY=1
export WOWEE_NO_PRESENT=1
```

`addons.cfg`:
```ini
MangAdmin=0
```

`settings.cfg`:
```ini
fullscreen=0
resolution_width=640
resolution_height=360
vsync=0
frame_cap=0
shadows=0
view_distance=177
ground_clutter_density=0
ground_clutter_distance=0
particle_density=0
weather_detail=0
environment_detail=0
texture_filtering=0
grass_enabled=0
fog_sky_blend=0
light_shafts=0
ray_traced_lighting=0
sun_shafts=0
water_refraction=0
antialiasing=0
fxaa=0
normal_mapping=0
pom=0
lens_flare=0
sound_muted=1
enable_music=0
enable_ambience=0
enable_sound_effects=0
```

`cvars.cfg`:
```ini
farclip=177
groundeffectdensity=0
groundeffectdist=0
particledensity=0
weatherdensity=0
environmentdetail=0
texturefilteringmode=0
ffxglow=0
gxvsync=0
sound_enableallsound=0
sound_enablemusic=0
sound_enableambience=0
sound_enablesfx=0
```

#### Profile B: `max_gamespeed_sim_eval/` (`320x180`, `render=False`, `state(60)`)

Uses the same `addons.cfg`, `cvars.cfg`, and `settings.cfg` with `resolution_width=320` and `resolution_height=180`, stepped with `render=False` (`dt_ms=50` or `100`), plus `env.sh`:

```sh
export SDL_AUDIODRIVER=dummy
export WOWEE_SKIP_SHADOWS=1
export WOWEE_PREVIEW_MSAA=1
export WOWEE_NO_PRESENT=1
export WOWEE_M2_NO_PARTICLES=1
export WOWEE_M2_NO_RIBBONS=1
export WOWEE_M2_NO_SKINNING=1
```

---

## 5. Complete Multi-Client Scaling Data (`N = 1..16`, 20 Synchronized Runs)

Measured on `184dd0b4f` in dense Stranglethorn Vale (`WoWee_20261128_220938.wsr`) using isolated `Xvfb` displays (`:410..:425`) and a two-sided `threading.Barrier(N)` so all `N` clients step concurrently across the full `5.0s` measurement window (`_experiments/20261203T202456Z.multi_client_gamespeed_scaling/scaling_results.json`). `1thr` sets `WOWEE_M2_ANIM_THREADS=1`, `WOWEE_CHAR_ANIM_THREADS=1`, `WOWEE_WMO_CULL_THREADS=1`; `default` uses hardware-concurrency defaults (`15` M2, `7` char anim threads).

### 5.1 Visual RL (`Profile A`, `640x360`, `frames(180)`, `state(60)`, `render_every=3`)

| `N` | Worker Threads | Mean `ms` | p50 `ms` | p95 `ms` | Steps/s per Client | Total Steps/s | `@ 16 ms` (per / **total**) | `@ 50 ms` `gamewam` rate (per / **total**) | Scaling Eff | Total RSS (`MiB`) | RSS / Client (`MiB`) | Total VRAM (`+MiB`) | VRAM / Client (`MiB`) | GPU Util |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | `default` | `2.946` | `1.874` | `8.001` | `338.2` | `338.2` | `5.41x` / **`5.41x`** | `16.91x` / **`16.91x`** | `100.0%` | `1,248` | `1,248` | `879` | `879` | `11%` |
| 1 | `1thr` | `3.029` | `2.021` | `8.614` | `329.0` | `329.0` | `5.26x` / **`5.26x`** | `16.45x` / **`16.45x`** | `100.0%` | `1,303` | `1,303` | `900` | `900` | `13%` |
| 2 | `1thr` | `3.181` | `2.122` | `9.185` | `313.7` | `627.4` | `5.02x` / **`10.04x`** | `15.68x` / **`31.37x`** | `95.4%` | `2,521` | `1,261` | `1,867` | `934` | `12%` |
| 4 | `1thr` | `4.148` | `2.843` | `11.092` | `240.8` | `963.1` | `3.85x` / **`15.41x`** | `12.04x` / **`48.16x`** | `73.2%` | `5,026` | `1,257` | `3,577` | `894` | `17%` |
| 8 | `default` | `4.135` | `2.908` | `11.258` | `241.6` | `1,932.5` | `3.87x` / **`30.92x`** | `12.08x` / **`96.63x`** | `71.4%` | `9,891` | `1,236` | `7,233` | `904` | `20%` |
| 8 | `1thr` | `4.764` | `3.445` | `12.096` | `209.6` | `1,676.9` | `3.35x` / **`26.83x`** | `10.48x` / **`83.84x`** | `63.8%` | `10,065` | `1,258` | `7,254` | `907` | `27%` |
| 12 | `1thr` | `5.586` | `4.088` | `14.590` | `178.8` | `2,146.1` | `2.86x` / **`34.34x`** | `8.94x` / **`107.31x`** | `54.4%` | `14,996` | `1,250` | `10,854` | `905` | `23%` |
| 16 | `1thr` | `6.899` | `4.995` | `18.010` | `144.8` | `2,316.2` | `2.32x` / **`37.06x`** | `7.24x` / **`115.81x`** | `44.0%` | `19,927` | `1,245` | `14,494` | `906` | `25%` |
| 16 | `default` | `7.115` | `5.005` | `18.761` | `140.4` | `2,245.7` | `2.25x` / **`35.93x`** | `7.02x` / **`112.28x`** | `41.5%` | `19,745` | `1,234` | `14,464` | `904` | `34%` |

### 5.2 Visual RL Drawing Every Step (`Profile A`, `640x360`, `frames(180)`, `state(60)`, `dt_ms=50`, `render_every=1`)

| `N` | Worker Threads | Mean `ms` | p50 `ms` | p95 `ms` | Steps/s per Client | Total Steps/s | Per-Client `x RT` | **Total `x RT`** | Scaling Eff | Total RSS (`MiB`) | RSS / Client (`MiB`) | Total VRAM (`+MiB`) | VRAM / Client (`MiB`) | GPU Util |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | `default` | `9.909` | `8.399` | `24.794` | `100.6` | `100.6` | `5.03x` | **`5.03x`** | `100.0%` | `1,285` | `1,285` | `904` | `904` | `14%` |
| 1 | `1thr` | `10.296` | `8.261` | `26.029` | `96.8` | `96.8` | `4.84x` | **`4.84x`** | `100.0%` | `1,241` | `1,241` | `889` | `889` | `13%` |
| 4 | `1thr` | `10.845` | `9.089` | `25.944` | `92.1` | `368.4` | `4.61x` | **`18.42x`** | `95.2%` | `4,922` | `1,231` | `3,616` | `904` | `23%` |
| 8 | `default` | `12.058` | `10.391` | `26.025` | `82.7` | `661.8` | `4.14x` | **`33.09x`** | `82.2%` | `10,194` | `1,274` | `7,236` | `905` | `34%` |
| 8 | `1thr` | `12.479` | `10.793` | `26.219` | `80.0` | `640.2` | `4.00x` | **`32.01x`** | `82.7%` | `9,851` | `1,231` | `7,232` | `904` | `32%` |
| 16 | `default` | `16.132` | `13.912` | `28.083` | `61.9` | `990.7` | `3.10x` | **`49.54x`** | `61.5%` | `20,098` | `1,256` | `14,463` | `904` | `58%` |
| 16 | `1thr` | `16.989` | `14.345` | `28.627` | `58.8` | `940.3` | `2.94x` | **`47.01x`** | `60.7%` | `19,716` | `1,232` | `14,465` | `904` | `46%` |

### 5.3 Non-Visual Sim / Eval (`Profile B`, `320x180`, `render=False`, `state(60)`, `dt_ms=50`, `1thr`)

| `N` | Mean `ms` | p50 `ms` | p95 `ms` | Steps/s per Client | Total Steps/s | Per-Client `x RT` | **Total `x RT`** | Scaling Eff | Total RSS (`MiB`) | RSS / Client (`MiB`) | Total VRAM (`+MiB`) | VRAM / Client (`MiB`) | GPU Util |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | `2.517` | `1.468` | `6.087` | `395.9` | `395.9` | `19.79x` | **`19.79x`** | `100.0%` | `1,175` | `1,175` | `906` | `906` | `10%` |
| 4 | `2.893` | `2.324` | `6.944` | `345.1` | `1,380.3` | `17.25x` | **`69.02x`** | `87.2%` | `4,651` | `1,163` | `3,613` | `903` | `12%` |
| 8 | `3.036` | `2.776` | `6.790` | `329.0` | `2,631.7` | `16.45x` | **`131.58x`** | `83.1%` | `9,343` | `1,168` | `7,233` | `904` | `13%` |
| 16 | `4.127` | `3.839` | `8.426` | `242.0` | `3,872.6` | `12.10x` | **`193.63x`** | `61.2%` | `18,567` | `1,160` | `14,471` | `904` | `17%` |

### 5.4 Multi-Client Capacity & Thread Rules
- **CPU scaling**: `N = 1..8` (`2` physical cores per client on 16C/32T) preserves `71%..83%` per-client speed; `N = 8..16` shares SMT siblings and dual-CCD L3 cache (`44%..62%` per-client efficiency) while raising aggregate throughput to its ceiling near `N = 16`.
- **Host RAM**: `1,160..1,303 MiB` RSS per client (`18.6..20.1 GiB` total at `N = 16`).
- **GPU VRAM**: `879..934 MiB` per client (`~904 MiB` steady average; `7.2 GiB` at `N = 8`, `14.5 GiB` at `N = 16`). A `24 GB` GPU fits ~`16..20` clients alongside a shared PyTorch policy process (`look_server.py`); a `96 GB` GPU fits `> 80` clients.
- **Worker thread pools**: keep `default` worker counts when `N <= 8` (`+15%` faster on `render_every=3` at `N = 8` because spare cores parallelize M2/character bone animation). Set `WOWEE_M2_ANIM_THREADS=1 WOWEE_CHAR_ANIM_THREADS=1 WOWEE_WMO_CULL_THREADS=1` at `N >= 16` when `render_every >= 3` (`37.06x` vs `35.93x` total realtime, GPU util `25%` vs `34%`).
- **Recommended worker count on 16C/32T**: `N = 8..12` for live `client + mangosd + policy` pairs (`gamewam-wow`); `N = 12..16` for offline `.wsr` export/replay.

---

## 6. Terrain & WMO Streaming Budgets (`TerrainManager`, `WMORenderer`)

| Streaming Mode | Per-Frame Budget | Limits per Step (`src/rendering/terrain_manager.cpp`) | Behavior |
| --- | ---: | --- | --- |
| Normal movement (`currentTile` already loaded) | `8 ms/frame` | `6 ms` WMO groups, `4` M2 models, `4` WMO doodads, `maxReadyQueueSize_ = 3` | Smooth background tile streaming without frame-time spikes. |
| Missing center tile (world entry / long teleport) | `32 ms/frame` | `64` terrain chunks, `12` M2 models, `16 ms` WMO groups, `16` WMO doodads | `streamFrom()` purges stale out-of-range (`> unloadRadius`) pre-teleport tiles and prioritizes nearest-to-`currentTile`. |

Measured on an `8,100 yd` same-continent teleport (`Netherstorm -> Black Temple`, `Map 530 (-3650, 318, 35)`, `_experiments/20261203T192005Z.fix_wmo_doodad_and_teleport_streaming/`):
- Center tile `[31,38]` finalizes in **`218 ms`**; immediate neighbor tiles finalize in **`228 ms`** (`[32,38]`), **`492 ms`** (`[31,39]`), and **`759 ms`** (`[30,38]`).
- `WMORenderer::cleanupUnusedModels()` (run every `5s`) pins models across `FinalizationPhase::WMO_MODELS -> WMO_INSTANCES` (`setModelPinned`) and applies a `15s` unused-model grace period; multi-tile `placedWmoIds` are refcounted across referencing tiles.

---

## 7. Private X11 Desktop Viewer (`tools/client-loop/viewer.cpp`)

When viewing private Xvfb desktops (`:91`, `:92`, `:330`) interactively on host `DISPLAY=:0` via `tools/client-loop/desktops.py`, `client-viewer` uses remote `XShmGetImage` (`IPC_RMID` guarded), `XDamage` dirty-frame skipping, `XFixesDisplayCursorNotifyMask` + `XQueryPointer`, and SDL3 `"vulkan"` presentation (`"software"` fallback or `WOWEE_VIEWER_SOFTWARE=1`).

Measured at `1280x720` (`_experiments/20261203T192005Z.perf4_client_viewer_xshm/`):

| Viewer Mode | Static Window (`0 fps`) | Active `30 fps` | Active `60 fps` |
| --- | ---: | ---: | ---: |
| `xshm` + `xdamage` + `vulkan` on host `DISPLAY=:0` (GPU Xorg) | `0.40%` CPU | `~2.0%` CPU | `4.1%` CPU (`0.677 ms/frame` present) |
| `xshm` + `xdamage` + `software` (`WOWEE_VIEWER_SOFTWARE=1`) | `0.40%` CPU | `2.00%` CPU | `3.20%` CPU (`1.301 ms/frame` present on `:0`) |
| `xshm` + `xdamage` + `vulkan` targeting a **software Xvfb** display | `0.40%` CPU | `49.20%` CPU | `92.39%` CPU (Vulkan WSI software readback) |

---

## 8. Server-Side Performance, Settings, and Scaling (`mangosd` & `mysqld`)

Agent realms run CMaNGOS TBC (`worktrees/mangos-agent`, `gamewam-wow/src/server.py`) with lockstep clock stepping (`MANGOS_STEP_SOCKET`, `src/mangosd/WorldRunnable.cpp`), stepped cooldown advancement (`WorldTimer::msAheadOfWall`), and optional state keyframes (`MANGOS_KEYFRAME_SECONDS`, `Player::SendStateKeyframe` opcodes `0x4F0..0x4F1`).

### 8.1 Server Step Bimodality, Keyframes, and Episode Reset Latency (`server-30`)

`MapManager::Update` (`src/game/Maps/MapManager.cpp`) gates `Map::Update` behind `MapUpdateInterval` (`100 ms` default, `MIN_MAP_UPDATE_DELAY = 50 ms`), while `World::UpdateSessions` runs on every step:

| Server Operation (`MANGOS_STEP_SOCKET` / Console FIFO) | Mean (`ms`) | p50 (`ms`) | p95 / Max (`ms`) | Notes |
| --- | ---: | ---: | ---: | --- |
| `STEP 50` overall (`Rogueforty` online, stock `mangosd.conf`, `MANGOS_KEYFRAME_SECONDS=15`) | `2.796` | `1.453` | `7.308` (`34.48` max) | `357.6 steps/s` (`17.9x` realtime @ `50 ms`). |
| `STEP 50` session-only even step (`i_timer < 100 ms`) | `~0.05` | `0.047` | `0.08` | Runs `World::UpdateSessions` only. |
| `STEP 50` map-update odd step (`i_timer >= 100 ms`, stock `Autoload.Active=1`) | `~5.5` | `5.472` | `8.4` | Ticks all `3` continents (`0`, `1`, `530`) across `MapUpdate.Threads = 3`. |
| `Player::SendStateKeyframe` step (every `MANGOS_KEYFRAME_SECONDS=15` game s) | `18.5` | `18.483` | `34.482` | Sends spells, action bars, reputations, all `m_clientObjects` create blocks + auras (`0x4F0..0x4F1`). Unset `MANGOS_KEYFRAME_SECONDS` when `.wsr` window slicing is not needed. |
| `debug episode` console FIFO command (`status` / `restore` / `respawn 60` / `place`) | `48.7..52.8` each | `40.6..60.7` | `60.7..81.1` | `~203 ms` total for a 4-command reset in `MODE realtime` (`WORLD_SLEEP_CONST = 50 ms` + `20 ms` FIFO log poll in `server.py`). |

### 8.2 `mangosd.conf` Single-Setting & Bundle Ablation (`STEP 50`)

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

### 8.3 Recommended RL / Evaluation Server & MySQL Configurations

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

### 8.4 Multi-Server Memory & Connection Scaling

- **Per-worker server RSS**:
  - `realmd`: `10..14 MiB` RSS, `0.0..0.1%` CPU.
  - Stock `mangosd` (`Autoload.Active = 1`, `GridCleanUpDelay = 300000`): starts at `1,145 MiB` RSS (`1` zone) and grows to **`1,480..1,577 MiB` RSS** (`~11.4%` CPU at `~100 steps/s`) across 15-biome episode teleports (`~12.2 GiB` for `8` servers, `~24.5 GiB` for `16` servers).
  - Tuned `mangosd` (`Autoload.Active = 0`, `MapUpdate.Threads = 0`, `GridCleanUpDelay = 15000`): starts at **`821 MiB` RSS** (`11` threads instead of `14`) and unloads prior-episode grids after `15s` of game time instead of `300s`, saving `~325..650 MiB` RAM per server.
- **MySQL connection count (`max_connections`)**:
  - Each `mangosd` opens `8` MySQL connections (`Login`, `World`, `Character`, `Logs` sync + async worker threads) and each `realmd` opens `2` = **`10` connections per worker** (`16` workers + shared realm = `170+` connections, exceeding MySQL's default `max_connections = 151` unless raised to `512`).
- **MySQL binary logs (`skip-log-bin`)**:
  - Leaving `log_bin = ON` + `innodb_flush_log_at_trx_commit = 1` performs two synchronous disk fsyncs per SQL commit and accumulated `4.1 GB` of `binlog.*` files (`67%` of `server/mysql/`). Pass `--skip-log-bin` (or `skip-log-bin` in `mysql.cnf`) and `innodb_flush_log_at_trx_commit = 2`.

---

## 9. Gotchas

1. **Do not change window size or `addons.cfg` when replaying an existing `.wsr` (`src/core/session_setup.cpp`, [session-replay.md](session-replay.md))**:
   `.wsr` files record mouse motion and clicks in **raw window pixels** (`SDL_EVENT_MOUSE_BUTTON_DOWN` `x, y`), and clicks/`Escape` depend on which addon windows exist (`MangAdmin`). Replaying a `1280x720` recording at `640x360` or with `MangAdmin=0` makes recorded clicks miss UI buttons or deselect targets (`Application::sessionSetupDifferences` logs warnings for every mismatch). For fast playback of existing `1280x720` `.wsr` files, keep `resolution_width=1280`, `resolution_height=720`, and recorded `addons.cfg`, and enable setup-safe speedups (`WOWEE_NO_PRESENT=1`, `WOWEE_SKIP_SHADOWS=1`, `WOWEE_DRAW_EVERY=4`, `SDL_AUDIODRIVER=dummy`, `ground_clutter_density=0`, `view_distance=177`, `shadows=0`, `sound_muted=1`).
2. **`view_distance=177` preserves the `2`-tile terrain/WMO collision radius**:
   `Renderer::getTerrainLoadRadius()` (`src/rendering/renderer.cpp`) computes `clamp(ceil(viewDistance / 533.33) + 1, 2, 6)`. Both `177` and `477` load `2` ADT tiles (`> 1,066 yd`) of terrain and WMO collision around the player (verified byte-for-byte identical `WOWEE_SESSION_TRACE` SHA-256 on `.wsr` replays).
3. **Stepped `.wsr` replay uses recorded `deltaNs`, ignoring `step.dt_ms`**:
   When `WOWEE_SESSION_REPLAY` is active, `SessionReplay::beginFrame` (`src/core/session_replay.cpp`) returns each recorded frame's `deltaNs` so physics and input match the recording. `dt_ms=50` / `100` speedup applies to live server sessions.
4. **`SDL_AUDIODRIVER=dummy` alone does not disable CPU audio updates**:
   Set `sound_muted=1` (`settings.cfg`) and `sound_enableallsound=0` (`cvars.cfg`) as well, otherwise `AudioCoordinator` continues running per-tick zone and liquid proximity queries (`0.985 ms/tick` = `16.4%` overhead).
5. **`agentLink/state` scene picks dominate once rendering is off**:
   In `Profile B` (`render=False`), `agentLink/state` (`state_radius=60`) takes `0.61..1.46 ms` (`18%..33%` of total tick time). Lower `state_radius` or pass `picks=[]` when 3D scene picks are unused.
6. **Do not run `client-viewer` with `"vulkan"` renderer onto an Xvfb destination**:
   On GPU-backed host `DISPLAY=:0`, SDL3 `"vulkan"` presenter costs `0.677 ms/frame` (`4.1%` CPU at 60 Hz). On a headless `Xvfb` destination display, Vulkan WSI falls back to CPU readback (`92.4%` CPU at 60 Hz); set `WOWEE_VIEWER_SOFTWARE=1` if rendering the viewer into Xvfb.
7. **One GPU PyTorch context per rollout worker exhausts `24 GB` cards**:
   Keep neural policy inference in a single shared GPU server process (`look_server.py` / `wsr_serve`) rather than initializing CUDA inside each worker process alongside `N` Vulkan `wowee` clients (`~904 MiB` VRAM each).
8. **`MANGOS_STEP_SOCKET` path length must be under `108` bytes (`sockaddr_un.sun_path`)**:
   `StepSocketServer` (`WorldRunnable.cpp`) silently skips binding if `strlen(MANGOS_STEP_SOCKET) >= 108`. Keep socket paths short (for example `/tmp/mangos_step_<slot>.sock` or `state/server-<id>/step.sock`).
9. **When `Autoload.Active = 0`, distant `CREATURE_EXTRA_FLAG_ACTIVE` patrols outside loaded player grids stay asleep**:
   Any scenario that relies on a long-range patrol walking into the player's `100 yd` visibility grid from an unloaded cell needs `Autoload.Active = 1`; standard camp/grind/dungeon combat inside loaded player grids works identically with `Autoload.Active = 0`.

---

## 10. Raw Benchmark Artifacts in Workspace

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
