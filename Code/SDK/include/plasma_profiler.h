/*
 * Plasma Profiler client SDK
 *
 * Instruments a C or C++ application and streams PPRF profiling data (Spec/PPRF.md) to the Plasma Profiler viewer
 * over TCP, to a .plprof capture file, or both. Two files, C99, no dependencies besides the OS.
 *
 *   plp_config config;
 *   plp_config_defaults(&config);
 *   config.app_name = "MyGame";
 *   config.capture_path = "MyGame.plprof"; // optional
 *   plp_init(&config);
 *
 *   while (running)
 *   {
 *     PLP_FRAME();
 *     { PLP_SCOPE("Update"); Update(); }  // C++
 *     PLP_SCOPE_BEGIN("Render"); Render(); PLP_SCOPE_END(); // C
 *   }
 *
 *   plp_shutdown();
 *
 * GPU timing, memory and hitches need no extra files: any engine with its own GPU timer reports passes with plp_gpu_pass.
 * The optional helper headers plasma_profiler_d3d12.h and plasma_profiler_vulkan.h time passes with timestamp queries
 * for apps that have no timer of their own.
 *
 * Define PLP_ENABLED to 0 to compile every macro to nothing. On Windows, link ws2_32.lib.
 *
 * MIT License, Copyright (c) 2026 Plasma Technology. See SDK/LICENSE.
 */

#ifndef PLASMA_PROFILER_H
#define PLASMA_PROFILER_H

#include <stdint.h>

#ifndef PLP_ENABLED
#  define PLP_ENABLED 1
#endif

#define PLP_DEFAULT_PORT 8086

/* The SDK names itself and its version in Hello, so a viewer knows which live controls it honours. */
#define PLP_SDK_VERSION_STRING "0.3.0"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum plp_thread_kind
{
  PLP_THREAD_MAIN = 0,
  PLP_THREAD_WORKER = 1,
  PLP_THREAD_LOADING = 2,
  PLP_THREAD_OTHER = 3,
  PLP_THREAD_EDITOR = 4, /* both use the Other bit in subscription filters */
  PLP_THREAD_GPU = 5
} plp_thread_kind;

typedef enum plp_marker_category
{
  PLP_MARKER_USER = 0,
  PLP_MARKER_SCENE = 1,
  PLP_MARKER_PLAY = 2,
  PLP_MARKER_ASSET = 3,
  PLP_MARKER_SHADER = 4,
  PLP_MARKER_HOT_RELOAD = 5,
  PLP_MARKER_GC = 6,
  PLP_MARKER_STREAM = 7
} plp_marker_category;

typedef struct plp_config
{
  const char* app_name;        /* shown by the viewer; default "Application" */
  const char* platform;        /* default: the OS name */
  double frame_budget_ms;      /* target frame time; default 16.667 */
  uint16_t listen_port;        /* TCP port for live viewers; 0 = no live server. When it is taken, the next nine ports are
                                  tried; plp_stats.listen_port says which one was bound. Default PLP_DEFAULT_PORT */
  const char* capture_path;    /* .plprof file to write; NULL = no file. Default NULL */
  uint32_t min_scope_us;       /* scopes shorter than this are not sent; default 0 (send all) */
  uint32_t max_outbox_bytes;   /* live data queued for a slow viewer before frames are dropped; default 64 MB */
} plp_config;

/* Fills 'config' with the defaults listed above. */
void plp_config_defaults(plp_config* config);

/* Starts profiling. The calling thread becomes the main thread. Returns 0 on success, -1 when the capture file cannot be
   created, none of the ten ports from listen_port can be opened, or profiling already runs.
   TCP is unauthenticated. The default listener binds to 127.0.0.1. Only on a trusted
   network, compile the SDK with PLP_ALLOW_REMOTE=1 to restore all-interface binding.

   A connected viewer controls what it is sent, never what goes to the capture file:
   - Stop capture (Unsubscribe) stops sending frames and markers until Start capture (Subscribe);
   - the detail level gates scopes: Summary sends none, Frame the top PLP_FRAME_DETAIL_DEPTH levels, Full and Deep all;
   - the thread mask leaves out the scopes of thread kinds it does not name;
   - the threshold leaves out shorter scopes (this one applies to the file as well). */
