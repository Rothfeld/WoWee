# Performance, Settings, and Multi-Client Scaling

```sh
SDL_AUDIODRIVER=dummy WOWEE_SKIP_SHADOWS=1 WOWEE_NO_PRESENT=1 WOWEE_DRAW_EVERY=4 WOWEE_FRAME_PROFILE=1 ./build/bin/wowee
```

Runs the client without audio device output, shadow pass, or window swapchain blit, drawing every fourth tick in the world and logging a per-stage CPU/GPU frame budget report every 10 seconds.

For profiler zones and `WOWEE_FRAME_PROFILE=1` field definitions, see [perf_baseline.md](perf_baseline.md). For what runs on undrawn ticks, see [draw-schedule.md](draw-schedule.md).

---

## 1. Where Frame Time Goes

On desktop GPUs (measured on NVIDIA RTX PRO 6000 Blackwell + AMD Ryzen 9 9950X3D in dense Stranglethorn Vale, `WoWee_20261128_220938.wsr`), GPU execution is under `0.15 ms` per drawn frame. Client speed is bound by CPU work per tick and X11 window presentation:

1. **Simulation and UI tick (`loop/update` + interface layout)**: runs on every tick (drawn and undrawn) so addon `OnUpdate` handlers, widget hit rectangles, tooltips, and chat links stay identical regardless of draw schedule.
2. **M2 doodad and character CPU work (`M2Renderer::update`, `M2Renderer::render`)**: culling, animation evaluation, and command recording scale with visible M2 count (controlled primarily by `ground_clutter_density`, `ground_clutter_distance`, and `view_distance` / `farclip`). Decorative doodad bone evaluation is skipped on undrawn ticks and caught up in `M2Renderer::prepareRender()` before the next drawn frame.
3. **Headless X11 presentation (`endFrame/present`)**: on Xvfb without `VK_EXT_headless_surface`, presenting a `1280x720` swapchain image copies `3.68 MB` through X11 shared memory (`src/rendering/x11_shm_presenter.cpp`). `WOWEE_NO_PRESENT=1` skips swapchain presentation while preserving offscreen `agentCapture` (`320x180` readback) and `WOWEE_SCREENSHOT`.
4. **AgentLink state and scene picks (`agentLink/state`)**: when stepping via `WOWEE_AGENT_SOCKET`, unit/object serialization and 3D scene ray/frustum picks (`state_radius=60`) take `0.6..1.5 ms/tick`.

---

## 2. Environment Variables

| Variable | Effect |
| --- | --- |
| `WOWEE_FRAME_PROFILE=1` | Logs 10-second CPU stage averages/maxima and Vulkan pass timestamps at warning level. |
| `WOWEE_DRAW_EVERY=N` | Draws `1` tick in `N` while in the world (`core::DrawSchedule`, `include/core/draw_schedule.hpp`). Overridden per step when `AgentLink` `step_mode` supplies `render`. |
| `WOWEE_NO_PRESENT=1` | Skips `vkQueuePresentKHR` / X11 shared-memory window blit in `VkContext::endFrame` (`src/rendering/vk_context.cpp`), releasing acquired swapchain images via `VK_EXT_swapchain_maintenance1` when supported. `agentCapture` and `WOWEE_SCREENSHOT` still capture rendered frames. |
| `WOWEE_SKIP_SHADOWS=1` | Skips `Renderer::renderShadowPass()` (`src/rendering/renderer.cpp`). Safe at all MSAA sample counts (`1x`, `2x`, `4x`). |
| `WOWEE_PREVIEW_MSAA=1` | Uses `1x` sample count for offscreen character/model preview render targets instead of `4x`. |
| `WOWEE_M2_NO_PARTICLES=1` | Skips M2 particle simulation and rendering (`src/rendering/m2_renderer_particles.cpp`). |
| `WOWEE_M2_NO_RIBBONS=1` | Skips M2 ribbon trail simulation and rendering. |
| `WOWEE_M2_NO_SKINNING=1` | Skips CPU M2 skeletal bone matrix evaluation (models remain in bind pose; use only for non-visual simulation/evaluation). |
| `WOWEE_M2_ANIM_THREADS=N` | Overrides M2 animation worker thread count (defaults to `max(1, (hardware_concurrency - 1) / 2)`). |
| `WOWEE_CHAR_ANIM_THREADS=N` | Overrides character animation worker thread count (defaults to `max(1, (hardware_concurrency - 1) / 4)`). |
| `WOWEE_WMO_CULL_THREADS=N` | Overrides WMO culling worker thread count. |
| `SDL_AUDIODRIVER=dummy` | Disables OS audio device output. Pair with `sound_muted=1` and `sound_enableallsound=0` to also skip CPU audio/zone queries. |

