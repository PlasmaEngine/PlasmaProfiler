# Plasma Profiler

A standalone frame profiler for C++ games and engines, by Plasma Technology.

Plasma Profiler is independent of PlasmaEngine2: it has its own codebase, release cycle and wire protocol specification. Any engine (Unreal, Unity, Godot or a custom C++ engine) instruments itself with the client SDK and streams captures to the viewer, or writes `.plprof` capture files.

## Layout

| Folder | What |
|---|---|
| `Spec/PPRF.md` | the PPRF wire protocol and `.plprof` capture format (version 2, the version PlasmaEngine2 sends) |
| `Code/SDK` | client SDK: `plasma_profiler.h` + `plasma_profiler.c`, C99, no dependencies, MIT licensed |
| `Code/Capture` | `pprf` C++20 library: codec, capture model, statistics, digest, diff, Chrome trace and CSV export |
| `Code/Tools/PlasmaProfilerCli` | `plasmaprof`, the headless capture tool |
| `Code/Samples/SdkSample` | a plain C program instrumented with the SDK |
| `Code/Tests/CaptureTest` | golden vectors, codec, analysis and SDK tests |

The desktop viewer comes later; it will be built on PlasmaUI once PlasmaUI is ready for it.

## Building

Requires [PlasmaBuild](https://github.com/PlasmaEngine/PlasmaBuild) on `PATH` and MSVC with C++20 (Windows 10/11 SDK).

```powershell
plasmabuild build PlasmaProfilerCli
plasmabuild build SdkSample
plasmabuild build CaptureTest
Binaries/Windows_Development/CaptureTest.exe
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

## Command-line tool

```text
plasmaprof info <capture.plprof>
plasmaprof digest <capture.plprof> [-o <out.md>] [--top <n>]
plasmaprof diff <base.plprof> <test.plprof> [-o <out.md>] [--fail-pct <percent>] [--min-delta-ms <ms>]
plasmaprof export-chrome <capture.plprof> <out.json>
plasmaprof export-csv <capture.plprof> <out.csv>
```

`diff --fail-pct` exits with code 1 when the p95 frame time or any scope regressed by more than the given percentage, for CI gates.
