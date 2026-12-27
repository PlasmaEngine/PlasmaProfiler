/*
 * Plasma Profiler client SDK. MIT License, Copyright (c) 2026 Plasma Technology. See SDK/LICENSE.
 *
 * How it works:
 * - Every thread records finished scopes (name, begin, end, depth) into its own buffer, guarded by a per-thread lock
 *   that only plp_frame() contends for.
 * - plp_frame() closes the current frame and encodes the frame before it. Completed scopes are intersected with
 *   each unsent frame. A continuation starts at zero and carries Straddle. The calling thread also knows its own
 *   open scopes. Other threads publish completed records only, so already sent frames are never reconstructed.
 * - Encoded packets are appended to the capture file and to the outbox of the connected viewer. A server thread
 *   accepts one viewer at a time, sends the outbox and reads control packets.
 * - The viewer's subscription (stopped or not, detail level, thread mask) only changes what it is sent. When it asks
 *   for less than everything, a frame is encoded twice: in full for the file, filtered for the viewer.
 * - GPU passes are converted to CPU time when they are reported and wait in a buffer until their frame has been sent.
 *   Then they go out as Gpu packets, and the frame is sent again with its GPU time; the newest Frame packet wins.
 * - Memory categories live in a fixed table behind their own lock, so allocator hooks never wait for frame encoding.
 *   plp_frame() takes a snapshot of the table, which goes out as one Memory packet with the frame.
 * - A frame longer than twice the budget is a hitch: it is flagged and followed by a Hitch packet that names the main
 *   thread scopes that took the most time above their usual (median) time.
 */

/* Strict -std=c99 hides POSIX: ask for clock_gettime and CLOCK_MONOTONIC (POSIX 2008), syscall (glibc and musl) and
 * pthread_threadid_np (Apple). These must come before the first system header. */
#if !defined(_WIN32)
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  ifndef _DEFAULT_SOURCE
#    define _DEFAULT_SOURCE
#  endif
#  if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#    define _DARWIN_C_SOURCE
#  endif
#endif

#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#  define _CRT_SECURE_NO_WARNINGS
#endif

#include "plasma_profiler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  define PLP_THREAD_LOCAL __declspec(thread)
typedef SRWLOCK plp_lock;
#  define PLP_LOCK_INIT SRWLOCK_INIT
static void plp_lock_acquire(plp_lock* l) { AcquireSRWLockExclusive(l); }
static void plp_lock_release(plp_lock* l) { ReleaseSRWLockExclusive(l); }
typedef SOCKET plp_socket;
#  define PLP_INVALID_SOCKET INVALID_SOCKET
#  define plp_close_socket closesocket
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <pthread.h>
#  include <sys/socket.h>
#  include <time.h>
#  include <unistd.h>
#  if defined(__linux__)
#    include <sys/syscall.h>
#  endif
#  define PLP_THREAD_LOCAL __thread
typedef pthread_mutex_t plp_lock;
#  define PLP_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
static void plp_lock_acquire(plp_lock* l) { pthread_mutex_lock(l); }
static void plp_lock_release(plp_lock* l) { pthread_mutex_unlock(l); }
typedef int plp_socket;
#  define PLP_INVALID_SOCKET (-1)
#  define plp_close_socket close
#endif

/* ---- wire constants (Spec/PPRF.md) ---- */

enum
{
  PPRF_VERSION = 2,
  PPRF_HEADER_SIZE = 8,

  PPRF_HELLO = 1,
  PPRF_GOODBYE = 2,
  PPRF_STRINGS = 3,
  PPRF_THREADS = 4,
  PPRF_FRAME = 5,
  PPRF_SCOPES = 6,
  PPRF_GPU = 7,
  PPRF_COUNTERS = 8,
  PPRF_MEMORY = 9,
  PPRF_MARKER = 10,
  PPRF_HITCH = 11,
  PPRF_GROUP = 19,
  PPRF_SUBSCRIBE = 64,
  PPRF_UNSUBSCRIBE = 65,
  PPRF_SET_THRESHOLD = 66,
  PPRF_BOOKMARK = 68,

  PPRF_DETAIL_SUMMARY = 0,
  PPRF_DETAIL_FRAME = 1,
  PPRF_DETAIL_FULL = 2,
  PPRF_THREAD_MASK_ALL = 0xFF,

  PPRF_FRAME_STRADDLE = 1,
  PPRF_FRAME_GPU_PENDING = 2,
  PPRF_FRAME_HITCH = 4,
  PPRF_FRAME_TRUNCATED = 16,
  PPRF_SCOPE_STRADDLE = 1,

  PLP_MAX_DEPTH = 255,
  PLP_PORT_ATTEMPTS = 10,
  PLP_FRAME_RING = 256,          /* frames remembered for GPU passes that arrive late; older passes are dropped */
  PLP_GPU_SETTLE_FRAMES = 32,    /* a frame this far behind one with GPU results gets none: it stops waiting */
  PLP_MAX_GPU_RECORDS = 65536,   /* pending passes and per-frame limit (16-bit occurrence) */
  PLP_GPU_HISTORY_SLOTS = 1048576, /* at most 32 MiB of interval and occurrence storage across the ring */
  PLP_GPU_QUEUES = 3
};

#define PPRF_FILE_MAGIC 0x46525050u

/* ---- growable byte buffer and PPRF encoding ---- */

typedef struct plp_buffer
{
  uint8_t* data;
  size_t size;
  size_t capacity;
} plp_buffer;

static int plp_reserve(plp_buffer* b, size_t extra)
{
  size_t capacity = b->capacity ? b->capacity : 4096;
  uint8_t* data;

  if (b->size + extra <= b->capacity)
    return 1;

  while (capacity < b->size + extra)
    capacity *= 2;

  data = (uint8_t*)realloc(b->data, capacity);
  if (!data)
    return 0;

  b->data = data;
  b->capacity = capacity;
  return 1;
}

static void plp_bytes(plp_buffer* b, const void* bytes, size_t count)
{
  if (count == 0 || !plp_reserve(b, count))
    return;

  memcpy(b->data + b->size, bytes, count);
  b->size += count;
}

static void plp_u8(plp_buffer* b, uint8_t v)
{
  plp_bytes(b, &v, 1);
}

static void plp_u32(plp_buffer* b, uint32_t v)
{
  uint8_t bytes[4];
  bytes[0] = (uint8_t)v;
  bytes[1] = (uint8_t)(v >> 8);
  bytes[2] = (uint8_t)(v >> 16);
  bytes[3] = (uint8_t)(v >> 24);
  plp_bytes(b, bytes, 4);
}

static void plp_u64(plp_buffer* b, uint64_t v)
{
  plp_u32(b, (uint32_t)v);
  plp_u32(b, (uint32_t)(v >> 32));
}

static void plp_f32(plp_buffer* b, float v)
{
  uint32_t u;
  memcpy(&u, &v, sizeof(u));
  plp_u32(b, u);
}

static void plp_f64(plp_buffer* b, double v)
{
  uint64_t u;
  memcpy(&u, &v, sizeof(u));
  plp_u64(b, u);
}

static void plp_var(plp_buffer* b, uint64_t v)
{
  uint8_t bytes[10];
  size_t n = 0;

  while (v >= 0x80)
  {
    bytes[n++] = (uint8_t)(v | 0x80);
    v >>= 7;
  }
  bytes[n++] = (uint8_t)v;

  plp_bytes(b, bytes, n);
}

static void plp_str(plp_buffer* b, const char* s)
{
  const size_t len = s ? strlen(s) : 0;
  plp_var(b, len);
  plp_bytes(b, s, len);
}

/* Starts a packet and returns its offset for plp_end_packet. */
static size_t plp_begin_packet(plp_buffer* b, uint8_t type, uint16_t flags)
{
  const size_t start = b->size;
  plp_u8(b, type);
  plp_u8(b, PPRF_VERSION);
  plp_u8(b, (uint8_t)flags);
  plp_u8(b, (uint8_t)(flags >> 8));
  plp_u32(b, 0);
  return start;
}

static void plp_end_packet(plp_buffer* b, size_t start)
{
  uint32_t payload;

  if (b->size < start + PPRF_HEADER_SIZE)
    return; /* an allocation failed while writing */

  payload = (uint32_t)(b->size - start - PPRF_HEADER_SIZE);
  b->data[start + 4] = (uint8_t)payload;
  b->data[start + 5] = (uint8_t)(payload >> 8);
  b->data[start + 6] = (uint8_t)(payload >> 16);
  b->data[start + 7] = (uint8_t)(payload >> 24);
}

/* ---- clock and thread ids ---- */