---

## 3. Ranked Single-Setting Impact

Measured one factor at a time in dense Stranglethorn Vale (`15,882` M2 instances at default clutter, `AgentLink` `step_mode=true`, `dt_ms=16`, `render_every=1` baseline):

| Rank | Setting | Delta `ms/tick` vs Default | Effect |
| ---: | --- | ---: | --- |
| 1 | Step `dt_ms=100` / `dt_ms=50` | ~same wall `ms/tick` | Advances `6.25x` / `3.125x` more game time per tick (`19.1x` / `10.0x` realtime on 1 client at default graphics). |
| 2 | `render=False` (`render_every=0`) | `-65.4%` | Skips `beginFrame`, `renderWorld`, and `endFrame` completely. |
| 3 | `ground_clutter_density=0`, `ground_clutter_distance=0` | `-37.6%` | Removes decorative ground clutter M2s. Combined with `view_distance=177`, visible M2 draws drop `83%..92%`. |
| 4 | `resolution_width=320, resolution_height=180` (or `640x360`) | `-33.2%` (`-19.1%`) | Shrinks render targets and X11 shared-memory present payload (`3.68 MB -> 0.23 MB` or `0.92 MB`). |
| 5 | `render_every=4` (`WOWEE_DRAW_EVERY=4`) | `-22%..-45%` | Amortizes world rendering across 4 simulation ticks. |
| 6 | `WOWEE_M2_NO_SKINNING=1` | `-20.0%` | Skips CPU skeletal bone matrices (non-visual sim/eval only). |
| 7 | Post-processing OFF (`light_shafts=0`, `sun_shafts=0`, `water_refraction=0`, `normal_mapping=0`, `pom=0`, `lens_flare=0`, `ffxglow=0`) | `-17.3%` | Disables volumetric fog, sun shafts, water refraction, normal/POM shading, and full-screen glow. |
| 8 | Audio OFF (`sound_muted=1`, `sound_enableallsound=0`) | `-16.4%` | Skips `AudioCoordinator` ambient/liquid/zone updates. |
| 9 | `MangAdmin=0` in `addons.cfg` | `-13.1%` | Removes `1,769` `MangAdmin` widgets (`21,962 -> 20,193`) from per-tick widget layout and Lua `OnUpdate`. |
| 10 | `view_distance=177` (`farclip=177`) | `-13.1%` | Sets TBC minimum draw/cull distance (`177 yd`) while keeping `2`-tile collision radius. |
| 11 | `WOWEE_SKIP_SHADOWS=1` + `shadows=0` | `-10.7%` | Skips shadow caster recording and depth pass. |
| 12 | Particles & ribbons OFF (`particle_density=0`, `weather_detail=0`, `WOWEE_M2_NO_PARTICLES=1`, `WOWEE_M2_NO_RIBBONS=1`) | `-10.6%` | Skips particle/ribbon CPU updates. |

MSAA (`antialiasing=0..2`) is within measurement noise on discrete GPUs; `grass_enabled=1` adds `9..12 ms` p95 main-thread slice spikes and should stay `0` for high-speed runs.

---

## 4. Recommended Max-Gamespeed Configurations