int plp_init(const plp_config* config);

#define PLP_FRAME_DETAIL_DEPTH 4

/* Writes the last frame, closes the capture file and the server.
   Use the checked form when publishing a recording. It returns 0 on success, -1 if no session was active or
   any capture file write, flush or close failed. A failed file does not stop live delivery. */
#define PLP_CHECKED_SHUTDOWN 1
int plp_shutdown_checked(void);
void plp_shutdown(void);

/* Marks the start of a new frame. Call once per frame from one thread, usually the main thread. */
void plp_frame(void);

/* Returns a stable id for a string. The text is copied. Ids are cheap to cache in a static variable. */
uint32_t plp_string(const char* text);

/* Names the calling thread. */
void plp_set_thread_name(const char* name, plp_thread_kind kind);

/* Opens and closes a scope on the calling thread. Scopes nest; ends must match begins on the same thread.
   Frame-local segments that began earlier carry Straddle. The frame thread can report its open scopes. Worker
   scopes become visible on completion, in frames still pending at that point. */
void plp_scope_begin(uint32_t name_id);
void plp_scope_end(void);

/* Sets a counter for the current frame (last value in a frame wins). */
void plp_counter(const char* name, double value);

/* Declarative groups. Each metric defines a tab over the same closed set of rows.
   No per-frame strings. Use public static labels, never identifiers or payloads.
   Namespaced id (e.g. "example.work"), title, dimension, rows and metric names
   are 1..40 printable ASCII bytes. Order and names are stable within a revision. */
#define PLP_FRAME_METRICS_VERSION 1
enum { PLP_MAX_GROUPS = 8, PLP_MAX_ROWS = 16, PLP_MAX_METRICS = 4 };
typedef enum { PLP_DELTA_U32 = 1, PLP_GAUGE_F32 = 2 } plp_metric_kind;
typedef enum { PLP_COUNT = 1, PLP_BYTES = 2, PLP_MS = 3, PLP_RATIO = 4 } plp_unit;
/* Optional presentations augment CHART | TABLE. Pick at most one per metric.
   REFERENCE compares a gauge with the next gauge (same unit).
   LANES columns are count gauges, exactly 0 or 1, at most one set per row.
   A row is a stable subject, each column a named state. All zero means idle.
   STACKED adds the rows of this metric at each observed frame. Supply disjoint
   contributions with the same time basis. No implicit rates or interpolation. */
/* HEATMAP displays peak intensity per row and time bucket. Zero is observed,
   missing samples remain gaps. Readers without this hint retain chart/table. */
enum { PLP_CHART = 1, PLP_TABLE = 2, PLP_REFERENCE = 4, PLP_LANES = 8, PLP_STACKED = 16, PLP_HEATMAP = 32, PLP_GRID = 64 };
/* Optional scalar grid transfer function. Keep raw power, display three
   decades below the maximum. This modifier has no meaning on its own. */
enum { PLP_LOG_POWER = 128 };
/* Exact presentation code, not a flag to combine with other hints. The
   final count gauge stores zero for roots or an earlier row's 1-based index.
   Emit rows in preorder. Readers without this hint still show the table. */
enum { PLP_PARENT = 132 };
/* Exact presentation codes, combined only with CHART | TABLE. First gauge
   column only. XY takes presence (0/1), normalized X and Y. LINKS takes
   outgoing row bits (bit zero is row zero) and an activity count. */
#define PLP_RELATIONAL_VIEWS 1
enum { PLP_XY = 136, PLP_LINKS = 144 };
/* A count gauge named by the destination group ID. Zero means no match.
   Other values select a one-based row at the exact same retained frame. */
#define PLP_ROW_LINK 148
/* Adjacent start and duration gauges in producer-local milliseconds.
   Zero duration means no interval. The origin need not be the SDK clock. */