static uint64_t plp_now_us(void)
{
#if defined(_WIN32)
  static LARGE_INTEGER frequency;
  LARGE_INTEGER counter;

  if (frequency.QuadPart == 0)
    QueryPerformanceFrequency(&frequency);

  QueryPerformanceCounter(&counter);
  return (uint64_t)(counter.QuadPart / frequency.QuadPart) * 1000000u + (uint64_t)(counter.QuadPart % frequency.QuadPart) * 1000000u / (uint64_t)frequency.QuadPart;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

static uint64_t plp_current_thread_id(void)
{
#if defined(_WIN32)
  return GetCurrentThreadId();
#elif defined(__linux__)
  return (uint64_t)syscall(SYS_gettid);
#elif defined(__APPLE__)
  uint64_t id = 0;
  pthread_threadid_np(NULL, &id);
  return id;
#else
  return (uint64_t)(uintptr_t)pthread_self();
#endif
}

static uint32_t plp_process_id(void)
{
#if defined(_WIN32)
  return GetCurrentProcessId();
#else
  return (uint32_t)getpid();
#endif
}

static const char* plp_os_name(void)
{
#if defined(_WIN32)
  return "Windows";
#elif defined(__ANDROID__)
  return "Android";
#elif defined(__APPLE__)
  return "macOS";
#elif defined(__linux__)
  return "Linux";
#else
  return "Unknown";
#endif
}

/* ---- per-thread recording ---- */

typedef struct plp_record
{
  uint32_t name_id;
  uint8_t depth;
  uint8_t straddle;
  uint64_t begin_us;
  uint64_t end_us;
} plp_record;

typedef struct plp_open_scope
{
  uint32_t name_id;
  uint64_t begin_us;
} plp_open_scope;

typedef struct plp_thread
{
  uint64_t thread_id;
  uint32_t name_id;
  uint8_t kind;

  plp_lock lock; /* guards 'records'; the open-scope stack is only touched by the owning thread */
  plp_record* records;
  size_t record_count;
  size_t record_capacity;
  uint64_t session_begin_us; /* ignore scopes still open across a session restart */

  plp_open_scope stack[PLP_MAX_DEPTH];
  uint32_t depth;     /* may exceed PLP_MAX_DEPTH; deeper scopes are counted and ignored */
  uint64_t overflow;  /* scopes ignored for depth, read by plp_get_stats */

  struct plp_thread* next;
} plp_thread;

static PLP_THREAD_LOCAL plp_thread* t_thread;

/* ---- global state ---- */

typedef struct plp_counter_value
{
  uint32_t name_id;
  double value;
} plp_counter_value;

/* ---- memory ---- */

enum plp_category_source
{
  PLP_CATEGORY_REGISTERED, /* visible before the first sample */
  PLP_CATEGORY_HOOK,       /* allocations can outlive a recording */
  PLP_CATEGORY_SAMPLE,     /* producer reports totals */
  PLP_CATEGORY_INACTIVE    /* hidden unless a child is visible */
};

typedef struct plp_memory_category_state
{
  enum plp_category_source source;
  uint32_t name_id;
  uint32_t parent;          /* category index + 1, 0 = top level */
  int64_t own_bytes;        /* bytes of this category itself, children excluded */
  int64_t bytes;            /* bytes of this category and its children */
  int64_t own_allocations;  /* live allocations of this category itself */
  uint64_t allocs;          /* cumulative */
  uint64_t frees;           /* cumulative */
  int64_t peak_bytes;       /* highest 'bytes' ever, also between snapshots */
} plp_memory_category_state;

typedef struct plp_memory_value
{
  uint32_t name_id;
  uint64_t bytes;
} plp_memory_value;

/* Memory categories, guarded by their own lock so allocator hooks never wait for frame encoding. Categories outlive a
   shutdown, as allocations do. */
static struct
{
  plp_lock lock;
  uint32_t count;
  plp_memory_category_state categories[PLP_MAX_MEMORY_CATEGORIES];
  int publish_empty; /* invalidate a viewer holding the last nonempty observation */
  uint32_t gpu_count;
  plp_memory_value gpu[PLP_MAX_MEMORY_CATEGORIES];
} mem = {.lock = PLP_LOCK_INIT};

typedef struct { uint64_t key; uint32_t function, file, line; } plp_site_record;
typedef struct { uint32_t depth; plp_site_record sites[16]; } plp_path_record;
typedef struct {
  uint32_t category, stack;
  char name[97];
  uint64_t bytes, count, acquired, released;
} plp_group_record;
typedef struct {
  uint32_t category;
  uint64_t backing, bytes, resource;
  uint32_t fields[12];
} plp_asset_record;
typedef struct {
  uint32_t epoch, dropped, period, stacks, groups, assets;
  plp_path_record paths[128];
  plp_group_record rows[256];
  plp_asset_record gpu[256];
} plp_detail_snapshot;
static plp_detail_snapshot attribution;
static uint32_t attribution_epoch = 1;

/* One Memory packet's worth of the table, taken when a frame closes. */
typedef struct plp_memory_snapshot
{
  uint64_t time_us;
  uint32_t count;
  struct
  {
    uint32_t id;
    uint32_t name_id;
    uint32_t parent_name_id;
    uint32_t parent;
    uint64_t live_bytes;
    uint64_t peak_bytes;
    uint64_t allocs;
    uint64_t frees;
    uint64_t live_allocations;
  } allocators[PLP_MAX_MEMORY_CATEGORIES];
  uint32_t gpu_count;
  plp_memory_value gpu[PLP_MAX_MEMORY_CATEGORIES];
  plp_detail_snapshot detail;
} plp_memory_snapshot;

typedef struct plp_frame_info
{
  uint64_t index;
  uint64_t begin_us;
  uint64_t end_us;
  plp_counter_value* counters;
  size_t counter_count;
  const plp_memory_snapshot* memory; /* NULL when no category exists */
} plp_frame_info;

/* ---- GPU ---- */

typedef struct plp_gpu_calibration
{
  int valid;
  uint64_t cpu_us;
  uint64_t gpu_ticks;
  uint64_t ticks_per_second;
} plp_gpu_calibration;

/* A reported GPU pass, converted to the SDK clock, waiting until its frame has been sent. */
typedef struct plp_gpu_record
{
  uint64_t frame_index;
  uint64_t begin_us;
  uint64_t end_us;
  uint32_t name_id;
  uint32_t draws;
  uint32_t dispatches;
  uint32_t barriers;
  uint8_t queue;
  uint8_t flags;
} plp_gpu_record;

typedef struct plp_interval
{
  uint64_t begin;
  uint64_t end;
} plp_interval;

typedef struct plp_gpu_name
{
  uint32_t id;
  uint32_t count; /* 0 = empty */
} plp_gpu_name;

typedef struct plp_gpu_history
{
  plp_interval* intervals; /* disjoint busy ranges, reused as scratch while merging another batch */
  plp_gpu_name* names;     /* open-addressed occurrence counts, twice capacity */
  size_t interval_count;
  size_t pass_count;
  size_t capacity;
} plp_gpu_history;

/* A frame already sent, kept so GPU passes can find it and it can be sent again with its GPU time. */
typedef struct plp_sent_frame
{
  uint64_t index; /* 0 = empty */
  uint64_t begin_us;
  uint64_t end_us;
  uint16_t flags;      /* as sent to the file */
  uint16_t live_flags; /* as sent to the viewer */
  uint64_t gpu_us;     /* GPU time so far: how long at least one queue was busy with the frame's passes */
  plp_gpu_history history;
} plp_sent_frame;

static struct
{
  plp_lock lock; /* guards everything below except where noted */

  int running;
  plp_config config;
  char app_name[128];
  char platform[64];

  /* string table: ids start at 1, strings[id - 1] */
  char** strings;
  uint32_t string_count;
  uint32_t string_capacity;
  uint32_t* hash_slots; /* open addressing, holds ids, 0 = empty */
  uint32_t hash_capacity;
  uint32_t strings_sent; /* ids <= strings_sent were already encoded */

  plp_thread* threads;
  int threads_dirty;

  uint64_t frame_index;
  uint64_t frame_begin_us;
  plp_counter_value* counters; /* counters of the current frame */
  size_t counter_count;
  size_t counter_capacity;

  plp_frame_info pending; /* closed frame waiting one frame before it is encoded */
  int has_pending;

  plp_buffer encoded;      /* scratch for one plp_frame() call */
  plp_buffer live_encoded; /* the same frame filtered for the viewer, when it asked for less than everything */
  float discard_threshold_ms;

  plp_memory_snapshot pending_memory; /* the memory of the pending frame */
  plp_memory_snapshot last_memory;    /* the memory of the last frame, taken by plp_shutdown */

  /* GPU passes */
  plp_gpu_calibration gpu_calibration[PLP_GPU_QUEUES + 1]; /* per queue, then the one for all queues */
  int gpu_active;           /* a calibration point arrived: frames are sent as waiting for GPU timing */
  uint64_t gpu_frame;       /* frame of the passes reported next; 0 = the frame in which they began */
  plp_gpu_record* gpu_records;
  size_t gpu_record_count;
  size_t gpu_record_capacity;
  int gpu_last_valid;       /* gpu_records[gpu_record_count - 1] is the pass reported last */
  plp_sent_frame sent_frames[PLP_FRAME_RING];
  size_t gpu_history_slots;
  uint64_t last_sent_frame; /* index of the newest frame sent */
  uint64_t gpu_newest_frame; /* the newest frame with GPU results */
  int gpu_settle_all;        /* at shutdown: no frame waits for GPU timing any more */

  /* hitches: per string id, the usual self time of a main thread scope in one frame */
  struct plp_usual_time* usual;
  uint32_t usual_capacity;
  uint32_t main_frames; /* frames that had main thread scopes */

  FILE* file;
  int file_error; /* latched until the next session, independent of live delivery */

  plp_stats stats;
} g = {.lock = PLP_LOCK_INIT};

/* Live server state, guarded by 'net_lock'. */
static struct
{
  plp_lock lock;
  plp_socket listener;
  plp_socket client;
  int stop;
  int connected;
  int needs_handshake;
  plp_buffer outbox;
  uint16_t port;      /* bound port, 0 without a server */
  uint64_t bytes_sent;

  /* the viewer's subscription; reset on every connect */
  int subscribed;     /* 0 after Unsubscribe: nothing is queued */
  int needs_resync;   /* metadata was held back while unsubscribed; resend a Threads and Strings snapshot */
  uint8_t detail;     /* PPRF_DETAIL_* */
  uint8_t thread_mask;
#if defined(_WIN32)
  HANDLE thread;
#else
  pthread_t thread;
  int has_thread;
#endif
} net = {.lock = PLP_LOCK_INIT, .listener = PLP_INVALID_SOCKET, .client = PLP_INVALID_SOCKET};

/* Group packets use a private, bounded dictionary. Group state is guarded by
   g.lock. Only the live cursor and drop count also require net.lock. */
typedef struct
{
  plp_group handle;
  char id[41];
  uint8_t descriptor[1024]; /* 23 strings of <= 41 bytes including length + fixed fields */
  size_t size;
  uint32_t rows, metrics;
  plp_metric_kind kinds[PLP_MAX_METRICS];
  uint32_t lanes;
  uint32_t has_parent;
  uint32_t relation;
  uint32_t row_links;
  int grid;
  struct
  {
    uint64_t frame;
    uint8_t bytes[2304]; /* matrix plus optional 512-cell field and framing */
    size_t size;
  } sample[2]; /* plp_frame flushes the previous frame */
} plp_group_state;

static struct
{
  plp_group_state groups[PLP_MAX_GROUPS];
  uint32_t count, live_cursor, file_cursor;
  uint64_t live_drops, rate_start;
  uint32_t rate_bytes;
} tabs;
static plp_group next_group_handle;

static int plp_valid_label(const char* s, int is_id)
{
  size_t i;
  int dot = 0;
  if (!s || !*s || *s == ' ')
    return 0;
  for (i = 0; i <= 40 && s[i]; ++i)
  {
    const char c = s[i];
    if (c < 32 || c > 126)
      return 0;
    if (is_id && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '_' && c != '-')
    {
      if (c != '.' || !i || s[i - 1] == '.')
        return 0;
      dot = 1;
    }
  }
  return i <= 40 && s[i - 1] != ' ' && (!is_id || (dot && s[i - 1] != '.'));
}

plp_group plp_register_group(const plp_group_desc* d)
{
  plp_group_state temp = {0};
  plp_buffer b = {temp.descriptor, 0, sizeof(temp.descriptor)};
  uint32_t i, j;
  plp_group result = 0;
  if (!d || !d->revision || !plp_valid_label(d->id, 1) || !plp_valid_label(d->title, 0) ||
      !plp_valid_label(d->dimension, 0) || !d->row_count || d->row_count > PLP_MAX_ROWS ||
      !d->metric_count || d->metric_count > PLP_MAX_METRICS)
    return 0;

  plp_begin_packet(&b, PPRF_GROUP, 0);
  plp_u8(&b, 1); /* grammar */
  plp_u8(&b, 1); /* definition */
  plp_u8(&b, 0); /* group slot, patched under lock */
  plp_u32(&b, d->revision);
  plp_str(&b, d->id);
  plp_str(&b, d->title);
  plp_str(&b, d->dimension);
  plp_u8(&b, (uint8_t)d->row_count);
  plp_u8(&b, (uint8_t)d->metric_count);
  for (i = 0; i < d->row_count; ++i)
  {
    if (!plp_valid_label(d->rows[i], 0))
      return 0;
    for (j = 0; j < i; ++j)
      if (!strcmp(d->rows[j], d->rows[i]))
        return 0;
    plp_str(&b, d->rows[i]);
  }
  for (i = 0; i < d->metric_count; ++i)
  {
    const plp_metric_desc* m = &d->metrics[i];
    if (!plp_valid_label(m->name, 0) || (m->kind != PLP_DELTA_U32 && m->kind != PLP_GAUGE_F32) ||
        m->unit < PLP_COUNT || m->unit > PLP_RATIO || !m->views)
      return 0;
    if (m->views > (PLP_CHART | PLP_TABLE))
    {
      if ((m->views & (PLP_CHART | PLP_TABLE)) != (PLP_CHART | PLP_TABLE))
        return 0;
      switch (m->views & ~(PLP_CHART | PLP_TABLE))
      {
        case PLP_ROW_LINK:
          if (m->kind != PLP_GAUGE_F32 || m->unit != PLP_COUNT || !plp_valid_label(m->name, 1) ||
              !strcmp(m->name, d->id) || temp.row_links)
          {
            return 0;
          }
          temp.row_links = 1u << i;
          break;
        case PLP_XY:
        case PLP_LINKS:
        {
          const int xy = m->views == (PLP_XY | PLP_CHART | PLP_TABLE);
          if (i != 0 || m->kind != PLP_GAUGE_F32 || m->unit != PLP_COUNT || d->metric_count < (xy ? 3u : 2u) ||
              d->metrics[1].kind != PLP_GAUGE_F32 || d->metrics[1].unit != (xy ? PLP_RATIO : PLP_COUNT) ||
              (xy && (d->metrics[2].kind != PLP_GAUGE_F32 || d->metrics[2].unit != PLP_RATIO)))
          {
            return 0;
          }
          temp.relation = xy ? PLP_XY : PLP_LINKS;
          break;
        }
        case PLP_PARENT:
          if (i + 1 != d->metric_count || m->kind != PLP_GAUGE_F32 || m->unit != PLP_COUNT)
          {
            return 0;
          }
          temp.has_parent = 1;
          break;
        case PLP_INTERVAL:
          if (i + 1 >= d->metric_count || m->kind != PLP_GAUGE_F32 || m->unit != PLP_MS ||
              d->metrics[i + 1].kind != PLP_GAUGE_F32 || d->metrics[i + 1].unit != PLP_MS)
          {
            return 0;
          }
          break;
        case PLP_REFERENCE:
          if (i + 1 >= d->metric_count || m->kind != PLP_GAUGE_F32 ||
              d->metrics[i + 1].kind != PLP_GAUGE_F32 || d->metrics[i + 1].unit != m->unit)
            return 0;
          break;
        case PLP_LANES:
          if (m->kind != PLP_GAUGE_F32 || m->unit != PLP_COUNT)
            return 0;
          temp.lanes |= 1u << i;
          break;
        case PLP_GRID:
        case PLP_GRID | PLP_LOG_POWER:
          if (d->row_count != 1 || d->metric_count != 1 || m->kind != PLP_GAUGE_F32)
          {
            return 0;
          }
          temp.grid = 1;
          break;
        case PLP_STACKED:
        case PLP_HEATMAP:
          break;
        default:
          return 0;
      }
    }
    for (j = 0; j < i; ++j)
      if (!strcmp(d->metrics[j].name, m->name))
        return 0;
    plp_str(&b, m->name);
    plp_u8(&b, (uint8_t)m->kind);
    plp_u8(&b, (uint8_t)m->unit);
    plp_u8(&b, m->views);
    temp.kinds[i] = m->kind;
  }
  plp_end_packet(&b, 0);
  temp.rows = d->row_count;
  temp.metrics = d->metric_count;
  temp.size = b.size;
  memcpy(temp.id, d->id, strlen(d->id) + 1);
  plp_lock_acquire(&g.lock);
  if (g.running)
  {
    for (i = 0; i < tabs.count && strcmp(tabs.groups[i].id, d->id); ++i)
    {
    }
    temp.descriptor[PPRF_HEADER_SIZE + 2] = (uint8_t)i;
    if (i < tabs.count)
    {
      if (tabs.groups[i].size == b.size && !memcmp(tabs.groups[i].descriptor, temp.descriptor, b.size))
        result = tabs.groups[i].handle;
    }
    else if (tabs.count < PLP_MAX_GROUPS)
    {
      result = temp.handle = ++next_group_handle;
      tabs.groups[tabs.count++] = temp;
    }
  }
  plp_lock_release(&g.lock);
  return result;
}

static int plp_submit_matrix(plp_group handle, const plp_value* values, uint32_t count,
  const float* cells, uint32_t width, uint32_t height)
{
  uint32_t i, j, slot;
  plp_group_state* group;
  uint32_t active_row = PLP_MAX_ROWS;
  plp_buffer b;
  int ok = 0;
  if (!handle || !values)
    return 0;
  plp_lock_acquire(&g.lock);
  for (i = 0; i < tabs.count && tabs.groups[i].handle != handle; ++i)
  {
  }
  if (!g.running || i == tabs.count)
    goto done;
  group = &tabs.groups[i];
  if (group->grid != (cells != NULL))
  {
    goto done;
  }
  slot = (uint32_t)(g.frame_index & 1);
  if (count != group->rows * group->metrics || group->sample[slot].frame == g.frame_index)
    goto done;
  if (g.frame_begin_us - tabs.rate_start >= 1000000)
  {
    tabs.rate_start = g.frame_begin_us;
    tabs.rate_bytes = 0;
  }
  b.data = group->sample[slot].bytes;
  b.capacity = sizeof(group->sample[slot].bytes);
  b.size = 0;
  plp_begin_packet(&b, PPRF_GROUP, 0);
  plp_u8(&b, 1);
  plp_u8(&b, 2); /* complete frame sample */
  plp_u8(&b, (uint8_t)i);
  plp_u64(&b, g.frame_index);
  for (j = 0; j < count; ++j)
  {
    if (group->kinds[j % group->metrics] == PLP_DELTA_U32)
      plp_u32(&b, values[j].delta);
    else
    {
      float v = values[j].gauge;
      if (!(v >= 0 && v <= 1e12f))
        goto done;
      if ((group->lanes & (1u << (j % group->metrics))) && v != 0.0f)
      {
        if (v != 1.0f || active_row == j / group->metrics)
          goto done;
        active_row = j / group->metrics;
      }
      if ((group->row_links & (1u << (j % group->metrics))) &&
          (v > PLP_MAX_ROWS || v != (float)(uint32_t)v))
      {
        goto done;
      }
      if (group->relation == PLP_XY && j % group->metrics < 3 &&
          (v > 1 || (j % group->metrics == 0 && v != 0 && v != 1)))
      {
        goto done;
      }
      if (group->relation == PLP_LINKS && j % group->metrics < 2 &&
          (v >= (float)(1u << (j % group->metrics == 0 ? group->rows : 24)) || v != (float)(uint32_t)v))
      {
        goto done;
      }
      if (group->has_parent && (j + 1) % group->metrics == 0 &&
          (v > (float)(j / group->metrics) || v != (float)(uint32_t)v))
      {
        goto done;
      }
      plp_f32(&b, v);
    }
  }
  plp_end_packet(&b, 0);
  if (cells)
  {
    const size_t offset = b.size;
    plp_begin_packet(&b, PPRF_GROUP, 0);
    plp_u8(&b, 1);
    plp_u8(&b, 5);
    plp_u8(&b, (uint8_t)i);
    plp_u64(&b, g.frame_index);
    plp_u8(&b, (uint8_t)width);
    plp_u8(&b, (uint8_t)height);
    for (j = 0; j < width * height; ++j)
    {
      plp_f32(&b, cells[j]);
    }
    plp_end_packet(&b, offset);
  }
  if (tabs.rate_bytes + b.size > 256u * 1024u)
    goto done;
  tabs.rate_bytes += (uint32_t)b.size;
  group->sample[slot].frame = g.frame_index;
  group->sample[slot].size = b.size;
  ok = 1;
done:
  plp_lock_release(&g.lock);
  return ok;
}

int plp_group_sample(plp_group handle, const plp_value* values, uint32_t count)
{
  return plp_submit_matrix(handle, values, count, NULL, 0, 0);
}

int plp_group_grid(plp_group handle, uint32_t width, uint32_t height, const float* cells, uint32_t count)
{
  uint32_t i;
  plp_value peak = {0};
  if (!cells || !width || !height || width > 64 || height > 64 || count > 512 || width * height != count)
  {
    return 0;
  }

  for (i = 0; i < count; ++i)
  {
    if (!(cells[i] >= 0 && cells[i] <= 1e12f))
    {
      return 0;
    }
    if (cells[i] > peak.gauge)
    {
      peak.gauge = cells[i];
    }
  }

  return plp_submit_matrix(handle, &peak, 1, cells, width, height);
}

uint64_t plp_group_live_drops(void)
{
  uint64_t result;
  plp_lock_acquire(&g.lock);
  result = tabs.live_drops;
  plp_lock_release(&g.lock);
  return result;
}

/* ---- strings (g.lock held) ---- */

static uint32_t plp_hash(const char* s)
{
  uint32_t h = 2166136261u;
  while (*s)
  {
    h ^= (uint8_t)*s++;
    h *= 16777619u;
  }
  return h;
}

static int plp_grow_hash(void)
{
  const uint32_t capacity = g.hash_capacity ? g.hash_capacity * 2 : 1024;
  uint32_t* slots = (uint32_t*)calloc(capacity, sizeof(uint32_t));
  uint32_t i;

  if (!slots)
    return 0;

  for (i = 0; i < g.hash_capacity; ++i)
  {
    const uint32_t id = g.hash_slots[i];
    uint32_t slot;

    if (id == 0)
      continue;

    slot = plp_hash(g.strings[id - 1]) & (capacity - 1);
    while (slots[slot] != 0)
      slot = (slot + 1) & (capacity - 1);
    slots[slot] = id;
  }

  free(g.hash_slots);
  g.hash_slots = slots;
  g.hash_capacity = capacity;
  return 1;
}

static uint32_t plp_intern_locked(const char* text)
{
  uint32_t slot;
  size_t len;
  char* copy;

  if (!text || !*text)
    return 0;

  if ((g.string_count + 1) * 2 > g.hash_capacity && !plp_grow_hash())
    return 0;

  slot = plp_hash(text) & (g.hash_capacity - 1);
  while (g.hash_slots[slot] != 0)
  {
    const uint32_t id = g.hash_slots[slot];
    if (strcmp(g.strings[id - 1], text) == 0)
      return id;
    slot = (slot + 1) & (g.hash_capacity - 1);
  }

  if (g.string_count == g.string_capacity)
  {
    const uint32_t capacity = g.string_capacity ? g.string_capacity * 2 : 256;
    char** strings = (char**)realloc(g.strings, capacity * sizeof(char*));
    if (!strings)
      return 0;
    g.strings = strings;
    g.string_capacity = capacity;
  }

  len = strlen(text);
  copy = (char*)malloc(len + 1);
  if (!copy)
    return 0;
  memcpy(copy, text, len + 1);

  g.strings[g.string_count++] = copy;
  g.hash_slots[slot] = g.string_count;
  return g.string_count;
}

/* ---- threads ---- */

static plp_thread* plp_get_thread(void)
{
  plp_thread* t = t_thread;
  plp_lock init = PLP_LOCK_INIT;

  if (t)
    return t;

  t = (plp_thread*)calloc(1, sizeof(plp_thread));
  if (!t)
    return NULL;

  t->lock = init;
  t->thread_id = plp_current_thread_id();
  t->kind = PLP_THREAD_OTHER;

  plp_lock_acquire(&g.lock);
  t->next = g.threads;
  g.threads = t;
  g.threads_dirty = 1;
  plp_lock_release(&g.lock);

  t_thread = t;
  return t;
}

/* ---- encoding (g.lock held) ---- */

static void plp_encode_hello(plp_buffer* b, uint64_t first_frame, uint8_t detail)
{
  /* Hello flag 1 adds a little-endian capability mask after the producer. */
  const size_t p = plp_begin_packet(b, PPRF_HELLO, 1);
  plp_var(b, plp_process_id());
  plp_str(b, g.app_name);
  plp_str(b, g.platform);
  plp_var(b, 1000000u); /* times are microseconds */
  plp_f64(b, g.config.frame_budget_ms);
  plp_f32(b, g.discard_threshold_ms);
  plp_var(b, first_frame);
  plp_u8(b, 0); /* GPU count */
  plp_u8(b, detail);
  plp_str(b, "PlasmaProfilerSdk " PLP_SDK_VERSION_STRING); /* producer: optional trailing field, older readers skip it */
  plp_u32(b, ((1u << (PPRF_HITCH + 1)) - 2u) | (1u << PPRF_GROUP));
  plp_u32(b, (1u << (PPRF_SUBSCRIBE - 64)) | (1u << (PPRF_UNSUBSCRIBE - 64)) |
             (1u << (PPRF_SET_THRESHOLD - 64)) | (1u << (PPRF_BOOKMARK - 64)));
  plp_end_packet(b, p);
}

static void plp_encode_strings(plp_buffer* b, uint32_t first_id, uint32_t last_id)
{
  size_t p;
  uint32_t id;

  if (first_id > last_id)
    return;

  p = plp_begin_packet(b, PPRF_STRINGS, 0);
  plp_var(b, last_id - first_id + 1);
  for (id = first_id; id <= last_id; ++id)
  {
    plp_var(b, id);
    plp_str(b, g.strings[id - 1]);
  }
  plp_end_packet(b, p);
}

static void plp_encode_threads(plp_buffer* b)
{
  size_t count = 0;
  size_t p;
  plp_thread* t;

  for (t = g.threads; t; t = t->next)
    ++count;

  p = plp_begin_packet(b, PPRF_THREADS, 0);
  plp_var(b, count);
  for (t = g.threads; t; t = t->next)
  {
    plp_var(b, t->thread_id);
    plp_var(b, t->name_id);
    plp_u8(b, t->kind);
    plp_u8(b, 1);
  }
  plp_end_packet(b, p);
}

static int plp_compare_records(const void* a, const void* b)
{
  const plp_record* ra = (const plp_record*)a;
  const plp_record* rb = (const plp_record*)b;

  if (ra->begin_us != rb->begin_us)
    return ra->begin_us < rb->begin_us ? -1 : 1;
  if (ra->depth != rb->depth)
    return ra->depth < rb->depth ? -1 : 1;
  return 0;
}

static uint32_t plp_clamp32(uint64_t v)
{
  return v > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)v;
}