Place `settings.cfg`, `cvars.cfg`, and `addons.cfg` inside an isolated `WOWEE_CONFIG_ROOT` directory so live user preferences are untouched.

### Profile A: Visual RL Rollouts (`640x360`, `frames(180)` + `state(60)`)

Keeps legible UI, world geometry, character animations, `320x180` frame capture, and 3D scene picks.

`env.sh`:
```sh
export SDL_AUDIODRIVER=dummy
export WOWEE_SKIP_SHADOWS=1
export WOWEE_PREVIEW_MSAA=1
export WOWEE_NO_PRESENT=1
```

`addons.cfg`:
```ini
MangAdmin=0
```

`settings.cfg` overrides:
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

`cvars.cfg` overrides:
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

### Profile B: Non-Visual Simulation / Evaluation (`320x180`, `render=False`, `state(60)`)

Uses the same `addons.cfg`, `cvars.cfg`, and `settings.cfg` with `resolution_width=320`, `resolution_height=180`, stepped with `render=False` (`dt_ms=50` or `100`), plus:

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

## 5. Multi-Client Scaling (`N = 1..16`)

Measured on AMD Ryzen 9 9950X3D (16 cores / 32 threads, `89 GiB` RAM) + NVIDIA RTX PRO 6000 Blackwell (`96 GB` VRAM) in dense Stranglethorn Vale (`WoWee_20261128_220938.wsr`) with all `N` clients synchronized across a barrier (`_experiments/20261203T202456Z.multi_client_gamespeed_scaling/`):

### Visual RL (`Profile A`, `frames(180)`, `state(60)`, `render_every=3`)

| `N` Clients | `ms/step` | Steps/s per Client | Total Steps/s | `@ 16 ms/step` (per / **total**) | `@ 50 ms/step` (per / **total**) | Scaling Efficiency | RAM / Client | VRAM / Client | GPU Util |
| ---: | ---: | ---: | ---: | --- | --- | ---: | ---: | ---: | ---: |
| 1 | `2.95` | `338.2` | `338.2` | `5.41x` / **`5.41x`** | `16.9x` / **`16.9x`** | `100%` | `1248 MiB` | `879 MiB` | `11%` |
| 2 | `3.18` | `313.7` | `627.4` | `5.02x` / **`10.04x`** | `15.7x` / **`31.4x`** | `95%` | `1261 MiB` | `934 MiB` | `12%` |
| 4 | `4.15` | `240.8` | `963.1` | `3.85x` / **`15.41x`** | `12.0x` / **`48.2x`** | `73%` | `1257 MiB` | `894 MiB` | `17%` |
| 8 | `4.14` | `241.6` | `1932.5` | `3.87x` / **`30.92x`** | `12.1x` / **`96.6x`** | `71%` | `1236 MiB` | `904 MiB` | `20%` |
| 12 | `5.59` | `178.8` | `2146.1` | `2.86x` / **`34.34x`** | `8.9x` / **`107.3x`** | `54%` | `1250 MiB` | `905 MiB` | `23%` |
| 16 | `6.90` | `144.8` | `2316.2` | `2.32x` / **`37.06x`** | `7.2x` / **`115.8x`** | `44%` | `1245 MiB` | `906 MiB` | `25%` |

*(Drawing every step, `render_every=1` at `dt_ms=50`: `N=1` `5.03x`, `N=4` `18.42x`, `N=8` `33.09x`, `N=16` `49.54x` total realtime.)*

### Non-Visual Sim / Eval (`Profile B`, `render=False`, `state(60)`, `dt_ms=50`)

| `N` Clients | `ms/step` | Steps/s per Client | Total Steps/s | Per-Client `x RT` | **Total `x RT`** | Scaling Efficiency | RAM / Client | VRAM / Client | GPU Util |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | `2.52` | `395.9` | `395.9` | `19.79x` | **`19.79x`** | `100%` | `1175 MiB` | `906 MiB` | `10%` |
| 4 | `2.89` | `345.1` | `1380.3` | `17.25x` | **`69.02x`** | `87%` | `1163 MiB` | `903 MiB` | `12%` |
| 8 | `3.04` | `329.0` | `2631.7` | `16.45x` | **`131.58x`** | `83%` | `1168 MiB` | `904 MiB` | `13%` |
| 16 | `4.13` | `242.0` | `3872.6` | `12.10x` | **`193.63x`** | `61%` | `1160 MiB` | `904 MiB` | `17%` |

