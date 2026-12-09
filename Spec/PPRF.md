# PPRF wire protocol and `.plprof` capture format

Version: **2** (the version PlasmaEngine2 sends today; every capture written by its profiler is version 2).

PPRF is the only contract between Plasma Profiler and an instrumented application. The same packet stream is sent live over a connection and stored in `.plprof` capture files. This document is the source of truth: the SDK, the capture library and every engine integration (PlasmaEngine2 included) follow it, and the golden vectors in `Tests/Golden` check them against it.

## Encoding

| Type | Encoding |
|---|---|
| `u8`, `u16`, `u32`, `u64` | fixed size, little-endian |
| `f32`, `f64` | IEEE 754, little-endian |
| `var` | unsigned LEB128, at most 10 bytes (64 bits). A field documented as `var32` must decode to a value `<= 0xFFFFFFFF` |
| `string` | `var` byte length, then UTF-8 bytes, no terminator |
| `uuid` | `u64` low, then `u64` high |

## Packets

Every packet is an 8 byte header followed by `payloadSize` bytes of payload.

| Offset | Field | Type | Meaning |
|---|---|---|---|
| 0 | `type` | `u8` | packet type, see below |
| 1 | `version` | `u8` | `2` |
| 2 | `flags` | `u16` | per-type flags; only `Frame` uses them |
| 4 | `payloadSize` | `u32` | payload bytes after the header |

Decoders:

- stop at a trailing partial packet and resume when more bytes arrive (a stream may be split anywhere);
- reject a packet whose `version` is not `2`;
- reject a payload that is shorter than its fields, or whose element count cannot fit into the remaining payload;
- pass packets of unknown type to the application untouched (they are skipped, not an error).

## Ids and time

- **String ids** are assigned by the producer, start at 1 and are stable for the session. Id 0 means "no string". A `Strings` packet defines ids before any packet that uses them.
- **Thread ids** are the producer's OS thread ids.
- **Times** are microseconds on the producer's monotonic clock. `Frame.beginUs`, `Memory.timeUs` and `Marker.timeUs` are absolute; scope, GPU pass and sample times are deltas from the begin of their frame.
- **Frame indices** increase by one per frame. A frame's data may arrive in several packets, in any order, after its `Frame` packet or before it.

## Packet types

Engine to viewer: 1 to 18. Viewer to engine (control): 64 to 73.

### 1 Hello

First packet of every stream and capture.

| Field | Type | Meaning |
|---|---|---|
| processId | `var32` | |
| appName | `string` | |
| platform | `string` | e.g. `Windows` |
| qpcFrequency | `var` | ticks per second of the producer's clock; informational |
| frameBudgetMs | `f64` | target frame time |
| discardThresholdMs | `f32` | scopes shorter than this were not recorded |
| firstFrameIndex | `var` | |
| gpuCount | `u8` | |
| detail | `u8` | `Detail` the stream was produced at |

### 2 Goodbye

Empty. The producer is shutting down.

### 3 Strings

`var` count, then per entry: `id var32`, `text string`.

### 4 Threads

`var` count, then per entry: `threadId var`, `nameId var32`, `kind u8` (`ThreadKind`), `alive u8` (0 or 1).

### 5 Frame

Header `flags` holds `FrameFlags`. Payload: `frameIndex var`, `beginUs var`, `cpuUs var32`, `gpuUs var32`, `waitUs var32`.

A frame may be sent again with new values (for example once its GPU timings arrive, clearing `GpuPending`); the newest packet wins.

### 6 Scopes

`frameIndex var`, `threadId var`, `var` count, then per scope record:

| Field | Type | Meaning |
|---|---|---|
| nameId | `var32` | |
| beginDeltaUs | `var32` | from frame begin |
| durationUs | `var32` | |
| depth | `u8` | nesting depth, 0 = outermost, clamped to 255 |
| flags | `u8` | `ScopeFlags` |
| objectId | `var32` | only present when `flags` has `Deep` |

Records of one thread are sorted by begin time.

### 7 Gpu

`frameIndex var`, `gpuIndex u8`, `var` count, then per pass: `nameId var32`, `occurrence var32` (n-th pass of this name in the frame), `queue u8` (`GpuQueue`), `beginDeltaUs var32`, `durationUs var32`, `cpuRecordUs var32`, `draws var32`, `dispatches var32`, `barriers var32`, `flags u8` (`GpuPassFlags`).

### 8 Counters

`frameIndex var`, `var` count, then per value: `counterId var32` (a string id), `value f64`.

### 9 Memory

`timeUs var`, `frameIndex var`, `generation var32`, `var` allocator count, then per allocator: `nameId var32`, `parentNameId var32`, `liveBytes var`, `peakBytes var`, `allocs var` (cumulative), `frees var` (cumulative), `liveAllocations var`, `allocatorId var32`, `parentAllocatorId var32` (0 = none); then `var` GPU category count, then per category: `categoryId var32`, `bytes var`.