#define PLP_INTERVAL 152
typedef struct {
  const char* name;
  plp_metric_kind kind;
  plp_unit unit;
  uint8_t views;
} plp_metric_desc;
typedef struct {
  const char* id;
  uint32_t revision; /* positive */
  const char* title;
  const char* dimension;
  uint32_t row_count, metric_count;
  const char* rows[PLP_MAX_ROWS];
  plp_metric_desc metrics[PLP_MAX_METRICS];
} plp_group_desc;
typedef union { uint32_t delta; float gauge; } plp_value;
typedef uint64_t plp_group;

/* Copies the descriptor. Returns 0 on invalid input, conflict or capacity.
   Register again after plp_init. A handle lasts until shutdown. */
plp_group plp_register_group(const plp_group_desc* desc);
/* One complete row-major matrix per group per current SDK frame, before plp_frame.
   Gauges are nonnegative, finite and <= 1e12. Returns 1 if staged, 0 if
   rejected or rate limited. Live delivery may still drop under backpressure. */
int plp_group_sample(plp_group group, const plp_value* values, uint32_t count);
/* One gauge, one row. Publishes a peak summary and row-major nonnegative
   scalar field in one admission. Width/height <= 64, total <= 512 cells. */
int plp_group_grid(plp_group group, uint32_t width, uint32_t height, const float* cells, uint32_t count);
uint64_t plp_group_live_drops(void);

/* Adds a marker at the current time, e.g. "Level loaded". */
void plp_marker(plp_marker_category category, const char* text);

/* 1 while a viewer is connected. */
int plp_is_connected(void);

/* ---- time ---- */

/* The SDK's clock in microseconds: QueryPerformanceCounter on Windows, CLOCK_MONOTONIC elsewhere. GPU calibration
   points are given on this clock. */
uint64_t plp_time_us(void);

/* Index of the frame now running (the one the next PLP_FRAME closes). GPU helpers store it with the commands they
   record, so the passes are reported for the frame that recorded them. */
uint64_t plp_frame_index(void);

/* ---- GPU timing ----
   For engines with their own GPU timer: report each pass with its GPU timestamps; the SDK converts them to CPU time with
   the latest calibration point and sends them with the frame they belong to. GPU results arrive a few frames late; the
   frame is sent first, flagged as waiting for GPU timing, and again once its passes are in, with its GPU time: how long
   at least one queue was busy with its passes. Overlap counts once even across separate batches. While the frame
   is retained, repeated pass names use consecutive occurrence numbers in packet order. A batch that exceeds the
   per-frame limit (65536 passes) or the shared history budget is dropped and the frame is marked Truncated. */

typedef enum plp_gpu_queue
{
  PLP_GPU_GRAPHICS = 0,
  PLP_GPU_COMPUTE = 1,
  PLP_GPU_COPY = 2
} plp_gpu_queue;

/* Flags of plp_gpu_pass. */
#define PLP_GPU_PASS_NO_TIMING 1u /* the pass ran but has no GPU time; it is listed, not drawn */
#define PLP_GPU_PASS_VIEW 2u      /* encloses the passes of one view (a camera or a shadow cascade) */

/* Maps GPU timestamps to the SDK clock: 'gpu_ticks' on the GPU clock was 'cpu_us' on plp_time_us(), and the GPU clock
   runs at 'ticks_per_second'. Call it once before the first pass and again every second or so, since the clocks drift.
   The point applies to every queue that has none of its own. */
void plp_gpu_calibrate(uint64_t cpu_us, uint64_t gpu_ticks, uint64_t ticks_per_second);

/* The same for one queue, for GPUs whose queues have clocks of their own (D3D12 calibrates per queue). */
void plp_gpu_calibrate_queue(plp_gpu_queue queue, uint64_t cpu_us, uint64_t gpu_ticks, uint64_t ticks_per_second);

/* Optional: the passes reported next belong to frame 'frame_index' (plp_frame_index() when they were recorded), until
   the next call. Without it, or after plp_gpu_frame(0), a pass belongs to the frame during which it began on the GPU. */
void plp_gpu_frame(uint64_t frame_index);