/* An outer scope can still belong to the session that just ended. Only inspect the calling thread's own stack. */
static uint8_t plp_session_depth(const plp_thread* t, size_t depth)
{
  size_t skipped = 0;
  while (skipped < depth && t->stack[skipped].begin_us < t->session_begin_us)
    ++skipped;
  return (uint8_t)(depth - skipped);
}

/* Keep the original interval for a later frame. Never read a worker's open stack from the frame thread. */
static size_t plp_take_records(plp_thread* t, uint64_t end_us, plp_record** out, size_t* out_capacity)
{
  const size_t open = t == t_thread ? (t->depth < PLP_MAX_DEPTH ? t->depth : PLP_MAX_DEPTH) : 0;
  size_t taken = 0;
  size_t kept = 0;
  size_t i;

  plp_lock_acquire(&t->lock);

  if (*out_capacity < t->record_count + open)
  {
    plp_record* grown = (plp_record*)realloc(*out, (t->record_count + open) * sizeof(plp_record));
    if (!grown)
    {
      plp_lock_release(&t->lock);
      return 0;
    }
    *out = grown;
    *out_capacity = t->record_count + open;
  }

  for (i = 0; i < t->record_count; ++i)
  {
    const plp_record record = t->records[i];
    if (record.begin_us < end_us)
      (*out)[taken++] = record;
    if (record.begin_us >= end_us || record.end_us > end_us)
      t->records[kept++] = record;
  }
  t->record_count = kept;

  for (i = 0; i < open; ++i)
  {
    const plp_open_scope* scope = &t->stack[i];
    if (scope->begin_us >= t->session_begin_us && scope->begin_us < end_us)
    {
      plp_record* segment = &(*out)[taken++];
      segment->name_id = scope->name_id;
      segment->depth = plp_session_depth(t, i);
      segment->straddle = 0;
      segment->begin_us = scope->begin_us;
      segment->end_us = end_us;
    }
  }

  plp_lock_release(&t->lock);
  return taken;
}

/* What a viewer is sent of each frame. */
typedef struct plp_live_filter
{
  uint32_t max_depth;  /* scopes at this depth and deeper are left out; 0 sends none */
  uint8_t thread_mask; /* ThreadMask bits */
  uint8_t detail;      /* PPRF_DETAIL_*: GPU passes from Frame, memory from Full */
} plp_live_filter;

static uint8_t plp_thread_mask_bit(uint8_t kind)
{
  return kind <= PLP_THREAD_OTHER ? (uint8_t)(1u << kind) : (uint8_t)8u;
}

static size_t plp_write_frame_packet(plp_buffer* b, uint64_t index, uint64_t begin_us, uint64_t end_us, uint64_t gpu_us, uint16_t flags)
{
  const size_t start = b->size;
  const size_t p = plp_begin_packet(b, PPRF_FRAME, flags);
  plp_var(b, index);
  plp_var(b, begin_us);
  plp_var(b, plp_clamp32(end_us - begin_us));
  plp_var(b, plp_clamp32(gpu_us));
  plp_var(b, 0); /* wait us */
  plp_end_packet(b, p);
  return start;
}

/* Encodes the records of one thread that pass 'max_depth'. Returns how many were encoded. */
static size_t plp_encode_scopes(plp_buffer* b, const plp_frame_info* frame, const plp_thread* t, const plp_record* records, size_t count, uint32_t max_depth, uint16_t* frame_flags)
{
  size_t p;
  size_t sent = 0;
  size_t i;

  for (i = 0; i < count; ++i)
    sent += records[i].depth < max_depth;
  if (sent == 0)
    return 0;

  p = plp_begin_packet(b, PPRF_SCOPES, 0);
  plp_var(b, frame->index);
  plp_var(b, t->thread_id);
  plp_var(b, sent);
  for (i = 0; i < count; ++i)
  {
    const plp_record* r = &records[i];
    if (r->depth >= max_depth)
      continue;

    plp_var(b, r->name_id);
    plp_var(b, plp_clamp32(r->begin_us - frame->begin_us));
    plp_var(b, plp_clamp32(r->end_us - r->begin_us));
    plp_u8(b, r->depth);
    plp_u8(b, r->straddle ? PPRF_SCOPE_STRADDLE : 0);

    if (r->straddle)
      *frame_flags |= PPRF_FRAME_STRADDLE;
  }
  plp_end_packet(b, p);
  return sent;
}

static void plp_patch_frame_flags(plp_buffer* b, size_t frame_packet, uint16_t frame_flags)
{
  if (frame_flags && b->size >= frame_packet + PPRF_HEADER_SIZE)
  {
    b->data[frame_packet + 2] = (uint8_t)frame_flags;
    b->data[frame_packet + 3] = (uint8_t)(frame_flags >> 8);
  }
}

static void plp_encode_counters(plp_buffer* b, const plp_frame_info* frame)
{
  size_t p;
  size_t i;

  if (frame->counter_count == 0)
    return;

  p = plp_begin_packet(b, PPRF_COUNTERS, 0);
  plp_var(b, frame->index);
  plp_var(b, frame->counter_count);
  for (i = 0; i < frame->counter_count; ++i)
  {
    plp_var(b, frame->counters[i].name_id);
    plp_f64(b, frame->counters[i].value);
  }
  plp_end_packet(b, p);
}

/* ---- hitches (g.lock held) ---- */

typedef struct plp_culprit
{
  uint32_t name_id;
  float ms;
  float usual_ms;
} plp_culprit;

typedef struct plp_name_time
{
  uint32_t name_id;
  uint32_t self_us;
} plp_name_time;

/* The running median of a scope's self time per frame, over the frames in which it ran. */
struct plp_usual_time
{
  float median_us;
  uint32_t frames;
};

static int plp_compare_name_times(const void* a, const void* b)
{
  const plp_name_time* na = (const plp_name_time*)a;
  const plp_name_time* nb = (const plp_name_time*)b;
  return na->name_id < nb->name_id ? -1 : na->name_id > nb->name_id ? 1 : 0;
}

/* The usual self time of a scope in one frame: the median over all frames, which is 0 for a scope that runs in fewer
   than half of them. So a scope that only runs in hitches is named as their culprit, not taken as usual. */
static float plp_usual_us(uint32_t name_id)
{
  const struct plp_usual_time* u;

  if (name_id >= g.usual_capacity)
    return 0.0f;
  u = &g.usual[name_id];
  return (uint64_t)u->frames * 2u < (uint64_t)g.main_frames ? 0.0f : u->median_us;
}

