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
#define PLP_SDK_VERSION_STRING "0.2.0"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum plp_thread_kind
{
  PLP_THREAD_MAIN = 0,
  PLP_THREAD_WORKER = 1,
  PLP_THREAD_LOADING = 2,
  PLP_THREAD_OTHER = 3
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

   A connected viewer controls what it is sent, never what goes to the capture file:
   - Stop capture (Unsubscribe) stops sending frames and markers until Start capture (Subscribe);
   - the detail level gates scopes: Summary sends none, Frame the top PLP_FRAME_DETAIL_DEPTH levels, Full and Deep all;
   - the thread mask leaves out the scopes of thread kinds it does not name;
   - the threshold leaves out shorter scopes (this one applies to the file as well). */
int plp_init(const plp_config* config);

#define PLP_FRAME_DETAIL_DEPTH 4

/* Writes the last frame, closes the capture file and the server. */
void plp_shutdown(void);

/* Marks the start of a new frame. Call once per frame from one thread, usually the main thread. */
void plp_frame(void);

/* Returns a stable id for a string. The text is copied. Ids are cheap to cache in a static variable. */
uint32_t plp_string(const char* text);

/* Names the calling thread. */
void plp_set_thread_name(const char* name, plp_thread_kind kind);

/* Opens and closes a scope on the calling thread. Scopes nest; ends must match begins on the same thread. */
void plp_scope_begin(uint32_t name_id);
void plp_scope_end(void);

/* Sets a counter for the current frame (last value in a frame wins). */
void plp_counter(const char* name, double value);

/* Adds a marker at the current time, e.g. "Level loaded". */
void plp_marker(plp_marker_category category, const char* text);

/* 1 while a viewer is connected. */
int plp_is_connected(void);

typedef struct plp_stats
{
  uint64_t frames_sent;     /* frames encoded since plp_init */
  uint64_t frames_dropped;  /* frames a slow viewer did not receive (they are still in the capture file) */
  uint64_t scopes_sent;
  uint64_t scopes_overflow; /* scopes deeper than 255 levels, which are ignored */
  uint64_t bytes_written;   /* bytes written to the capture file */
  uint64_t bytes_sent;      /* bytes sent to live viewers */
  uint16_t listen_port;     /* the port the live server is bound to; 0 without a server */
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
#  define PLP_SCOPE_BEGIN(name)
#  define PLP_SCOPE_END()
#  define PLP_SCOPE(name)

#endif

#endif /* PLASMA_PROFILER_H */