/* Reports one GPU pass. 'name' is copied; plp_gpu_pass_id takes a plp_string id instead. Passes reported before the
   first calibration point cannot be placed in time and are dropped (plp_stats.gpu_passes_dropped). */
void plp_gpu_pass(plp_gpu_queue queue, const char* name, uint64_t begin_ticks, uint64_t end_ticks, uint32_t flags);
void plp_gpu_pass_id(plp_gpu_queue queue, uint32_t name_id, uint64_t begin_ticks, uint64_t end_ticks, uint32_t flags);

/* Draw, dispatch and barrier counts of the pass reported last. */
void plp_gpu_pass_counts(uint32_t draws, uint32_t dispatches, uint32_t barriers);

/* ---- memory ----
   One Memory packet per frame carries every category: to the capture file always, to a live viewer at the Full and
   Deep detail levels. Categories form a tree; a category's bytes include its children's. */

#define PLP_MAX_MEMORY_CATEGORIES 256
#define PLP_HAS_MEMORY_SAMPLE_LIFETIMES 1

/* Returns a stable category id. Names are local to a parent. A NULL parent selects the root level.
   A named parent resolves to the top-level category or a unique nested category. An unknown parent is
   created at the top level. Returns 0 for an ambiguous parent or a full table. */
uint32_t plp_memory_category(const char* name, const char* parent);

/* Choose the exact parent when two branches share a name. 0 selects the root level. */
uint32_t plp_memory_category_under(const char* name, uint32_t parent_category);

/* Sets a sampled total. Creates a top-level category when needed. Sampled totals, plp_memory_stats and GPU
   inventories expire after the last frame at shutdown. Category handles and hook-based allocations survive.
   Use either sampled totals or allocation hooks for an individual category. */
void plp_memory(const char* category, uint64_t bytes);

/* Allocator hooks: call them from an allocator with a category id from plp_memory_category. Cheap and thread safe;
   they also count allocations and frees, and keep the peak exact even for memory freed between two frames. */
void plp_memory_alloc(uint32_t category, uint64_t bytes);
void plp_memory_free(uint32_t category, uint64_t bytes);

/* For engines whose allocators keep their own statistics: sets what category 'category' (from plp_memory_category)
   holds itself, children excluded: 'bytes' now, the most it ever held ('peak_bytes', 0 = unknown) and its allocation
   and free counts since it was created. Call it once per frame per category instead of the allocator hooks; subtree
   sums work as with the hooks. */
void plp_memory_stats(uint32_t category, uint64_t bytes, uint64_t peak_bytes, uint64_t allocs, uint64_t frees);

/* Stop publishing an externally sampled category until its next update. Its own bytes, peak and counts are
   cleared. A parent of visible children remains in the tree. Hook-owned categories are left untouched. */
void plp_memory_unpublish(uint32_t category);

/* Sets the bytes of a GPU memory category, e.g. "Textures" or "Render targets". */
void plp_gpu_memory(const char* category, uint64_t bytes);

/* Optional memory attribution. Configure outside allocator hooks. Do not also report tracked
   allocations through plp_memory_alloc/free. IDs are nonzero and unique while live.
   All strings are copied. Supply public labels and opaque asset keys only. */
typedef struct plp_memory_site {
  uint64_t key; /* producer-stable module/build + callsite identity, independent of label */
  const char* function;
  const char* file; /* optional basename only */
  uint32_t line;
} plp_memory_site;
uint32_t plp_memory_stack(const plp_memory_site* callers_first, uint32_t depth);
/* Optional declaration before the first tracked allocation. The producer chooses which
   stacks to walk and passes stack 0 for the rest. Track every allocation and free. */
int plp_memory_stack_period(uint32_t one_in);
int plp_track_alloc(uint32_t category, uint64_t id, uint64_t bytes, uint32_t stack, const char* name);
int plp_track_resize(uint64_t id, uint64_t bytes); /* after successful realloc only */
int plp_track_free(uint64_t id);