/* Moves the running median towards 'self_us': a step of 2 % of the estimate, at least 1 us. */
static void plp_update_usual(uint32_t name_id, uint64_t self_us)
{
  struct plp_usual_time* u;
  const float x = (float)self_us;
  float step;

  if (name_id >= g.usual_capacity)
  {
    uint32_t capacity = g.usual_capacity ? g.usual_capacity : 256;
    struct plp_usual_time* grown;
    while (capacity <= name_id)
      capacity *= 2;
    grown = (struct plp_usual_time*)realloc(g.usual, capacity * sizeof(struct plp_usual_time));
    if (!grown)
      return;
    memset(grown + g.usual_capacity, 0, (capacity - g.usual_capacity) * sizeof(struct plp_usual_time));
    g.usual = grown;
    g.usual_capacity = capacity;
  }

  u = &g.usual[name_id];
  if (u->frames++ == 0)
  {
    u->median_us = x;
    return;
  }

  step = u->median_us * 0.02f;
  if (step < 1.0f)
    step = 1.0f;
  if (x > u->median_us)
    u->median_us = x - u->median_us < step ? x : u->median_us + step;
  else if (x < u->median_us)
    u->median_us = u->median_us - x < step ? x : u->median_us - step;
}

/* Self time of each record of one thread, sorted by begin: its duration less that of its direct children. */
static void plp_self_times(const plp_record* records, size_t count, plp_name_time* out)
{
  size_t stack[PLP_MAX_DEPTH + 1];
  size_t top = 0;
  size_t i;

  for (i = 0; i < count; ++i)
  {
    out[i].name_id = records[i].name_id;
    out[i].self_us = plp_clamp32(records[i].end_us - records[i].begin_us);

    while (top > 0 && records[stack[top - 1]].depth >= records[i].depth)
      --top;
    if (top > 0 && records[stack[top - 1]].depth + 1 == records[i].depth)
    {
      plp_name_time* parent = &out[stack[top - 1]];
      parent->self_us = parent->self_us > out[i].self_us ? parent->self_us - out[i].self_us : 0;
    }
    if (top < PLP_MAX_DEPTH + 1)
      stack[top++] = i;
  }
}

/* Sums the main thread's self time per scope name, finds the culprits of a hitch (when 'culprits' is given): the three
   scopes most above their usual time, then adds this frame to the usual times. */
static void plp_main_thread_times(const plp_record* records, size_t count, plp_culprit* culprits)
{
  static plp_name_time* times;
  static size_t capacity;
  size_t i;
  size_t names = 0;

  if (count == 0)
    return;
  if (capacity < count)
  {
    plp_name_time* grown = (plp_name_time*)realloc(times, count * sizeof(plp_name_time));
    if (!grown)
      return;
    times = grown;
    capacity = count;
  }

  plp_self_times(records, count, times);
  qsort(times, count, sizeof(plp_name_time), plp_compare_name_times);

  /* one entry per name, with the frame's total; self times of one frame fit 32 bits */
  for (i = 0; i < count;)
  {
    const uint32_t name_id = times[i].name_id;
    uint64_t total = 0;
    for (; i < count && times[i].name_id == name_id; ++i)
      total += times[i].self_us;
    times[names].name_id = name_id;
    times[names].self_us = plp_clamp32(total);
    ++names;
  }

  if (culprits)
  {
    for (i = 0; i < names; ++i)
    {
      const float ms = (float)times[i].self_us / 1000.0f;
      const float usual_ms = plp_usual_us(times[i].name_id) / 1000.0f;
      int slot;

      if (ms <= usual_ms)
        continue;

      /* keep the three that exceed their usual time the most, largest first */
      for (slot = 3; slot > 0 && (culprits[slot - 1].name_id == 0 || ms - usual_ms > culprits[slot - 1].ms - culprits[slot - 1].usual_ms); --slot)
      {
        if (slot < 3)
          culprits[slot] = culprits[slot - 1];
      }
      if (slot < 3)
      {
        culprits[slot].name_id = times[i].name_id;
        culprits[slot].ms = ms;
        culprits[slot].usual_ms = usual_ms;
      }
    }
  }

  ++g.main_frames;
  for (i = 0; i < names; ++i)
    plp_update_usual(times[i].name_id, times[i].self_us);
}

static void plp_encode_hitch(plp_buffer* b, uint64_t frame_index, float frame_ms, const plp_culprit* culprits)
{
  const size_t p = plp_begin_packet(b, PPRF_HITCH, 0);
  int i;

  plp_var(b, frame_index);
  plp_f32(b, frame_ms);
  for (i = 0; i < 3; ++i)
  {
    plp_var(b, culprits[i].name_id);
    plp_f32(b, culprits[i].ms);
    plp_f32(b, culprits[i].usual_ms);
  }
  plp_var(b, 0); /* no stall stack */
  plp_end_packet(b, p);
}

/* ---- memory (g.lock held) ---- */

/* External values for different siblings arrive one at a time. Observe their subtree peaks at the frame
   boundary so a transfer between siblings does not temporarily double the recorded peak. mem.lock held. */
static int plp_set_sample_locked(uint32_t category, uint64_t bytes)
{
  plp_memory_category_state* c = &mem.categories[category - 1];
  int64_t delta;
  uint32_t parent;
  if (c->source == PLP_CATEGORY_HOOK || bytes > INT64_MAX)
    return 0;
  delta = (int64_t)bytes - c->own_bytes;
  if (delta > 0)
  {
    for (parent = category; parent; parent = mem.categories[parent - 1].parent)
      if (mem.categories[parent - 1].bytes > INT64_MAX - delta)
        return 0;
  }

  c->source = PLP_CATEGORY_SAMPLE;
  c->own_bytes = (int64_t)bytes;
  for (parent = category; parent; parent = mem.categories[parent - 1].parent)
    mem.categories[parent - 1].bytes += delta;
  return 1;
}

static void plp_unpublish_locked(uint32_t category)
{
  plp_memory_category_state* c = &mem.categories[category - 1];
  if (c->source == PLP_CATEGORY_INACTIVE || !plp_set_sample_locked(category, 0))
    return;
  c->source = PLP_CATEGORY_INACTIVE;
  c->allocs = c->frees = 0;
  c->own_allocations = 0;
  c->peak_bytes = 0;
}

/* Copies the category table into 'out', with each category's bytes including its children's. */
static const plp_memory_snapshot* plp_take_memory_snapshot(plp_memory_snapshot* out, uint64_t time_us, int closing)
{
  int64_t allocations[PLP_MAX_MEMORY_CATEGORIES];
  uint64_t allocs[PLP_MAX_MEMORY_CATEGORIES];
  uint64_t frees[PLP_MAX_MEMORY_CATEGORIES];
  unsigned char visible[PLP_MAX_MEMORY_CATEGORIES];
  int publish;
  uint32_t i;

  plp_lock_acquire(&mem.lock);

  if (mem.count == 0 && mem.gpu_count == 0)
  {
    plp_lock_release(&mem.lock);
    return NULL;
  }

  for (i = 0; i < mem.count; ++i)
  {
    visible[i] = mem.categories[i].source != PLP_CATEGORY_INACTIVE;
    allocations[i] = mem.categories[i].own_allocations;
    allocs[i] = mem.categories[i].allocs;
    frees[i] = mem.categories[i].frees;
  }

  /* a parent always has a lower index than its children, so one pass from the back sums the counts of every subtree */
  for (i = mem.count; i-- > 0;)
  {
    const uint32_t parent = mem.categories[i].parent;
    if (parent != 0)
    {
      visible[parent - 1] |= visible[i];
      allocations[parent - 1] += allocations[i];
      allocs[parent - 1] += allocs[i];
      frees[parent - 1] += frees[i];
    }
  }

  out->time_us = time_us;
  out->count = 0;
  for (i = 0; i < mem.count; ++i)
  {
    plp_memory_category_state* c = &mem.categories[i];
    uint32_t slot;
    if (!visible[i])
      continue;
    if (c->bytes > c->peak_bytes)
      c->peak_bytes = c->bytes;
    slot = out->count++;
    out->allocators[slot].id = i + 1;
    out->allocators[slot].name_id = c->name_id;
    out->allocators[slot].parent = c->parent;
    out->allocators[slot].parent_name_id = c->parent ? mem.categories[c->parent - 1].name_id : 0;
    out->allocators[slot].live_bytes = c->bytes > 0 ? (uint64_t)c->bytes : 0;
    out->allocators[slot].peak_bytes = c->peak_bytes > 0 ? (uint64_t)c->peak_bytes : 0;
    out->allocators[slot].allocs = allocs[i];
    out->allocators[slot].frees = frees[i];
    out->allocators[slot].live_allocations = allocations[i] > 0 ? (uint64_t)allocations[i] : 0;
  }

  out->gpu_count = mem.gpu_count;
  memcpy(out->gpu, mem.gpu, mem.gpu_count * sizeof(plp_memory_value));
  out->detail.epoch = 0;
  if (attribution.epoch)
    out->detail = attribution;

  publish = out->count || out->gpu_count || mem.publish_empty;
  mem.publish_empty = 0;
  if (closing)
  {
    /* The last frame still owns the old values. Allocation hooks and their handles can span sessions,
       whereas an engine must explicitly republish its external totals and GPU inventory. */
    for (i = mem.count; i-- > 0;)
      plp_unpublish_locked(i + 1);
    mem.gpu_count = 0;
    attribution.assets = 0;
  }

  plp_lock_release(&mem.lock);
  return publish ? out : NULL;
}

static void plp_encode_memory(plp_buffer* b, uint64_t frame_index, const plp_memory_snapshot* m)
{
  const plp_detail_snapshot* d = &m->detail;
  const size_t p = plp_begin_packet(b, PPRF_MEMORY, d->epoch ? 0x4000 : 0);
  uint32_t i;

  plp_var(b, m->time_us);
  plp_var(b, frame_index);
  plp_var(b, 0); /* generation: no leak tracking */
  plp_var(b, m->count);
  for (i = 0; i < m->count; ++i)
  {
    plp_var(b, m->allocators[i].name_id);
    plp_var(b, m->allocators[i].parent_name_id);
    plp_var(b, m->allocators[i].live_bytes);
    plp_var(b, m->allocators[i].peak_bytes);
    plp_var(b, m->allocators[i].allocs);
    plp_var(b, m->allocators[i].frees);
    plp_var(b, m->allocators[i].live_allocations);
    plp_var(b, m->allocators[i].id);     /* stable even when earlier samples are unavailable */
    plp_var(b, m->allocators[i].parent); /* parent allocator id */
  }
  plp_var(b, m->gpu_count);
  for (i = 0; i < m->gpu_count; ++i)
  {
    plp_var(b, m->gpu[i].name_id);
    plp_var(b, m->gpu[i].bytes);
  }
  if (d->epoch)
  {
    uint32_t j;
    plp_u8(b, 1);
    plp_var(b, d->epoch); plp_var(b, d->dropped); plp_var(b, d->period);
    plp_var(b, d->stacks);
    for (i = 0; i < d->stacks; ++i)
    {
      plp_var(b, d->paths[i].depth);
      for (j = 0; j < d->paths[i].depth; ++j)
      {
        const plp_site_record* f = &d->paths[i].sites[j];
        plp_var(b, f->key); plp_var(b, f->function); plp_var(b, f->file); plp_var(b, f->line);
      }
    }
    plp_var(b, d->groups);
    for (i = 0; i < d->groups; ++i)
    {
      const plp_group_record* a = &d->rows[i];
      plp_var(b, a->category); plp_var(b, a->stack); plp_str(b, a->name);
      plp_var(b, a->bytes); plp_var(b, a->count); plp_var(b, a->acquired); plp_var(b, a->released);
    }
    plp_var(b, d->assets);
    for (i = 0; i < d->assets; ++i)
    {
      const plp_asset_record* a = &d->gpu[i];
      plp_var(b, a->category); plp_var(b, a->backing); plp_var(b, a->bytes); plp_var(b, a->resource);
      for (j = 0; j < 12; ++j) plp_var(b, a->fields[j]);
    }
  }
  plp_end_packet(b, p);
}

/* ---- GPU passes (g.lock held) ---- */

static plp_sent_frame* plp_find_sent_frame(uint64_t index)
{
  plp_sent_frame* f = &g.sent_frames[index % PLP_FRAME_RING];
  return index != 0 && f->index == index ? f : NULL;
}

/* The frame during which 'time_us' fell: the current one, the pending one or one already sent. 0 when it is too old. */
static uint64_t plp_frame_at(uint64_t time_us)
{
  uint64_t index;

  if (time_us >= g.frame_begin_us)
    return g.frame_index;
  if (g.has_pending && time_us >= g.pending.begin_us)
    return g.pending.index;

  for (index = g.last_sent_frame; index > 0 && index + PLP_FRAME_RING > g.last_sent_frame; --index)
  {
    const plp_sent_frame* f = plp_find_sent_frame(index);
    if (!f)
      break;
    if (time_us >= f->begin_us)
      return index;
  }
  return 0;
}

static int plp_compare_gpu_records(const void* a, const void* b)
{
  const plp_gpu_record* ra = (const plp_gpu_record*)a;
  const plp_gpu_record* rb = (const plp_gpu_record*)b;

  if (ra->frame_index != rb->frame_index)
    return ra->frame_index < rb->frame_index ? -1 : 1;
  if (ra->queue != rb->queue)
    return ra->queue < rb->queue ? -1 : 1;
  if (ra->begin_us != rb->begin_us)
    return ra->begin_us < rb->begin_us ? -1 : 1;
  return 0;
}

static int plp_compare_intervals(const void* a, const void* b)
{
  const plp_interval* ia = (const plp_interval*)a;
  const plp_interval* ib = (const plp_interval*)b;
  return ia->begin < ib->begin ? -1 : ia->begin > ib->begin ? 1 : 0;
}

static plp_gpu_name* plp_gpu_name_slot(plp_gpu_name* names, size_t capacity, uint32_t id)
{
  const size_t mask = capacity * 2 - 1;
  size_t slot = (id * 2654435761u) & mask;
  while (names[slot].count && names[slot].id != id)
    slot = (slot + 1) & mask;
  names[slot].id = id;
  return &names[slot];
}

/* Keep ordinary storage across ring turns, but retire a burst so it cannot starve later frames. */
static void plp_reset_gpu_history(plp_gpu_history* h, int shutdown)
{
  if (shutdown || h->capacity > PLP_GPU_HISTORY_SLOTS / PLP_FRAME_RING)
  {
    g.gpu_history_slots -= h->capacity;
    free(h->names);
    free(h->intervals);
    memset(h, 0, sizeof(*h));
  }
  else if (h->pass_count)
  {
    memset(h->names, 0, 2 * h->capacity * sizeof(*h->names));
    h->pass_count = 0;
    h->interval_count = 0;
  }
}

