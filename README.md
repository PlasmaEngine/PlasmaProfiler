# Plasma Profiler

A standalone frame profiler for C++ games and engines, by Plasma Technology.

Plasma Profiler is independent of PlasmaEngine2: it has its own codebase, release cycle and wire protocol specification. Any engine (Unreal, Unity, Godot or a custom C++ engine) instruments itself with the client SDK and streams captures to the viewer, or writes `.plprof` capture files.

## Layout

| Folder | What |
|---|---|
| `Code/SDK` | client SDK: `plasma_profiler.h` + `plasma_profiler.c`, C99, no dependencies, MIT licensed |
| `Code/Capture` | `pprf` C++20 library: codec, capture model, statistics, digest, diff, Chrome trace and CSV export |
| `Code/Tools/PlasmaProfilerCli` | `plasmaprof`, the headless capture tool |
| `Code/Viewer` | `PlasmaProfiler`, the desktop viewer: opens `.plprof` captures and connects to a running application |
| `External/PlasmaUI` | PlasmaUI, the UI library the viewer is built on (git submodule) |
| `Code/Samples/SdkSample` | a plain C program instrumented with the SDK |
| `Code/Tests/CaptureTest` | golden vectors, codec, analysis and SDK tests |

## Building

Requires [PlasmaBuild](https://github.com/PlasmaEngine/PlasmaBuild) on `PATH` and MSVC with C++20 (Windows 10/11 SDK). The viewer also needs the PlasmaUI submodule: clone with `--recurse-submodules`, or run `git submodule update --init` afterwards.

```powershell
plasmabuild build PlasmaProfilerCli
plasmabuild build SdkSample
plasmabuild build CaptureTest
plasmabuild build PlasmaProfilerViewer
Binaries/Windows_Development/CaptureTest.exe
```

To build and check everything in one go, run `Tools/verify.ps1`. It builds every target, runs `CaptureTest`, runs `SdkSample` and every `plasmaprof` command on its capture, takes a viewer snapshot of every page, checks that Stop capture stops a live application from sending, and compiles the SDK at `-std=c99 -Wall -Wextra -pedantic -Werror` with gcc and clang under WSL when it is installed. It ends with one pass/fail summary and exits with 1 when a step failed; logs and snapshots go to `Output/Verify`.

```powershell
powershell -NoProfile -File Tools/verify.ps1 [-PlasmaBuild <plasmabuild.exe>] [-SkipBuild] [-SkipLinux] [-Distro <wsl distribution>]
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

In C, use `PLP_SCOPE_BEGIN("Name")` / `PLP_SCOPE_END()`. Define `PLP_ENABLED=0` to compile all macros away.

## Viewer

```text
PlasmaProfiler [capture.plprof] [--demo] [--connect host[:port]]
```

`PlasmaProfiler.exe` (Windows, DirectX 12) opens a capture, or connects to an application that runs the SDK on port 8086. Without arguments it shows a start screen with recent captures and the connect field; `--demo` opens a built-in sample capture.

- **Frame ribbon and budget ledger** stay on top of every page: one bar per frame against the budget, and what the main thread spent the selected frames on. Click or drag in the ribbon to pick frames. The budget comes from the application and can be changed in the viewer.
- **Pages**: timeline (threads and GPU queues), scopes (list and call tree), GPU passes, counters, samples (hot functions and hot objects), markers, hitches, memory, leaks, and compare against a baseline capture.
- **Live**: choose the detail level, pause the view while the capture goes on, add bookmarks, and stop capturing. Stopping keeps everything received so far on screen and stops the viewer's memory from growing; start again at any time.
- `Ctrl+K` searches every command.

For automated checks the viewer draws one frame without a window: `--snapshot <out.bmp>` together with `--size WxH`, `--page 0-9`, `--select first[-last]`, `--scope <name>`, `--click x,y` and `--drag x0,y0,x1,y1`.

## Command-line tool

```text
plasmaprof info <capture.plprof>
plasmaprof digest <capture.plprof> [-o <out.md>] [--top <n>]
plasmaprof diff <base.plprof> <test.plprof> [-o <out.md>] [--fail-pct <percent>] [--min-delta-ms <ms>]
plasmaprof export-chrome <capture.plprof> <out.json>
plasmaprof export-csv <capture.plprof> <out.csv>
```

`diff --fail-pct` exits with code 1 when the p95 frame time or any scope regressed by more than the given percentage, for CI gates.