typedef struct plp_gpu_asset {
  uint64_t backing_id, bytes, resource_id;
  uint32_t version;
  const char *asset_key, *label, *material, *slot, *format;
  uint32_t authored_width, authored_height, streamed_width, streamed_height, first_mip, mip_count;
} plp_gpu_asset;
/* One complete disjoint category at a time. Repeated backing IDs denote the same whole
   allocation. Categories must not overlap. Zero dimensions/count mean unknown. */
int plp_gpu_assets(const char* category, const plp_gpu_asset* rows, uint32_t count);
/* At a quiescent boundary after freeing tracked allocations. Invalidates stack handles. */
int plp_memory_detail_reset(void);

/* ---- statistics ---- */

typedef struct plp_stats
{
  uint64_t frames_sent;     /* frames encoded since plp_init */
  uint64_t frames_dropped;  /* frames a slow viewer did not receive (they are still in the capture file) */
  uint64_t scopes_sent;     /* encoded frame-local scope segments */
  uint64_t scopes_overflow; /* scopes deeper than 255 levels, which are ignored */
  uint64_t bytes_written;   /* bytes written to the capture file */
  uint64_t bytes_sent;      /* bytes sent to live viewers */
  uint16_t listen_port;     /* the port the live server is bound to; 0 without a server */
  uint64_t gpu_passes_sent;
  uint64_t gpu_passes_dropped; /* passes without a calibration point, for frames too old, or past the buffer */
  uint64_t hitches_sent;       /* frames longer than twice the budget, sent as Hitch packets */
  uint64_t memory_packets_sent;
} plp_stats;

void plp_get_stats(plp_stats* out_stats);

#ifdef __cplusplus
} /* extern "C" */
#endif

#if PLP_ENABLED

#  define PLP_CONCAT_INNER(a, b) a##b
#  define PLP_CONCAT(a, b) PLP_CONCAT_INNER(a, b)

#  define PLP_FRAME() plp_frame()
#  define PLP_THREAD_NAME(name, kind) plp_set_thread_name(name, kind)
#  define PLP_COUNTER(name, value) plp_counter(name, (double)(value))
#  define PLP_MARKER(category, text) plp_marker(category, text)
#  define PLP_MEMORY(category, bytes) plp_memory(category, (uint64_t)(bytes))
#  define PLP_GPU_MEMORY(category, bytes) plp_gpu_memory(category, (uint64_t)(bytes))

/* The string id is looked up once per call site and cached. */
#  define PLP_SCOPE_BEGIN(name)                                        \
    do                                                                 \
    {                                                                  \
      static uint32_t plp_scope_id_ = 0;                               \
      if (plp_scope_id_ == 0)                                          \
        plp_scope_id_ = plp_string(name);                              \
      plp_scope_begin(plp_scope_id_);                                  \
    } while (0)

#  define PLP_SCOPE_END() plp_scope_end()

#  ifdef __cplusplus
struct plp_scope_guard
{
  explicit plp_scope_guard(uint32_t name_id) { plp_scope_begin(name_id); }
  ~plp_scope_guard() { plp_scope_end(); }
  plp_scope_guard(const plp_scope_guard&) = delete;
  plp_scope_guard& operator=(const plp_scope_guard&) = delete;
};

/* Scope that ends with the enclosing C++ block. */
#    define PLP_SCOPE(name)                                                                       \
      static const uint32_t PLP_CONCAT(plp_scope_id_, __LINE__) = plp_string(name);              \
      plp_scope_guard PLP_CONCAT(plp_scope_guard_, __LINE__)(PLP_CONCAT(plp_scope_id_, __LINE__))
#  endif

#else

#  define PLP_FRAME()
#  define PLP_THREAD_NAME(name, kind)
#  define PLP_COUNTER(name, value)
#  define PLP_MARKER(category, text)
#  define PLP_MEMORY(category, bytes)
#  define PLP_GPU_MEMORY(category, bytes)
#  define PLP_SCOPE_BEGIN(name)
#  define PLP_SCOPE_END()
#  define PLP_SCOPE(name)

#endif

#endif /* PLASMA_PROFILER_H */
