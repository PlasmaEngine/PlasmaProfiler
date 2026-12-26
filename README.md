# Plasma Profiler

A standalone frame profiler for C++ games and engines, by Plasma Technology.

Plasma Profiler is independent of PlasmaEngine2: it has its own codebase, release cycle and wire protocol specification. Any engine (Unreal, Unity, Godot or a custom C++ engine) instruments itself with the client SDK and streams captures to the viewer, or writes `.plprof` capture files.

## Layout

| Folder | What |
|---|---|
| `Code/SDK` | client SDK: `plasma_profiler.h` + `plasma_profiler.c`, C99, no dependencies, MIT licensed; optional header-only GPU timers `plasma_profiler_d3d12.h` and `plasma_profiler_vulkan.h` |
| `Code/Capture` | `pprf` C++20 library: codec, capture model, statistics, digest, diff, Chrome trace and CSV export |
| `Code/Tools/PlasmaProfilerCli` | `plasmaprof`, the headless capture tool |
| `Code/Viewer` | `PlasmaProfiler`, the desktop viewer: opens `.plprof` captures and connects to a running application |
| `External/PlasmaUI` | PlasmaUI, the UI library the viewer is built on (git submodule) |
| `External/zstd` | Pinned zstd sources built by PlasmaBuild for the capture library, CLI, viewer and tests |
| `Code/Samples/SdkSample` | a plain C program instrumented with the SDK, with memory categories and a simulated GPU |
| `Code/Samples/GpuSampleD3D12` | a plain Direct3D 12 app timed with `plasma_profiler_d3d12.h`: two graphics passes, async compute and a copy queue |
| `Code/Samples/GpuSampleVulkan` | the same scene in Vulkan, offscreen, timed with `plasma_profiler_vulkan.h`; needs the [Vulkan SDK](https://vulkan.lunarg.com) (`VULKAN_SDK`), and is skipped with the reason without it |
| `Code/Tests/CaptureTest` | golden vectors, codec, analysis and SDK tests |

## Building

Requires [PlasmaBuild](https://github.com/PlasmaEngine/PlasmaBuild) on `PATH` and MSVC with C++20 (Windows 10/11 SDK). Clone with `--recurse-submodules` or run `git submodule update --init`. The capture library requires `External/zstd` and the viewer also needs PlasmaUI. The C SDK remains independent of both.

```powershell
plasmabuild build PlasmaProfilerCli
plasmabuild build SdkSample
plasmabuild build CaptureTest
plasmabuild build PlasmaProfilerViewer
Binaries/Windows_Development/CaptureTest.exe
```

To build and check everything in one go, run `Tools/verify.ps1`. It builds every target, runs `CaptureTest`, runs `SdkSample` and every `plasmaprof` command on its capture, runs the GPU samples and checks that their queues overlap, takes viewer snapshots of every page, checks that Stop capture stops a live application from sending, and under WSL (when it is installed) compiles the SDK at `-std=c99 -Wall -Wextra -pedantic -Werror` and builds and runs `GpuSampleVulkan` with gcc and clang. It ends with one pass/fail summary and exits with 1 when a step failed; logs and snapshots go to `Output/Verify`.

```powershell
powershell -NoProfile -File Tools/verify.ps1 [-PlasmaBuild <plasmabuild.exe>] [-Configuration Development|Release] [-SkipBuild] [-SkipLinux] [-Distro <wsl distribution>]
powershell -NoProfile -File Tools/benchmark-capture.ps1 -Capture <capture.plprof> [-Configuration Development|Release]
```

`CaptureTest` also reads captures from another PPRF producer, such as PlasmaEngine2, when `PPRF_EXTERNAL_CAPTURES` lists their paths (separated by `;`). Keep such captures out of the repository.

## Instrumenting an application

Add `Code/SDK/include/plasma_profiler.h` and `Code/SDK/src/plasma_profiler.c` to the build (on Windows, link `ws2_32.lib`).

```cpp
#include <plasma_profiler.h>

plp_config config;
plp_config_defaults(&config);
config.app_name = "MyGame";
config.capture_path = "MyGame.plprof"; // optional; live viewers connect to port 8086
plp_init(&config);

while (running)
{
  PLP_FRAME();
  PLP_SCOPE("Update"); // C++: ends with the enclosing block
  Update();
  PLP_COUNTER("Entities", entityCount);
}

plp_shutdown();
```

To preserve an existing capture, pass a temporary sibling path to `plp_init`. Replace the destination only if both `plp_init` and `plp_shutdown_checked()` return zero. Use the checked call in place of `plp_shutdown()` to detect write, flush and close errors.

In C, use `PLP_SCOPE_BEGIN("Name")` / `PLP_SCOPE_END()`. Define `PLP_ENABLED=0` to compile all macros away.

### GPU passes

With Direct3D 12 or Vulkan and no GPU timer of your own, include the helper for your API next to `plasma_profiler.h` and create one context per queue. It writes timestamp queries around each pass, reads them back a few frames later and calibrates the GPU clock against the CPU clock:

```cpp
#include <plasma_profiler_d3d12.h> // or plasma_profiler_vulkan.h

plp_d3d12_desc desc;
plp_d3d12_desc_defaults(&desc);
desc.device = device;
desc.queue = graphicsQueue;
desc.kind = PLP_GPU_GRAPHICS;          // PLP_GPU_COMPUTE, PLP_GPU_COPY
plp_d3d12* gpu = plp_d3d12_create(&desc);

PLP_FRAME();
plp_d3d12_new_frame(gpu);
uint32_t pass = plp_d3d12_begin(gpu, list, "Shadow maps");
...                                     // record the pass
plp_d3d12_end(gpu, list, pass);
plp_d3d12_resolve(gpu, list);           // in the frame's last list on this queue
```

The Vulkan helper works the same way with `plp_vulkan_new_frame(gpu, cmd)` as the first command of the frame. It calibrates with `VK_KHR_calibrated_timestamps` or `VK_EXT_calibrated_timestamps` when the device has one enabled (`desc.calibrated_timestamps`), and otherwise with a host sync every few seconds. A transfer-only queue needs `hostQueryReset` enabled (`desc.host_query_reset`).

An engine with its own timestamp queries reports them directly: `plp_gpu_calibrate(cpu_us, gpu_ticks, ticks_per_second)` once in a while, then `plp_gpu_pass(queue, "Name", begin_ticks, end_ticks, 0)` and optionally `plp_gpu_pass_counts(draws, dispatches, barriers)` for each pass. Wrap the passes of an earlier frame in `plp_gpu_frame(frame_index)` / `plp_gpu_frame(0)`, with the index `plp_frame_index()` returned when that frame was recorded. A frame's GPU time is how long at least one queue was busy, so async compute does not add to it.

### Memory

Name categories once, then report from your allocators:

```cpp
uint32_t meshes = plp_memory_category("Meshes", "Renderer"); // a child of "Renderer"
plp_memory_alloc(meshes, bytes);   // in the allocator
plp_memory_free(meshes, bytes);
PLP_MEMORY("Audio", audioBytes);   // or set a category's total directly
PLP_GPU_MEMORY("Textures", textureBytes);
```

An engine whose allocators keep their own statistics reports them once per frame instead of hooking every allocation: `plp_memory_stats(category, bytes, peak_bytes, allocs, frees)`.

The SDK sends one memory sample per frame, with what each category and its children hold, their peaks and their allocation counts. A live viewer receives it at the Full detail level; the capture file always has it.

### Hitches

A frame whose CPU time is more than twice `config.frame_budget_ms` is a hitch. The SDK names the main-thread scopes that took much longer than usual in it, and `plasmaprof digest` and the viewer's Hitches page list them.

## Viewer

```text
PlasmaProfiler [capture.plprof] [--demo] [--connect host[:port]]
```

`PlasmaProfiler.exe` (Windows, DirectX 12) opens a capture, or connects to an application that runs the SDK on port 8086. Without arguments it shows a start screen with recent captures and the connect field; `--demo` opens a built-in sample capture.

- **Frame ribbon and budget ledger** stay on top of every page: one bar per frame against the budget, and what the main thread spent the selected frames on. Click or drag in the ribbon to pick frames. The budget comes from the application and can be changed in the viewer.
- **Pages**: timeline (threads and GPU queues), scopes (list and call tree), GPU passes, counters, samples (hot functions and hot objects), markers, hitches, memory, leaks, and compare against a baseline capture.
- **Live**: choose the detail level, pause the view while the capture goes on, add bookmarks, and stop capturing. Stopping keeps everything received so far on screen and stops the viewer's memory from growing; start again at any time.
- `Ctrl+K` searches every command.
- Drop one `.plprof` file or press `Ctrl+O`. Close a live session before dropping a capture. A failed import keeps the current capture open.
- `Ctrl+S` writes v2. `Ctrl+Shift+S` saves a smaller, checksummed zstd capture for v3 readers. Both commands save the viewer's decoded model. Use CLI repack to preserve original packet order and unknown extensions.

For automated checks the viewer draws one frame without a window: `--snapshot <out.bmp>` together with `--size WxH`, `--page 0-9`, `--select first[-last]`, `--scope <name>`, `--click x,y` and `--drag x0,y0,x1,y1`.

## Command-line tool

```text
plasmaprof info <capture.plprof>
plasmaprof repack <input.plprof> <output.plprof> <v2|v3|zstd>
plasmaprof digest <capture.plprof> [-o <out.md>] [--top <n>]
plasmaprof diff <base.plprof> <test.plprof> [-o <out.md>] [--fail-pct <percent>] [--min-delta-ms <ms>]
plasmaprof export-chrome <capture.plprof> <out.json>
plasmaprof export-csv <capture.plprof> <out.csv>
```

`diff --fail-pct` exits with code 1 when the p95 frame time or any scope regressed by more than the given percentage, for CI gates.

`repack` validates the packet stream and changes only the file envelope. Use distinct paths. Format `v3` is raw and `zstd` is compressed v3. Both support up to 512 MiB of decoded packets. SDK recordings and default saves remain raw v2. All three formats and TCP carry version 2 packets. The [file and Hello contract](Documentation/pprf-v3.html) describes the extensions and limits.