### 10 Marker

`frameIndex var`, `timeUs var`, `category u8` (`MarkerCategory`), `textId var32`.

### 11 Hitch

`frameIndex var`, `frameMs f32`, then exactly 3 culprits of `nameId var32`, `ms f32`, `medianMs f32`; then `stallStackId var32` (0 = none).

### 12 Stacks

`var` count, then per stack: `id var32`, `var` address count, `address var` each (innermost first).

### 13 Samples

`frameIndex var`, `threadId var`, `var` count, then per sample: `timeDeltaUs var32`, `activeScopeNameId var32`, `stackId var32`.

### 14 Modules

`var` count, then per module: `nameId var32`, `base var`, `size var`, `pdbGuid uuid`, `pdbAge var32`, `pdbNameId var32`.

### 15 Symbols

`var` count, then per symbol: `address var`, `functionId var32`, `fileId var32`, `line var32`.

### 16 Objects

`var` count, then per object: `objectId var32`, `nameId var32`, `guid uuid`.

### 17 LeakReport

`sessionId var32`, `firstGeneration var32`, `lastGeneration var32`, `cycles u8`, `var` row count, then per row: `kind u8` (`LeakKind`), `nameId var32`, `allocatorNameId var32`, `stackId var32`, `var` count + `count var32` each, `var` count + `bytes var` each, `verdict u8` (`LeakVerdict`).

### 18 DeepStatus

`scopes u8`, `sampleRateHz var32`, `framesLeft var32`, `measuredCostMs f32`.

### 64 Subscribe

`detail u8`, `threadMask u8` (`ThreadMask`), `maxKBPerFrame var32`, `counterFilter string`.

### 65 Unsubscribe

Empty.

### 66 SetThreshold

`ms f32`.

### 67 RequestRange

`firstFrame var`, `lastFrame var`.

### 68 Bookmark

`text string`, `category u8`.

### 69 SetDeep

`scopes u8`, `sampleRateHz var32`, `threadMask u8`, `frames var32`.

### 70 Resolve

`var` count, `address var` each.

### 71 ResolveObjects

`var` count, `objectId var32` each.

### 72 LeakMark

`label string`.

### 73 LeakCycle

`action u8` (`LeakCycleAction`), `cycles u8`, `settleFrames var32`, `captureStacks u8`, `custom string`.

## Enumerations

| Enum | Values |
|---|---|
| Detail | 0 Summary, 1 Frame, 2 Full, 3 Deep |
| ThreadKind | 0 Main, 1 Worker, 2 Loading, 3 Other, 4 Editor, 5 Gpu |
| ThreadMask (bits) | 1 Main, 2 Workers, 4 Loading, 8 Other, 0xFF All |
| FrameFlags (bits) | 1 Straddle, 2 GpuPending, 4 Hitch, 8 LostScopes, 16 Truncated, 32 DeepData |
| ScopeFlags (bits) | 1 Straddle (began before this frame), 2 Deep (has objectId), 4 ListSection |
| GpuPassFlags (bits) | 1 NoGpuTiming, 2 ViewScope (encloses the passes of one view) |
| GpuQueue | 0 Graphics, 1 Compute, 2 Transfer |
| MarkerCategory | 0 User, 1 Scene, 2 Play, 3 Asset, 4 Shader, 5 HotReload, 6 GC, 7 Stream, 8 Leak |
| LeakKind | 0 Heap, 1 Resource, 2 GpuObject, 3 WorldObject, 4 Managed, 5 Exit |
| LeakVerdict | 0 Leak, 1 Cache, 2 Init, 3 Transient, 4 Suppressed |
| LeakCycleAction | 0 PlayStop, 1 ReopenScene, 2 StreamLevel, 3 Custom |

## `.plprof` capture files

| Offset | Field | Type |
|---|---|---|
| 0 | magic | `u32` `0x46525050` (the bytes `PPRF`) |
| 4 | version | `u32` `2` |
| 8 | packets | packet stream until end of file, starting with `Hello` |

A capture is self-contained: it holds the `Strings`, `Threads`, `Modules`, `Stacks`, `Symbols` and `Objects` its frames refer to.

## Live transport

The SDK listens on TCP (default port 8086). After a viewer connects, the producer sends `Hello`, `Threads` and a `Strings` snapshot, then the packet stream; the viewer may send control packets on the same connection. Packets are self-delimiting, so the TCP stream carries them back to back with no extra framing.

PlasmaEngine2 currently carries the same packets inside its ENet telemetry channel instead of plain TCP.

## Planned for version 3

Not implemented yet. Version 3 adds optional Zstd compression of the packet stream, a `MachineInfo` packet (CPU, RAM, GPU, display refresh, power state) and explicit `FrameScope` / `ViewScope` / `ThreadKind` flags in place of name heuristics. Version 3 readers will keep reading version 2 captures.