/* Admit a whole batch before emitting any packet, so history and the pass list always describe the same work. */
static int plp_reserve_gpu_history(plp_gpu_history* h, size_t extra)
{
  const size_t needed = h->pass_count + extra;
  size_t capacity = h->capacity ? h->capacity : 8;
  plp_gpu_name* names;
  plp_interval* intervals;
  size_t i;

  if (needed <= h->capacity)
    return 1;
  if (needed > PLP_MAX_GPU_RECORDS)
    return 0;
  while (capacity < needed)
    capacity *= 2;
  if (g.gpu_history_slots + capacity - h->capacity > PLP_GPU_HISTORY_SLOTS)
    return 0;

  names = (plp_gpu_name*)calloc(2 * capacity, sizeof(*names));
  if (!names)
    return 0;
  intervals = (plp_interval*)realloc(h->intervals, capacity * sizeof(*intervals));
  if (!intervals)
  {
    free(names);
    return 0;
  }

  for (i = 0; i < h->capacity * 2; ++i)
    if (h->names[i].count)
      *plp_gpu_name_slot(names, capacity, h->names[i].id) = h->names[i];

  free(h->names);
  h->names = names;
  h->intervals = intervals;
  g.gpu_history_slots += capacity - h->capacity;
  h->capacity = capacity;
  return 1;
}

/* Merge the batch with the union already reported for this frame. Time is measured across all queues. */
static uint64_t plp_busy_us(plp_gpu_history* h, const plp_gpu_record* records, size_t count)
{
  plp_interval* intervals = h->intervals;
  size_t n = h->interval_count;
  size_t merged = 0;
  size_t i;
  uint64_t busy = 0;

  h->pass_count += count;
  for (i = 0; i < count; ++i)
  {
    if ((records[i].flags & (PLP_GPU_PASS_NO_TIMING | PLP_GPU_PASS_VIEW)) || records[i].end_us <= records[i].begin_us)
      continue;
    intervals[n].begin = records[i].begin_us;
    intervals[n].end = records[i].end_us;
    ++n;
  }

  qsort(intervals, n, sizeof(*intervals), plp_compare_intervals);
  for (i = 0; i < n; ++i)
  {
    if (!merged || intervals[i].begin > intervals[merged - 1].end)
      intervals[merged++] = intervals[i];
    else if (intervals[i].end > intervals[merged - 1].end)
      intervals[merged - 1].end = intervals[i].end;
  }

  h->interval_count = merged;
  for (i = 0; i < merged; ++i)
    busy += intervals[i].end - intervals[i].begin;
  return busy;
}

/* Frames with no GPU work (start-up, a loading screen) get no results: once a much newer frame has its results, or
   at shutdown, they are sent again without GpuPending so the viewer stops waiting for them. */
static void plp_settle_gpu(plp_buffer* b, plp_buffer* live)
{
  uint64_t index;
  uint64_t upto;

  if (g.gpu_settle_all)
    upto = g.last_sent_frame;
  else if (g.gpu_newest_frame > PLP_GPU_SETTLE_FRAMES)
    upto = g.gpu_newest_frame - PLP_GPU_SETTLE_FRAMES;
  else
    return;

  for (index = g.last_sent_frame; index > 0 && index + PLP_FRAME_RING > g.last_sent_frame; --index)
  {
    plp_sent_frame* f = &g.sent_frames[index % PLP_FRAME_RING];
    if (index > upto || f->index != index || !(f->flags & PPRF_FRAME_GPU_PENDING))
      continue;
    f->flags = (uint16_t)(f->flags & ~PPRF_FRAME_GPU_PENDING);
    f->live_flags = (uint16_t)(f->live_flags & ~PPRF_FRAME_GPU_PENDING);
    plp_write_frame_packet(b, f->index, f->begin_us, f->end_us, f->gpu_us, f->flags);
    if (live)
      plp_write_frame_packet(live, f->index, f->begin_us, f->end_us, f->gpu_us, f->live_flags);
  }
}

/* Sends the GPU passes of every frame sent so far, and those frames again with their GPU time. */
static void plp_flush_gpu(plp_buffer* b, plp_buffer* live, const plp_live_filter* filter)
{
  size_t i = 0;
  size_t kept = 0;
  size_t ready = 0;

  if (g.gpu_record_count == 0)
  {
    plp_settle_gpu(b, live);
    return;
  }

  /* the passes of frames not sent yet stay; the rest go out, grouped by frame */
  qsort(g.gpu_records, g.gpu_record_count, sizeof(plp_gpu_record), plp_compare_gpu_records);
  while (ready < g.gpu_record_count && g.gpu_records[ready].frame_index <= g.last_sent_frame)
    ++ready;

  while (i < ready)
  {
    const uint64_t frame_index = g.gpu_records[i].frame_index;
    plp_sent_frame* f = plp_find_sent_frame(frame_index);
    size_t first = i;
    size_t n;

    while (i < ready && g.gpu_records[i].frame_index == frame_index)
      ++i;
    n = i - first;

    if (!f)
    {
      g.stats.gpu_passes_dropped += n;
      continue;
    }

    if (!plp_reserve_gpu_history(&f->history, n))
    {
      g.stats.gpu_passes_dropped += n;
      f->flags |= PPRF_FRAME_TRUNCATED;
      f->live_flags |= PPRF_FRAME_TRUNCATED;
    }
    else
    {
      int pass;
      size_t p = plp_begin_packet(b, PPRF_GPU, 0);
      size_t lp = 0;
      const int to_live = live && filter->detail != PPRF_DETAIL_SUMMARY;
      plp_buffer* outputs[2];
      int output_count = 0;
      int o;

      outputs[output_count++] = b;
      if (to_live)
      {
        lp = plp_begin_packet(live, PPRF_GPU, 0);
        outputs[output_count++] = live;
      }

      for (o = 0; o < output_count; ++o)
      {
        plp_var(outputs[o], frame_index);
        plp_u8(outputs[o], 0); /* GPU index */
        plp_var(outputs[o], n);
      }

      for (pass = 0; pass < (int)n; ++pass)
      {
        const plp_gpu_record* r = &g.gpu_records[first + (size_t)pass];
        const uint64_t begin = r->begin_us > f->begin_us ? r->begin_us : f->begin_us;
        const uint32_t occurrence = plp_gpu_name_slot(f->history.names, f->history.capacity, r->name_id)->count++;

        for (o = 0; o < output_count; ++o)
        {
          plp_var(outputs[o], r->name_id);
          plp_var(outputs[o], occurrence);
          plp_u8(outputs[o], r->queue);
          plp_var(outputs[o], plp_clamp32(begin - f->begin_us));
          plp_var(outputs[o], plp_clamp32(r->end_us > begin ? r->end_us - begin : 0));
          plp_var(outputs[o], 0); /* CPU time to record: not measured */
          plp_var(outputs[o], r->draws);
          plp_var(outputs[o], r->dispatches);
          plp_var(outputs[o], r->barriers);
          plp_u8(outputs[o], r->flags);
        }
      }

      plp_end_packet(b, p);
      if (to_live)
        plp_end_packet(live, lp);
      g.stats.gpu_passes_sent += n;
      f->gpu_us = plp_busy_us(&f->history, &g.gpu_records[first], n);
    }

    if (frame_index > g.gpu_newest_frame)
      g.gpu_newest_frame = frame_index;

    /* The latest frame packet carries the union across all its accepted batches. */
    f->flags = (uint16_t)(f->flags & ~PPRF_FRAME_GPU_PENDING);
    f->live_flags = (uint16_t)(f->live_flags & ~PPRF_FRAME_GPU_PENDING);
    plp_write_frame_packet(b, f->index, f->begin_us, f->end_us, f->gpu_us, f->flags);
    if (live)
      plp_write_frame_packet(live, f->index, f->begin_us, f->end_us, f->gpu_us, f->live_flags);
  }

  for (i = ready; i < g.gpu_record_count; ++i)
    g.gpu_records[kept++] = g.gpu_records[i];
  g.gpu_record_count = kept;
  g.gpu_last_valid = 0;
  plp_settle_gpu(b, live);
}

/* ---- frames (g.lock held) ---- */

/* Encodes 'frame' in full into 'b' and, when 'live' is given, filtered by 'filter' into 'live'. Then its hitch, its
   memory and the GPU passes that are ready. */
static void plp_encode_frame(plp_buffer* b, const plp_frame_info* frame, plp_buffer* live, const plp_live_filter* filter)
{
  static plp_record* records;
  static size_t record_capacity;

  plp_thread* t;
  const uint64_t cpu_us = frame->end_us - frame->begin_us;
  const int hitch = (double)plp_clamp32(cpu_us) / 1000.0 > g.config.frame_budget_ms * 2.0;
  plp_culprit culprits[3];
  uint16_t frame_flags = (uint16_t)((hitch ? PPRF_FRAME_HITCH : 0) | (g.gpu_active ? PPRF_FRAME_GPU_PENDING : 0));
  uint16_t live_flags = frame_flags;
  /* the Frame packet goes first; its Straddle flag is patched once the scopes are known */
  const size_t frame_packet = plp_write_frame_packet(b, frame->index, frame->begin_us, frame->end_us, 0, frame_flags);
  const size_t live_packet = live ? plp_write_frame_packet(live, frame->index, frame->begin_us, frame->end_us, 0, live_flags) : 0;

  memset(culprits, 0, sizeof(culprits));

  for (t = g.threads; t; t = t->next)
  {
    size_t count = plp_take_records(t, frame->end_us, &records, &record_capacity);
    size_t kept = 0;
    size_t i;

    for (i = 0; i < count; ++i)
    {
      plp_record r = records[i];
      /* Apply the threshold to the original span. The file, live timeline and hitch math share the same slice. */
      if (r.end_us < r.begin_us || r.end_us - r.begin_us < g.config.min_scope_us)
        continue;
      r.straddle = r.begin_us < frame->begin_us;
      if (r.straddle && r.end_us <= frame->begin_us)
        continue;
      if (r.straddle)
        r.begin_us = frame->begin_us;
      if (r.end_us > frame->end_us)
        r.end_us = frame->end_us;
      records[kept++] = r;
    }
    count = kept;

    if (count == 0)
      continue;

    qsort(records, count, sizeof(plp_record), plp_compare_records);

    g.stats.scopes_sent += plp_encode_scopes(b, frame, t, records, count, PLP_MAX_DEPTH, &frame_flags);
    if (live && (filter->thread_mask & plp_thread_mask_bit(t->kind)))
      plp_encode_scopes(live, frame, t, records, count, filter->max_depth, &live_flags);

    if (t->kind == PLP_THREAD_MAIN)
      plp_main_thread_times(records, count, hitch ? culprits : NULL);
  }

  plp_patch_frame_flags(b, frame_packet, frame_flags);
  plp_encode_counters(b, frame);
  if (hitch)
    plp_encode_hitch(b, frame->index, (float)plp_clamp32(cpu_us) / 1000.0f, culprits);
  if (frame->memory)
    plp_encode_memory(b, frame->index, frame->memory);

  if (live)
  {
    plp_patch_frame_flags(live, live_packet, live_flags);
    plp_encode_counters(live, frame);
    if (hitch)
      plp_encode_hitch(live, frame->index, (float)plp_clamp32(cpu_us) / 1000.0f, culprits);
    if (frame->memory && filter->detail >= PPRF_DETAIL_FULL)
      plp_encode_memory(live, frame->index, frame->memory);
  }

  ++g.stats.frames_sent;
  g.stats.hitches_sent += hitch ? 1u : 0u;
  g.stats.memory_packets_sent += frame->memory ? 1u : 0u;

  /* remembered for GPU passes that arrive later */
  {
    plp_sent_frame* f = &g.sent_frames[frame->index % PLP_FRAME_RING];
    plp_reset_gpu_history(&f->history, 0);
    f->index = frame->index;
    f->begin_us = frame->begin_us;
    f->end_us = frame->end_us;
    f->flags = frame_flags;
    f->live_flags = live_flags;
    f->gpu_us = 0;
    if (frame->index > g.last_sent_frame)
      g.last_sent_frame = frame->index;
  }

  plp_flush_gpu(b, live, filter);
}

/* ---- output ---- */

static void plp_write_file(const uint8_t* bytes, size_t count)
{
  if (!g.file || g.file_error || count == 0)
    return;

  if (fwrite(bytes, 1, count, g.file) == count)
    g.stats.bytes_written += count;
  else
    g.file_error = 1;
}

/* Always admit core frames first. Keep at least half the outbox free when
   adding optional data. Retry deferred definitions before any dependent row. */
static int plp_queue_optional(const uint8_t* bytes, size_t size)
{
  if (net.outbox.size + size > g.config.max_outbox_bytes / 2 || !plp_reserve(&net.outbox, size))
    return 0;
  plp_bytes(&net.outbox, bytes, size);
  return 1;
}

static void plp_flush_groups(uint64_t frame, int live)
{
  uint32_t i;
  uint32_t* cursor = live ? &tabs.live_cursor : &tabs.file_cursor;
  const unsigned slot = (unsigned)(frame & 1);
  while (*cursor < tabs.count)
  {
    const plp_group_state* group = &tabs.groups[*cursor];
    if (!live)
      plp_write_file(group->descriptor, group->size);
    else if (!plp_queue_optional(group->descriptor, group->size))
      break;
    ++*cursor;
  }
  for (i = 0; i < tabs.count; ++i)
  {
    const plp_group_state* group = &tabs.groups[i];
    if (group->sample[slot].frame != frame)
      continue;
    if (!live)
      plp_write_file(group->sample[slot].bytes, group->sample[slot].size);
    else if (i >= *cursor || !plp_queue_optional(group->sample[slot].bytes, group->sample[slot].size))
      ++tabs.live_drops;
  }
}

/* Queues encoded bytes for the connected viewer, unless it unsubscribed. The first queue after a connect starts with
   the handshake, the first one after a resubscribe with the metadata held back meanwhile. */
static void plp_queue_live(const uint8_t* bytes, size_t count, uint64_t frame)
{
  plp_lock_acquire(&net.lock);

  if (net.connected && net.subscribed)
  {
    if (net.needs_handshake || net.needs_resync)
    {
      plp_buffer handshake = {0};

      if (net.needs_handshake)
      {
        net.outbox.size = 0;
        plp_encode_hello(&handshake, g.has_pending ? g.pending.index : g.frame_index, net.detail);
      }
      net.needs_handshake = 0;
      net.needs_resync = 0;
      tabs.live_cursor = 0;

      plp_encode_threads(&handshake);
      plp_encode_strings(&handshake, 1, g.strings_sent);
      plp_bytes(&net.outbox, handshake.data, handshake.size);
      free(handshake.data);
    }

    if (frame && net.outbox.size + count > g.config.max_outbox_bytes)
      ++g.stats.frames_dropped;
    else
    {
      plp_bytes(&net.outbox, bytes, count);
      if (frame && tabs.count)
        plp_flush_groups(frame, 1);
    }
  }

  plp_lock_release(&net.lock);
}

