# Plasma Profiler

A standalone frame profiler for C++ games and engines, by Plasma Technology.

Plasma Profiler is independent of PlasmaEngine2: it has its own codebase, release cycle and wire protocol specification. Any engine (Unreal, Unity, Godot or a custom C++ engine) instruments itself with the client SDK and streams captures to the desktop viewer.

## Layout (planned)

- `Spec/` - the `PPRF` wire protocol and `.plprof` capture format, with golden test vectors
- `SDK/` - zero-dependency C/C++ client SDK (MIT), GPU helpers and engine plugins
- `Viewer/` - the desktop viewer, built on PlasmaUI
- `Cli/` - headless capture digest, diff and export tool

Status: planning. Nothing is built yet.