### Scaling Rules
- **CPU cores & L3 cache govern throughput**: `N = 1..8` (`2` physical cores per client on 16C/32T) holds `71%..83%` per-client efficiency; `N = 8..16` shares SMT threads and L3 cache (`44%..61%` efficiency) while still raising aggregate throughput to its peak around `N = 16`.
- **Memory footprint per client**: `~1.16..1.26 GiB` host RSS and `~904 MiB` GPU VRAM (`24 GB` GPUs fit ~`16..20` clients alongside a PyTorch policy server; `96 GB` GPUs fit `> 80`).
- **Worker thread counts**: keep default worker pools for `N <= 8` (`+15%` faster on drawn frames at `N = 8`); set `WOWEE_M2_ANIM_THREADS=1 WOWEE_CHAR_ANIM_THREADS=1 WOWEE_WMO_CULL_THREADS=1` when `N >= 16` (`1` physical core per client).
- **Live `mangosd` rollout workers**: use `N = 8..12` on 16 cores so per-worker `mangosd` world servers and GPU policy inference retain dedicated CPU headroom; use `N = 12..16` for offline `.wsr` export/replay.

---

## 6. Gotchas

1. **Do not change window size or `addons.cfg` when replaying an existing `.wsr` (`src/core/session_setup.cpp`, [session-replay.md](session-replay.md))**:
   `.wsr` files record mouse motion and clicks in **raw window pixels** (`SDL_EVENT_MOUSE_BUTTON_DOWN` `x, y`), and clicks/`Escape` depend on which addon windows are open. Replaying a `1280x720` recording at `640x360` or with `MangAdmin=0` makes recorded clicks miss UI buttons or deselect targets. For fast playback of existing `1280x720` `.wsr` files, keep `1280x720` and the recorded `addons.cfg`, and apply setup-safe speedups (`WOWEE_NO_PRESENT=1`, `WOWEE_SKIP_SHADOWS=1`, `WOWEE_DRAW_EVERY=4`, `SDL_AUDIODRIVER=dummy`, `ground_clutter_density=0`, `view_distance=177`, `shadows=0`, `sound_muted=1`).
2. **`view_distance=177` keeps the same `2`-tile collision radius as `477`**:
   `Renderer::getTerrainLoadRadius()` (`src/rendering/renderer.cpp`) computes `clamp(ceil(viewDistance / 533.33) + 1, 2, 6)`. Both `177` and `477` load `2` ADT tiles (`> 1,066 yd`) of terrain and WMO collision around the player.
3. **Stepped `.wsr` replay uses recorded `deltaNs`, ignoring `step.dt_ms`**:
   When `WOWEE_SESSION_REPLAY` is active, `SessionReplay::beginFrame` (`src/core/session_replay.cpp`) returns each recorded frame's `deltaNs` so physics and input match the recording. `dt_ms=50` / `100` speedup applies to live server rollouts.
4. **`SDL_AUDIODRIVER=dummy` alone does not disable CPU audio updates**:
   Set `sound_muted=1` (`settings.cfg`) and `sound_enableallsound=0` (`cvars.cfg`) as well, otherwise `AudioCoordinator` continues running per-tick zone and liquid proximity queries (`~16%` tick overhead).
5. **`agentLink/state` scene picks dominate once rendering is off**:
   In `Profile B` (`render=False`), `agentLink/state` (`state_radius=60`) takes `0.6..1.5 ms` of a `2.5 ms` tick. Reduce `state_radius` or pass `picks=[]` when 3D scene picks are not needed.