/* Encodes changed threads and new strings, then either 'frame' or one marker, and sends them to the file and the viewer. */
static void plp_flush_locked(const plp_frame_info* frame, uint8_t marker_category, uint32_t marker_text, uint64_t marker_time)
{
  plp_buffer* b = &g.encoded;
  plp_buffer* live = NULL;
  plp_live_filter filter;
  size_t metadata_size;
  int connected;

  b->size = 0;

  /* what the viewer asked for; read once, a change arriving meanwhile applies from the next frame */
  plp_lock_acquire(&net.lock);
  connected = net.connected;
  filter.max_depth = net.detail == PPRF_DETAIL_SUMMARY ? 0 : net.detail == PPRF_DETAIL_FRAME ? PLP_FRAME_DETAIL_DEPTH : PLP_MAX_DEPTH;
  filter.thread_mask = net.thread_mask;
  filter.detail = net.detail;
  if (connected && net.subscribed && (filter.max_depth < PLP_MAX_DEPTH || filter.thread_mask != PPRF_THREAD_MASK_ALL))
  {
    live = &g.live_encoded;
    live->size = 0;
  }
  plp_lock_release(&net.lock);

  if (g.threads_dirty)
  {
    plp_encode_threads(b);
    g.threads_dirty = 0;
  }

  /* strings first, so every id in the packets below is defined */
  if (g.string_count > g.strings_sent)
  {
    plp_encode_strings(b, g.strings_sent + 1, g.string_count);
    g.strings_sent = g.string_count;
  }

  metadata_size = b->size;

  if (frame)
  {
    plp_encode_frame(b, frame, live, &filter);
  }
  else if (marker_text != 0)
  {
    const size_t p = plp_begin_packet(b, PPRF_MARKER, 0);
    plp_var(b, g.frame_index);
    plp_var(b, marker_time);
    plp_u8(b, marker_category);
    plp_var(b, marker_text);
    plp_end_packet(b, p);
  }

  plp_write_file(b->data, b->size);
  if (frame && g.file && tabs.count)
    plp_flush_groups(frame->index, 0);

  if (!connected)
    return;

  /* metadata is never dropped for a slow viewer (a stopped one gets it again on resubscribe), frames may be */
  plp_queue_live(b->data, metadata_size, 0);
  if (live && frame)
    plp_queue_live(live->data, live->size, frame->index);
  else
    plp_queue_live(b->data + metadata_size, b->size - metadata_size, frame ? frame->index : 0);
}

/* ---- live server ---- */

static void plp_handle_control(const uint8_t* data, size_t size, size_t* consumed)
{
  *consumed = 0;

  while (size - *consumed >= PPRF_HEADER_SIZE)
  {
    const uint8_t* h = data + *consumed;
    const uint32_t payload = (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 24);
    const uint8_t* body = h + PPRF_HEADER_SIZE;

    if (size - *consumed - PPRF_HEADER_SIZE < payload)
      return;

    if (h[1] == PPRF_VERSION)
    {
      if (h[0] == PPRF_SUBSCRIBE && payload >= 2)
      {
        /* detail and thread mask; maxKBPerFrame and the counter filter are not supported and ignored */
        plp_lock_acquire(&net.lock);
        net.subscribed = 1;
        net.detail = body[0];
        net.thread_mask = body[1];
        plp_lock_release(&net.lock);
      }
      else if (h[0] == PPRF_UNSUBSCRIBE)
      {
        plp_lock_acquire(&net.lock);
        net.subscribed = 0;
        net.needs_resync = 1;
        plp_lock_release(&net.lock);
      }
      else if (h[0] == PPRF_SET_THRESHOLD && payload >= 4)
      {
        float ms;
        uint32_t u = (uint32_t)body[0] | ((uint32_t)body[1] << 8) | ((uint32_t)body[2] << 16) | ((uint32_t)body[3] << 24);
        memcpy(&ms, &u, sizeof(ms));

        plp_lock_acquire(&g.lock);
        g.discard_threshold_ms = ms;
        g.config.min_scope_us = ms > 0 ? (uint32_t)(ms * 1000.0f) : 0;
        plp_lock_release(&g.lock);
      }
      else if (h[0] == PPRF_BOOKMARK && payload >= 1)
      {
        /* text string (var length + bytes), then the category; short texts only, longer ones are cut */
        char text[256];
        uint64_t len = 0;
        uint32_t shift = 0;
        uint32_t i = 0;

        while (i < payload && shift < 64)
        {
          const uint8_t byte = body[i++];
          len |= (uint64_t)(byte & 0x7F) << shift;
          shift += 7;
          if ((byte & 0x80) == 0)
            break;
        }

        if (i + len < payload)
        {
          const size_t copy = len < sizeof(text) - 1 ? (size_t)len : sizeof(text) - 1;
          memcpy(text, body + i, copy);
          text[copy] = 0;
          plp_marker((plp_marker_category)body[i + len], text);
        }
      }
    }

    *consumed += PPRF_HEADER_SIZE + payload;
  }
}

static int plp_send_all(plp_socket s, const uint8_t* data, size_t size)
{
  while (size > 0)
  {
    const int chunk = size > 1u << 20 ? 1 << 20 : (int)size;
    const int sent = (int)send(s, (const char*)data, chunk, 0);
    if (sent <= 0)
      return 0;
    data += sent;
    size -= (size_t)sent;
  }
  return 1;
}

static void plp_disconnect(void)
{
  plp_lock_acquire(&net.lock);
  if (net.client != PLP_INVALID_SOCKET)
    plp_close_socket(net.client);
  net.client = PLP_INVALID_SOCKET;
  net.connected = 0;
  net.outbox.size = 0;
  plp_lock_release(&net.lock);
}

/* Returns 1 when 's' has data to read within 'timeout_ms'. */
static int plp_wait_readable(plp_socket s, int timeout_ms)
{
#if defined(_WIN32)
  WSAPOLLFD pfd;
  pfd.fd = s;
  pfd.events = POLLRDNORM;
  pfd.revents = 0;
  return WSAPoll(&pfd, 1, timeout_ms) > 0;
#else
  struct pollfd pfd;
  pfd.fd = s;
  pfd.events = POLLIN;
  pfd.revents = 0;
  return poll(&pfd, 1, timeout_ms) > 0;
#endif
}

#if defined(_WIN32)
static DWORD WINAPI plp_server_main(LPVOID unused)
#else
static void* plp_server_main(void* unused)
#endif
{
  plp_buffer sending = {0};
  uint8_t control[4096];
  size_t control_size = 0;

  (void)unused;

  for (;;)
  {
    plp_socket client;
    int stop;

    plp_lock_acquire(&net.lock);
    stop = net.stop;
    client = net.client;
    plp_lock_release(&net.lock);

    if (stop)
      break;

    if (client == PLP_INVALID_SOCKET)
    {
      if (plp_wait_readable(net.listener, 50))
      {
        plp_socket accepted = accept(net.listener, NULL, NULL);
        if (accepted != PLP_INVALID_SOCKET)
        {
          int on = 1;
          setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, sizeof(on));

          plp_lock_acquire(&net.lock);
          net.client = accepted;
          net.connected = 1;
          net.needs_handshake = 1;
          net.subscribed = 1;
          net.needs_resync = 0;
          net.detail = PPRF_DETAIL_FULL;
          net.thread_mask = PPRF_THREAD_MASK_ALL;
          plp_lock_release(&net.lock);

          control_size = 0;
        }
      }
      continue;
    }

    /* take the outbox and send it without holding the lock */
    plp_lock_acquire(&net.lock);
    {
      plp_buffer swap = net.outbox;
      net.outbox = sending;
      net.outbox.size = 0;
      sending = swap;
    }
    plp_lock_release(&net.lock);

    if (sending.size > 0)
    {
      if (!plp_send_all(client, sending.data, sending.size))
      {
        plp_disconnect();
        continue;
      }

      plp_lock_acquire(&net.lock);
      net.bytes_sent += sending.size;
      plp_lock_release(&net.lock);
    }
    sending.size = 0;

    if (plp_wait_readable(client, 5))
    {
      const int received = (int)recv(client, (char*)control + control_size, (int)(sizeof(control) - control_size), 0);
      size_t consumed = 0;

      if (received <= 0)
      {
        plp_disconnect();
        continue;
      }

      control_size += (size_t)received;
      plp_handle_control(control, control_size, &consumed);
      memmove(control, control + consumed, control_size - consumed);
      control_size -= consumed;

      /* a control packet larger than the buffer can never complete */
      if (control_size == sizeof(control))
        plp_disconnect();
    }
  }

  free(sending.data);
#if defined(_WIN32)
  return 0;
#else
  return NULL;
#endif
}

/* Opens a listening socket on the first free port of 'port' to 'port' + 9 and starts the server thread. */
static int plp_start_server(uint16_t port)
{
  struct sockaddr_in address;
  int on = 1;
  int attempt;

#if defined(_WIN32)
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    return 0;
#endif

  for (attempt = 0; attempt < PLP_PORT_ATTEMPTS && (uint32_t)port + (uint32_t)attempt <= 0xFFFFu; ++attempt)
  {
    const uint16_t candidate = (uint16_t)(port + attempt);

    net.listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (net.listener == PLP_INVALID_SOCKET)
      break;

    /* SO_REUSEADDR lets a restarted app bind past TIME_WAIT; on Windows it would let two apps share a port, so it is
       left off there (an exclusive bind is the default) */
#if !defined(_WIN32)
    setsockopt(net.listener, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof(on));
#else
    (void)on;
#endif

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
#if defined(PLP_ALLOW_REMOTE) && PLP_ALLOW_REMOTE
    address.sin_addr.s_addr = htonl(INADDR_ANY);
#else
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#endif
    address.sin_port = htons(candidate);

    if (bind(net.listener, (struct sockaddr*)&address, sizeof(address)) == 0 && listen(net.listener, 1) == 0)
    {
      net.port = candidate;
      break;
    }

    plp_close_socket(net.listener);
    net.listener = PLP_INVALID_SOCKET;
  }

  if (net.listener == PLP_INVALID_SOCKET)
  {
#if defined(_WIN32)
    WSACleanup();
#endif
    return 0;
  }

  net.stop = 0;
  net.bytes_sent = 0;

#if defined(_WIN32)
  net.thread = CreateThread(NULL, 0, plp_server_main, NULL, 0, NULL);
  return net.thread != NULL;
#else
  net.has_thread = pthread_create(&net.thread, NULL, plp_server_main, NULL) == 0;
  return net.has_thread;
#endif
}

static void plp_stop_server(void)
{
  if (net.listener == PLP_INVALID_SOCKET)
    return;

  plp_lock_acquire(&net.lock);
  net.stop = 1;
  plp_lock_release(&net.lock);

#if defined(_WIN32)
  if (net.thread)
  {
    WaitForSingleObject(net.thread, INFINITE);
    CloseHandle(net.thread);
    net.thread = NULL;
  }
#else
  if (net.has_thread)
  {
    pthread_join(net.thread, NULL);
    net.has_thread = 0;
  }
#endif

  plp_disconnect();
  plp_close_socket(net.listener);
  net.listener = PLP_INVALID_SOCKET;
  net.port = 0;

  free(net.outbox.data);
  net.outbox.data = NULL;
  net.outbox.capacity = 0;

#if defined(_WIN32)
  WSACleanup();
#endif
}

/* ---- public API ---- */

void plp_config_defaults(plp_config* config)
{
  memset(config, 0, sizeof(*config));
  config->app_name = "Application";
  config->platform = NULL;
  config->frame_budget_ms = 1000.0 / 60.0;
  config->listen_port = PLP_DEFAULT_PORT;
  config->capture_path = NULL;
  config->min_scope_us = 0;
  config->max_outbox_bytes = 64u * 1024u * 1024u;
}

int plp_init(const plp_config* config)
{
  plp_config defaults;
  plp_thread* main_thread;
  uint8_t header[8];

  if (!config)
  {
    plp_config_defaults(&defaults);
    config = &defaults;
  }

  plp_lock_acquire(&g.lock);

  if (g.running)
  {
    plp_lock_release(&g.lock);
    return -1;
  }

  g.config = *config;
  memset(&tabs, 0, sizeof(tabs));
  snprintf(g.app_name, sizeof(g.app_name), "%s", config->app_name ? config->app_name : "Application");
  snprintf(g.platform, sizeof(g.platform), "%s", config->platform ? config->platform : plp_os_name());
  g.config.app_name = g.app_name;
  g.config.platform = g.platform;
  g.config.capture_path = NULL;
  g.discard_threshold_ms = (float)config->min_scope_us / 1000.0f;
  memset(&g.stats, 0, sizeof(g.stats));
  g.file_error = 0;

  if (config->capture_path)
  {
    g.file = fopen(config->capture_path, "wb");
    if (!g.file)
    {
      plp_lock_release(&g.lock);
      return -1;
    }
  }

  g.main_frames = 0;
  if (g.usual)
    memset(g.usual, 0, g.usual_capacity * sizeof(*g.usual));
  g.frame_index = 1;
  g.frame_begin_us = plp_now_us();
  g.has_pending = 0;
  g.counter_count = 0;
  g.running = 1;

  /* GPU timing starts over: a new session needs a new calibration point */
  memset(g.gpu_calibration, 0, sizeof(g.gpu_calibration));
  memset(g.sent_frames, 0, sizeof(g.sent_frames));
  g.gpu_active = 0;
  g.gpu_frame = 0;
  g.gpu_record_count = 0;
  g.gpu_last_valid = 0;
  g.last_sent_frame = 0;
  g.gpu_newest_frame = 0;
  g.gpu_settle_all = 0;

  /* strings and threads outlive a shutdown, so cached string ids stay valid; a new session sends them again */
  g.strings_sent = 0;
  g.threads_dirty = 1;
  {
    plp_thread* t;
    for (t = g.threads; t; t = t->next)
    {
      plp_lock_acquire(&t->lock);
      t->record_count = 0;
      t->session_begin_us = g.frame_begin_us;
      plp_lock_release(&t->lock);
    }
  }

  if (g.file)
  {
    plp_buffer hello = {0};

    header[0] = 'P';
    header[1] = 'P';
    header[2] = 'R';
    header[3] = 'F';
    header[4] = PPRF_VERSION;
    header[5] = header[6] = header[7] = 0;
    plp_write_file(header, sizeof(header));

    plp_encode_hello(&hello, g.frame_index, PPRF_DETAIL_FULL); /* the file always gets everything */
    plp_write_file(hello.data, hello.size);
    free(hello.data);
  }

  plp_lock_release(&g.lock);

  main_thread = plp_get_thread();
  if (main_thread)
  {
    plp_lock_acquire(&g.lock);
    main_thread->kind = PLP_THREAD_MAIN;
    main_thread->name_id = plp_intern_locked("Main Thread");
    g.threads_dirty = 1;
    plp_lock_release(&g.lock);
  }

  if (config->listen_port != 0 && !plp_start_server(config->listen_port))
  {
    plp_shutdown();
    return -1;
  }

  return 0;
}

void plp_shutdown(void)
{
  (void)plp_shutdown_checked();
}

int plp_shutdown_checked(void)
{
  int result;
  /* the last frame ends now: joining the server thread below takes tens of milliseconds and is not frame time */
  const uint64_t end_us = plp_now_us();
  plp_frame_info last;

  plp_stop_server();

  plp_lock_acquire(&g.lock);

  if (!g.running)
  {
    plp_lock_release(&g.lock);
    return -1;
  }

  /* the pending frame and the current one, including the caller's own open scopes up to shutdown */
  if (g.has_pending)
  {
    plp_flush_locked(&g.pending, 0, 0, 0);
    free(g.pending.counters);
    g.has_pending = 0;
  }

  last.index = g.frame_index;
  last.begin_us = g.frame_begin_us;
  last.end_us = end_us > last.begin_us ? end_us : last.begin_us;
  last.counters = g.counters;
  last.counter_count = g.counter_count;
  last.memory = plp_take_memory_snapshot(&g.last_memory, last.end_us, 1);
  g.gpu_settle_all = 1; /* the capture closes: results that have not arrived never will */
  plp_flush_locked(&last, 0, 0, 0);

  /* passes for frames that never closed cannot be placed */
  g.stats.gpu_passes_dropped += g.gpu_record_count;
  {
    size_t i;
    for (i = 0; i < PLP_FRAME_RING; ++i)
      plp_reset_gpu_history(&g.sent_frames[i].history, 1);
  }
  g.gpu_record_count = 0;
  g.gpu_last_valid = 0;

  if (g.file)
  {
    plp_buffer goodbye = {0};
    plp_end_packet(&goodbye, plp_begin_packet(&goodbye, PPRF_GOODBYE, 0));
    plp_write_file(goodbye.data, goodbye.size);
    free(goodbye.data);

    /* Buffered output can fail long after fwrite accepted the last packet. Always close the stream. */
    if (fflush(g.file) != 0 || ferror(g.file))
      g.file_error = 1;
    if (fclose(g.file) != 0)
      g.file_error = 1;
    g.file = NULL;
  }

  g.running = 0;
  g.counter_count = 0;
  result = g.file_error ? -1 : 0;

  plp_lock_release(&g.lock);
  return result;
}

void plp_frame(void)
{
  const uint64_t now = plp_now_us();

  plp_lock_acquire(&g.lock);

  if (!g.running)
  {
    plp_lock_release(&g.lock);
    return;
  }

  /* the frame closed one call ago has waited a frame for late scopes; send it now */
  if (g.has_pending)
  {
    plp_flush_locked(&g.pending, 0, 0, 0);
    free(g.pending.counters);
    g.has_pending = 0;
  }

  g.pending.index = g.frame_index;
  g.pending.begin_us = g.frame_begin_us;
  g.pending.end_us = now;
  g.pending.counters = g.counters;
  g.pending.counter_count = g.counter_count;
  g.pending.memory = plp_take_memory_snapshot(&g.pending_memory, now, 0);
  g.has_pending = 1;

  g.counters = NULL;
  g.counter_count = 0;
  g.counter_capacity = 0;

  ++g.frame_index;
  g.frame_begin_us = now;

  plp_lock_release(&g.lock);
}

uint32_t plp_string(const char* text)
{
  uint32_t id;
  plp_lock_acquire(&g.lock);
  id = plp_intern_locked(text);
  plp_lock_release(&g.lock);
  return id;
}

void plp_set_thread_name(const char* name, plp_thread_kind kind)
{
  plp_thread* t = plp_get_thread();
  if (!t)
    return;

  plp_lock_acquire(&g.lock);
  t->name_id = plp_intern_locked(name);
  t->kind = (uint8_t)kind;
  g.threads_dirty = 1;
  plp_lock_release(&g.lock);
}

void plp_scope_begin(uint32_t name_id)
{
  plp_thread* t = plp_get_thread();
  if (!t)
    return;

  if (t->depth < PLP_MAX_DEPTH)
  {
    t->stack[t->depth].name_id = name_id;
    t->stack[t->depth].begin_us = plp_now_us();
  }
  else
  {
    ++t->overflow;
  }

  ++t->depth;
}

void plp_scope_end(void)
{
  plp_thread* t = t_thread;
  plp_record record;

  if (!t || t->depth == 0)
    return;

  --t->depth;
  if (t->depth >= PLP_MAX_DEPTH)
    return;

  record.name_id = t->stack[t->depth].name_id;
  record.begin_us = t->stack[t->depth].begin_us;
  record.end_us = plp_now_us();
  record.straddle = 0;

  plp_lock_acquire(&t->lock);
  if (record.begin_us < t->session_begin_us)
  {
    plp_lock_release(&t->lock);
    return;
  }
  record.depth = plp_session_depth(t, t->depth);

  if (t->record_count == t->record_capacity)
  {
    const size_t capacity = t->record_capacity ? t->record_capacity * 2 : 1024;
    plp_record* records = (plp_record*)realloc(t->records, capacity * sizeof(plp_record));
    if (!records)
    {
      plp_lock_release(&t->lock);
      return;
    }
    t->records = records;
    t->record_capacity = capacity;
  }

  t->records[t->record_count++] = record;

  plp_lock_release(&t->lock);
}

void plp_counter(const char* name, double value)
{
  uint32_t id;
  size_t i;

  plp_lock_acquire(&g.lock);

  id = plp_intern_locked(name);
  if (id == 0)
  {
    plp_lock_release(&g.lock);
    return;
  }

  for (i = 0; i < g.counter_count; ++i)
  {
    if (g.counters[i].name_id == id)
    {
      g.counters[i].value = value;
      plp_lock_release(&g.lock);
      return;
    }
  }

  if (g.counter_count == g.counter_capacity)
  {
    const size_t capacity = g.counter_capacity ? g.counter_capacity * 2 : 32;
    plp_counter_value* counters = (plp_counter_value*)realloc(g.counters, capacity * sizeof(plp_counter_value));
    if (!counters)
    {
      plp_lock_release(&g.lock);
      return;
    }
    g.counters = counters;
    g.counter_capacity = capacity;
  }

  g.counters[g.counter_count].name_id = id;
  g.counters[g.counter_count].value = value;
  ++g.counter_count;

  plp_lock_release(&g.lock);
}

void plp_marker(plp_marker_category category, const char* text)
{
  const uint64_t now = plp_now_us();

  plp_lock_acquire(&g.lock);

  if (g.running)
  {
    const uint32_t id = plp_intern_locked(text);
    if (id != 0)
      plp_flush_locked(NULL, (uint8_t)category, id, now);
  }

  plp_lock_release(&g.lock);
}

uint64_t plp_time_us(void)
{
  return plp_now_us();
}

uint64_t plp_frame_index(void)
{
  uint64_t index;
  plp_lock_acquire(&g.lock);
  index = g.frame_index;
  plp_lock_release(&g.lock);
  return index;
}

/* ---- GPU ---- */

static void plp_set_calibration(int slot, uint64_t cpu_us, uint64_t gpu_ticks, uint64_t ticks_per_second)
{
  if (ticks_per_second == 0)
    return;

  plp_lock_acquire(&g.lock);
  g.gpu_calibration[slot].valid = 1;
  g.gpu_calibration[slot].cpu_us = cpu_us;
  g.gpu_calibration[slot].gpu_ticks = gpu_ticks;
  g.gpu_calibration[slot].ticks_per_second = ticks_per_second;
  g.gpu_active = g.running;
  plp_lock_release(&g.lock);
}

void plp_gpu_calibrate(uint64_t cpu_us, uint64_t gpu_ticks, uint64_t ticks_per_second)
{
  plp_set_calibration(PLP_GPU_QUEUES, cpu_us, gpu_ticks, ticks_per_second);
}

void plp_gpu_calibrate_queue(plp_gpu_queue queue, uint64_t cpu_us, uint64_t gpu_ticks, uint64_t ticks_per_second)
{
  if ((unsigned)queue < PLP_GPU_QUEUES)
    plp_set_calibration((int)queue, cpu_us, gpu_ticks, ticks_per_second);
}

void plp_gpu_frame(uint64_t frame_index)
{
  plp_lock_acquire(&g.lock);
  g.gpu_frame = frame_index;
  plp_lock_release(&g.lock);
}

/* GPU ticks to the SDK clock with a calibration point, without overflowing for hours of ticks. */
static uint64_t plp_gpu_to_us(const plp_gpu_calibration* c, uint64_t ticks)
{
  const uint64_t f = c->ticks_per_second;
  if (ticks >= c->gpu_ticks)
  {
    const uint64_t d = ticks - c->gpu_ticks;
    return c->cpu_us + d / f * 1000000u + d % f * 1000000u / f;
  }
  else
  {
    const uint64_t d = c->gpu_ticks - ticks;
    const uint64_t us = d / f * 1000000u + d % f * 1000000u / f;
    return us < c->cpu_us ? c->cpu_us - us : 0;
  }
}

void plp_gpu_pass_id(plp_gpu_queue queue, uint32_t name_id, uint64_t begin_ticks, uint64_t end_ticks, uint32_t flags)
{
  const plp_gpu_calibration* c;
  plp_gpu_record r;

  plp_lock_acquire(&g.lock);

  if (!g.running || (unsigned)queue >= PLP_GPU_QUEUES)
  {
    plp_lock_release(&g.lock);
    return;
  }

  c = g.gpu_calibration[queue].valid ? &g.gpu_calibration[queue] : &g.gpu_calibration[PLP_GPU_QUEUES];
  if (!c->valid || g.gpu_record_count >= PLP_MAX_GPU_RECORDS)
  {
    ++g.stats.gpu_passes_dropped;
    g.gpu_last_valid = 0;
    plp_lock_release(&g.lock);
    return;
  }

  memset(&r, 0, sizeof(r));
  r.name_id = name_id;
  r.queue = (uint8_t)queue;
  r.flags = (uint8_t)flags;
  r.begin_us = plp_gpu_to_us(c, begin_ticks);
  r.end_us = end_ticks > begin_ticks ? plp_gpu_to_us(c, end_ticks) : r.begin_us;
  r.frame_index = g.gpu_frame != 0 ? g.gpu_frame : plp_frame_at(r.begin_us);

  if (r.frame_index == 0)
  {
    ++g.stats.gpu_passes_dropped;
    g.gpu_last_valid = 0;
    plp_lock_release(&g.lock);
    return;
  }

  if (g.gpu_record_count == g.gpu_record_capacity)
  {
    const size_t capacity = g.gpu_record_capacity ? g.gpu_record_capacity * 2 : 256;
    plp_gpu_record* grown = (plp_gpu_record*)realloc(g.gpu_records, capacity * sizeof(plp_gpu_record));
    if (!grown)
    {
      ++g.stats.gpu_passes_dropped;
      g.gpu_last_valid = 0;
      plp_lock_release(&g.lock);
      return;
    }
    g.gpu_records = grown;
    g.gpu_record_capacity = capacity;
  }

  g.gpu_records[g.gpu_record_count++] = r;
  g.gpu_last_valid = 1;

  plp_lock_release(&g.lock);
}

void plp_gpu_pass(plp_gpu_queue queue, const char* name, uint64_t begin_ticks, uint64_t end_ticks, uint32_t flags)
{
  plp_gpu_pass_id(queue, plp_string(name), begin_ticks, end_ticks, flags);
}

void plp_gpu_pass_counts(uint32_t draws, uint32_t dispatches, uint32_t barriers)
{
  plp_lock_acquire(&g.lock);
  if (g.gpu_last_valid && g.gpu_record_count > 0)
  {
    plp_gpu_record* r = &g.gpu_records[g.gpu_record_count - 1];
    r->draws = draws;
    r->dispatches = dispatches;
    r->barriers = barriers;
  }
  plp_lock_release(&g.lock);
}

/* ---- memory ---- */

/* Adds 'delta' bytes to category 'index' + 1 and its parents, raising their peaks. mem.lock held. */
static void plp_add_bytes_locked(uint32_t category, int64_t delta)
{
  mem.categories[category - 1].own_bytes += delta;
  while (category != 0)
  {
    plp_memory_category_state* c = &mem.categories[category - 1];
    c->bytes += delta;
    if (c->bytes > c->peak_bytes)
      c->peak_bytes = c->bytes;
    category = c->parent;
  }
}

/* Included by the C SDK. Only descriptor registration interns global strings.
   Hook storage is fixed, guarded by mem.lock, and never calls the application. */
typedef struct { uint64_t id, bytes; uint32_t group; } plp_tracked;
static plp_tracked tracked[4096];
static PLP_THREAD_LOCAL int inside_tracking;

static int plp_public_name(const char* s)
{
  unsigned i = 0;
  if (!s || !*s) return 0;
  while (i < 96 && s[i])
  {
    unsigned c = (unsigned char)s[i++];
    if (c < 32 || c == 127 || c == '\\' ||
        (c == ':' && s[i] != ':' && (i == 1 || s[i-2] != ':')) ||
        (c == '/' && (i == 1 || !s[i] || s[i] == '/')) ||
        (c == '.' && (i == 1 || s[i-2] == '/') && (s[i] == '.' || s[i] == '/' || !s[i]))) return 0;
    if (c >= 128)
    {
      unsigned n = c < 224 ? 1 : c < 240 ? 2 : 3;
      unsigned next = (unsigned char)s[i];
      if (c < 194 || c > 244 || (c == 224 && next < 160) || (c == 237 && next >= 160) ||
          (c == 240 && next < 144) || (c == 244 && next >= 144)) return 0;
      while (n--) if (i >= 96 || ((unsigned char)s[i++] & 192) != 128) return 0;
    }
  }
  return !s[i];
}

static uint32_t plp_public_id(const char* s)
{
  return plp_public_name(s) ? plp_string(s) : 0;
}

uint32_t plp_memory_stack(const plp_memory_site* sites, uint32_t depth)
{
  plp_path_record path = {0};
  uint32_t i, j;
  if (!sites || !depth || depth > 16) return 0;
  path.depth = depth;
  for (i = 0; i < depth; ++i)
  {
    if (!sites[i].key) return 0;
    path.sites[i].key = sites[i].key;
    if (plp_public_name(sites[i].function) && !strchr(sites[i].function, '/'))
      path.sites[i].function = plp_string(sites[i].function);
    if (plp_public_name(sites[i].file) && !strchr(sites[i].file, '/'))
      path.sites[i].file = plp_string(sites[i].file);
    path.sites[i].line = sites[i].line;
  }
  plp_lock_acquire(&mem.lock);
  for (i = 0; i < attribution.stacks; ++i)
  {
    const plp_path_record* p = &attribution.paths[i];
    if (p->depth != depth) continue;
    for (j = 0; j < depth && p->sites[j].key == sites[j].key; ++j) {}
    if (j == depth) break;
  }
  if (i == attribution.stacks && i < 128) attribution.paths[attribution.stacks++] = path;
  plp_lock_release(&mem.lock);
  return i < 128 ? i + 1 : 0;
}

int plp_memory_stack_period(uint32_t one_in)
{
  int ok;
  plp_lock_acquire(&mem.lock);
  ok = !attribution.groups && one_in > 0;
  if (ok) attribution.period = one_in;
  plp_lock_release(&mem.lock);
  return ok;
}

static int plp_track_change(int op, uint32_t category, uint64_t id, uint64_t bytes, uint32_t stack, const char* name)
{
  uint32_t i, slot = 4096;
  plp_group_record* row;
  plp_tracked* item;
  uint64_t old;
  int ok = 0;
  if (inside_tracking) return 0;
  inside_tracking = 1;
  plp_lock_acquire(&mem.lock);
  attribution.epoch = attribution_epoch;
  if (!id || bytes > INT64_MAX) goto done;
  for (i = 0; i < 4096; ++i)
  {
    uint32_t k = ((uint32_t)(id ^ (id >> 32)) + i) & 4095;
    if (tracked[k].id == id) { slot = k; break; }
    if (!tracked[k].id && slot == 4096) slot = k;
    if (!tracked[k].group) break;
  }
  if (slot == 4096) goto done;
  item = &tracked[slot];
  if (op == 0)
  {
    if (item->id || !category || category > mem.count || stack > attribution.stacks) goto done;
    if (!plp_public_name(name)) name = "";
    for (i = 0; i < attribution.groups; ++i)
    {
      row = &attribution.rows[i];
      if (row->category == category && row->stack == stack && strcmp(row->name, name) == 0) break;
    }
    if (i == 256) goto done;
    if (i == attribution.groups)
    {
      row = &attribution.rows[attribution.groups++];
      row->category = category; row->stack = stack;
      memcpy(row->name, name, strlen(name) + 1);
    }
  }
  else
  {
    if (!item->id) goto done;
    i = item->group - 1;
    category = attribution.rows[i].category;
  }
  row = &attribution.rows[i];
  old = item->bytes;
  if (bytes > old)
  {
    uint32_t parent = category;
    if (UINT64_MAX - row->acquired < bytes - old) goto done;
    while (parent)
    {
      if (mem.categories[parent-1].bytes > INT64_MAX - (int64_t)(bytes-old)) goto done;
      parent = mem.categories[parent-1].parent;
    }
    row->acquired += bytes - old;
  }
  else row->released += old - bytes;
  mem.categories[category - 1].source = PLP_CATEGORY_HOOK;
  plp_add_bytes_locked(category, (int64_t)bytes - (int64_t)old);
  row->bytes = row->bytes - old + bytes;
  item->bytes = bytes;
  if (op == 0)
  {
    item->id = id; item->group = i + 1;
    ++row->count; ++mem.categories[category-1].own_allocations; ++mem.categories[category-1].allocs;
  }
  if (op == 2)
  {
    item->id = 0; /* group remains a probe-chain tombstone */
    --row->count; --mem.categories[category-1].own_allocations; ++mem.categories[category-1].frees;
  }
  ok = 1;
done:
  if (!ok && attribution.dropped != UINT32_MAX) ++attribution.dropped;
  plp_lock_release(&mem.lock);
  inside_tracking = 0;
  return ok;
}

int plp_track_alloc(uint32_t category, uint64_t id, uint64_t bytes, uint32_t stack, const char* name)
{ return plp_track_change(0, category, id, bytes, stack, name); }
int plp_track_resize(uint64_t id, uint64_t bytes) { return plp_track_change(1, 0, id, bytes, 0, NULL); }
int plp_track_free(uint64_t id) { return plp_track_change(2, 0, id, 0, 0, NULL); }

int plp_memory_detail_reset(void)
{
  uint32_t i;
  plp_lock_acquire(&mem.lock);
  for (i = 0; i < attribution.groups; ++i)
    if (attribution.rows[i].count) { plp_lock_release(&mem.lock); return 0; }
  memset(&attribution, 0, sizeof(attribution));
  memset(tracked, 0, sizeof(tracked));
  if (!++attribution_epoch) ++attribution_epoch;
  plp_lock_release(&mem.lock);
  return 1;
}

int plp_gpu_assets(const char* category, const plp_gpu_asset* rows, uint32_t count)
{
  plp_asset_record temp[256];
  uint32_t i, j, kept = 0, index, cat;
  uint64_t total = 0;
  if (count > 256 || (count && !rows) || !(cat = plp_public_id(category))) return 0;
  for (i = 0; i < count; ++i)
  {
    const plp_gpu_asset* a = &rows[i];
    plp_asset_record v = {cat, a->backing_id, a->bytes, a->resource_id,
      {a->version, plp_public_id(a->asset_key), plp_public_id(a->label), plp_public_id(a->material),
       plp_public_id(a->slot), plp_public_id(a->format), a->authored_width, a->authored_height,
       a->streamed_width, a->streamed_height, a->first_mip, a->mip_count}};
    if (!v.backing || !v.resource) return 0;
    for (j = 0; j < i && temp[j].backing != v.backing; ++j) {}
    if (j < i && temp[j].bytes != v.bytes) return 0;
    if (j == i)
    {
      if (UINT64_MAX - total < v.bytes) return 0;
      total += v.bytes;
    }
    temp[i] = v;
  }
  plp_lock_acquire(&mem.lock);
  for (index = 0; index < mem.gpu_count && mem.gpu[index].name_id != cat; ++index) {}
  if (index >= PLP_MAX_MEMORY_CATEGORIES) goto fail;
  for (i = 0; i < attribution.assets; ++i)
    if (attribution.gpu[i].category != cat)
    {
      ++kept;
      for (j = 0; j < count; ++j)
        if (temp[j].backing == attribution.gpu[i].backing) goto fail;
    }
  if (kept + count > 256) goto fail;
  kept = 0;
  for (i = 0; i < attribution.assets; ++i)
    if (attribution.gpu[i].category != cat) attribution.gpu[kept++] = attribution.gpu[i];
  memcpy(attribution.gpu + kept, temp, count * sizeof(*temp));
  attribution.assets = kept + count;
  attribution.epoch = attribution_epoch;
  if (index == mem.gpu_count) ++mem.gpu_count;
  mem.gpu[index].name_id = cat;
  mem.gpu[index].bytes = total;
  plp_lock_release(&mem.lock);
  return 1;
fail:
  plp_lock_release(&mem.lock);
  return 0;
}

/* Index + 1 of the category named 'name_id', created under 'parent' (index + 1, 0 = top level) when it is new. 0 when
   the table is full. mem.lock held. */
static uint32_t plp_find_category_locked(uint32_t name_id, uint32_t parent)
{
  uint32_t i;

  for (i = 0; i < mem.count; ++i)
  {
    if (mem.categories[i].name_id == name_id && mem.categories[i].parent == parent)
      return i + 1;
  }

  if (mem.count == PLP_MAX_MEMORY_CATEGORIES)
    return 0;

  memset(&mem.categories[mem.count], 0, sizeof(plp_memory_category_state));
  mem.categories[mem.count].name_id = name_id;
  mem.categories[mem.count].parent = parent;
  return ++mem.count;
}

/* A named reference to a nested category remains valid when it is unambiguous. Prefer an explicit
   root. Never pick an unrelated branch just because it was registered first. mem.lock held. */
static uint32_t plp_named_category_locked(uint32_t name_id)
{
  uint32_t i, found = 0;
  for (i = 0; i < mem.count; ++i)
  {
    if (mem.categories[i].name_id != name_id)
      continue;
    if (mem.categories[i].parent == 0)
      return i + 1;
    found = found ? UINT32_MAX : i + 1;
  }
  if (found == UINT32_MAX)
    return 0;
  return found ? found : plp_find_category_locked(name_id, 0);
}

uint32_t plp_memory_category_under(const char* name, uint32_t parent_category)
{
  uint32_t name_id, category = 0;
  plp_lock_acquire(&g.lock);
  name_id = plp_intern_locked(name);
  plp_lock_release(&g.lock);

  plp_lock_acquire(&mem.lock);
  if (name_id && parent_category <= mem.count)
    category = plp_find_category_locked(name_id, parent_category);
  plp_lock_release(&mem.lock);
  return category;
}

uint32_t plp_memory_category(const char* name, const char* parent)
{
  uint32_t name_id;
  uint32_t parent_id;
  uint32_t category = 0;

  plp_lock_acquire(&g.lock);
  name_id = plp_intern_locked(name);
  parent_id = parent ? plp_intern_locked(parent) : 0;
  plp_lock_release(&g.lock);

  if (name_id == 0 || (parent && parent_id == 0))
    return 0;

  plp_lock_acquire(&mem.lock);
  {
    const uint32_t parent_index = parent_id ? plp_named_category_locked(parent_id) : 0;
    if (parent_id == 0 || parent_index != 0)
      category = plp_find_category_locked(name_id, parent_index);
  }
  plp_lock_release(&mem.lock);
  return category;
}

void plp_memory(const char* category, uint64_t bytes)
{
  uint32_t name_id;

  plp_lock_acquire(&g.lock);
  name_id = plp_intern_locked(category);
  plp_lock_release(&g.lock);

  if (name_id == 0)
    return;

  plp_lock_acquire(&mem.lock);
  {
    const uint32_t index = plp_named_category_locked(name_id);
    if (index != 0)
      plp_set_sample_locked(index, bytes);
  }
  plp_lock_release(&mem.lock);
}

void plp_memory_alloc(uint32_t category, uint64_t bytes)
{
  plp_lock_acquire(&mem.lock);
  if (category != 0 && category <= mem.count)
  {
    plp_memory_category_state* c = &mem.categories[category - 1];
    c->source = PLP_CATEGORY_HOOK;
    plp_add_bytes_locked(category, (int64_t)bytes);
    ++c->own_allocations;
    ++c->allocs;
  }
  plp_lock_release(&mem.lock);
}

void plp_memory_free(uint32_t category, uint64_t bytes)
{
  plp_lock_acquire(&mem.lock);
  if (category != 0 && category <= mem.count)
  {
    plp_memory_category_state* c = &mem.categories[category - 1];
    c->source = PLP_CATEGORY_HOOK;
    plp_add_bytes_locked(category, -(int64_t)bytes);
    --c->own_allocations;
    ++c->frees;
  }
  plp_lock_release(&mem.lock);
}

void plp_memory_stats(uint32_t category, uint64_t bytes, uint64_t peak_bytes, uint64_t allocs, uint64_t frees)
{
  plp_lock_acquire(&mem.lock);
  if (category != 0 && category <= mem.count && plp_set_sample_locked(category, bytes))
  {
    plp_memory_category_state* c = &mem.categories[category - 1];
    /* the category's own peak is a lower bound of its subtree's peak, which is otherwise only sampled at these calls */
    if (peak_bytes > (uint64_t)INT64_MAX)
      peak_bytes = (uint64_t)INT64_MAX;
    if ((int64_t)peak_bytes > c->peak_bytes)
      c->peak_bytes = (int64_t)peak_bytes;
    c->allocs = allocs;
    c->frees = frees;
    c->own_allocations = allocs >= frees ? (int64_t)(allocs - frees) : 0;
  }
  plp_lock_release(&mem.lock);
}

void plp_memory_unpublish(uint32_t category)
{
  plp_lock_acquire(&mem.lock);
  if (category != 0 && category <= mem.count)
  {
    const enum plp_category_source source = mem.categories[category - 1].source;
    if (source == PLP_CATEGORY_REGISTERED || source == PLP_CATEGORY_SAMPLE)
    {
      mem.publish_empty = 1;
      plp_unpublish_locked(category);
    }
  }
  plp_lock_release(&mem.lock);
}

void plp_gpu_memory(const char* category, uint64_t bytes)
{
  uint32_t name_id;
  uint32_t i;

  plp_lock_acquire(&g.lock);
  name_id = plp_intern_locked(category);
  plp_lock_release(&g.lock);

  if (name_id == 0)
    return;

  plp_lock_acquire(&mem.lock);
  for (i = 0; i < mem.gpu_count && mem.gpu[i].name_id != name_id; ++i)
  {
  }
  if (i < mem.gpu_count || mem.gpu_count < PLP_MAX_MEMORY_CATEGORIES)
  {
    if (i == mem.gpu_count)
      mem.gpu[mem.gpu_count++].name_id = name_id;
    mem.gpu[i].bytes = bytes;
    /* A raw category update supersedes any previous structured inventory. */
    for (i = 0; i < attribution.assets;)
    {
      if (attribution.gpu[i].category == name_id)
        attribution.gpu[i] = attribution.gpu[--attribution.assets];
      else
        ++i;
    }
  }
  plp_lock_release(&mem.lock);
}

int plp_is_connected(void)
{
  int connected;
  plp_lock_acquire(&net.lock);
  connected = net.connected;
  plp_lock_release(&net.lock);
  return connected;
}

void plp_get_stats(plp_stats* out_stats)
{
  plp_thread* t;

  plp_lock_acquire(&g.lock);

  *out_stats = g.stats;
  out_stats->scopes_overflow = 0;
  for (t = g.threads; t; t = t->next)
    out_stats->scopes_overflow += t->overflow;

  plp_lock_acquire(&net.lock);
  out_stats->bytes_sent = net.bytes_sent;
  out_stats->listen_port = net.port;
  plp_lock_release(&net.lock);

  plp_lock_release(&g.lock);
}
