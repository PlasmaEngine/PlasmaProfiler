/*
 * Plasma Profiler client SDK. MIT License, Copyright (c) 2026 Plasma Technology. See SDK/LICENSE.
 *
 * How it works:
 * - Every thread records finished scopes (name, begin, end, depth) into its own buffer, guarded by a per-thread lock
 *   that only plp_frame() contends for.
 * - plp_frame() closes the current frame and encodes the frame before it. The one-frame delay lets scopes that began
 *   in a frame and end early in the next one arrive before their frame is sent. Scopes that end later still are sent
 *   with the frame in which they end, flagged Straddle and clipped to that frame's begin.
 * - Encoded packets are appended to the capture file and to the outbox of the connected viewer. A server thread
 *   accepts one viewer at a time, sends the outbox and reads control packets.
 * - The viewer's subscription (stopped or not, detail level, thread mask) only changes what it is sent. When it asks
 *   for less than everything, a frame is encoded twice: in full for the file, filtered for the viewer.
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
  PPRF_COUNTERS = 8,
  PPRF_MARKER = 10,
  PPRF_SUBSCRIBE = 64,
  PPRF_UNSUBSCRIBE = 65,
  PPRF_SET_THRESHOLD = 66,
  PPRF_BOOKMARK = 68,

  PPRF_DETAIL_SUMMARY = 0,
  PPRF_DETAIL_FRAME = 1,
  PPRF_DETAIL_FULL = 2,
  PPRF_THREAD_MASK_ALL = 0xFF,

  PPRF_FRAME_STRADDLE = 1,
  PPRF_SCOPE_STRADDLE = 1,

  PLP_MAX_DEPTH = 255,
  PLP_PORT_ATTEMPTS = 10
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

typedef struct plp_frame_info
{
  uint64_t index;
  uint64_t begin_us;
  uint64_t end_us;
  plp_counter_value* counters;
  size_t counter_count;
} plp_frame_info;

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

  FILE* file;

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
  const size_t p = plp_begin_packet(b, PPRF_HELLO, 0);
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

/* Moves the records of 't' that begin before 'end_us' into 'out' and keeps the rest. Returns the count moved. */
static size_t plp_take_records(plp_thread* t, uint64_t end_us, plp_record** out, size_t* out_capacity)
{
  size_t taken = 0;
  size_t kept = 0;
  size_t i;

  plp_lock_acquire(&t->lock);

  if (*out_capacity < t->record_count)
  {
    plp_record* grown = (plp_record*)realloc(*out, t->record_count * sizeof(plp_record));
    if (!grown)
    {
      plp_lock_release(&t->lock);
      return 0;
    }
    *out = grown;
    *out_capacity = t->record_count;
  }

  for (i = 0; i < t->record_count; ++i)
  {
    if (t->records[i].begin_us < end_us)
      (*out)[taken++] = t->records[i];
    else
      t->records[kept++] = t->records[i];
  }
  t->record_count = kept;

  plp_lock_release(&t->lock);
  return taken;
}

/* What a viewer is sent of each frame. */
typedef struct plp_live_filter
{
  uint32_t max_depth;  /* scopes at this depth and deeper are left out; 0 sends none */
  uint8_t thread_mask; /* ThreadMask bits */
} plp_live_filter;

static uint8_t plp_thread_mask_bit(uint8_t kind)
{
  return kind <= PLP_THREAD_OTHER ? (uint8_t)(1u << kind) : (uint8_t)8u;
}

static size_t plp_begin_frame_packet(plp_buffer* b, const plp_frame_info* frame)
{
  const size_t start = b->size;
  const size_t p = plp_begin_packet(b, PPRF_FRAME, 0);
  plp_var(b, frame->index);
  plp_var(b, frame->begin_us);
  plp_var(b, frame->end_us - frame->begin_us);
  plp_var(b, 0); /* GPU us */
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
    const int straddle = r->begin_us < frame->begin_us;
    const uint64_t begin = straddle ? frame->begin_us : r->begin_us;

    if (r->depth >= max_depth)
      continue;

    plp_var(b, r->name_id);
    plp_var(b, plp_clamp32(begin - frame->begin_us));
    plp_var(b, plp_clamp32(r->end_us > begin ? r->end_us - begin : 0));
    plp_u8(b, r->depth);
    plp_u8(b, straddle ? PPRF_SCOPE_STRADDLE : 0);

    if (straddle)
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

/* Encodes 'frame' in full into 'b' and, when 'live' is given, filtered by 'filter' into 'live'. */
static void plp_encode_frame(plp_buffer* b, const plp_frame_info* frame, plp_buffer* live, const plp_live_filter* filter)
{
  static plp_record* records;
  static size_t record_capacity;

  plp_thread* t;
  uint16_t frame_flags = 0;
  uint16_t live_flags = 0;
  /* the Frame packet goes first; its Straddle flag is patched once the scopes are known */
  const size_t frame_packet = plp_begin_frame_packet(b, frame);
  const size_t live_packet = live ? plp_begin_frame_packet(live, frame) : 0;

  for (t = g.threads; t; t = t->next)
  {
    size_t count = plp_take_records(t, frame->end_us, &records, &record_capacity);
    size_t kept = 0;
    size_t i;

    for (i = 0; i < count; ++i)
    {
      if (records[i].end_us - records[i].begin_us >= g.config.min_scope_us)
        records[kept++] = records[i];
    }
    count = kept;

    if (count == 0)
      continue;

    qsort(records, count, sizeof(plp_record), plp_compare_records);

    g.stats.scopes_sent += plp_encode_scopes(b, frame, t, records, count, PLP_MAX_DEPTH, &frame_flags);
    if (live && (filter->thread_mask & plp_thread_mask_bit(t->kind)))
      plp_encode_scopes(live, frame, t, records, count, filter->max_depth, &live_flags);
  }

  plp_patch_frame_flags(b, frame_packet, frame_flags);
  plp_encode_counters(b, frame);

  if (live)
  {
    plp_patch_frame_flags(live, live_packet, live_flags);
    plp_encode_counters(live, frame);
  }

  ++g.stats.frames_sent;
}

/* ---- output ---- */

static void plp_write_file(const uint8_t* bytes, size_t count)
{
  if (!g.file || count == 0)
    return;

  if (fwrite(bytes, 1, count, g.file) == count)
    g.stats.bytes_written += count;
}

/* Queues encoded bytes for the connected viewer, unless it unsubscribed. The first queue after a connect starts with
   the handshake, the first one after a resubscribe with the metadata held back meanwhile. */
static void plp_queue_live(const uint8_t* bytes, size_t count, int is_frame)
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

      plp_encode_threads(&handshake);
      plp_encode_strings(&handshake, 1, g.strings_sent);
      plp_bytes(&net.outbox, handshake.data, handshake.size);
      free(handshake.data);
    }

    if (is_frame && net.outbox.size + count > g.config.max_outbox_bytes)
      ++g.stats.frames_dropped;
    else
      plp_bytes(&net.outbox, bytes, count);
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

  if (!connected)
    return;

  /* metadata is never dropped for a slow viewer (a stopped one gets it again on resubscribe), frames may be */
  plp_queue_live(b->data, metadata_size, 0);
  if (live && frame)
    plp_queue_live(live->data, live->size, 1);
  else
    plp_queue_live(b->data + metadata_size, b->size - metadata_size, frame != NULL);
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
    address.sin_addr.s_addr = htonl(INADDR_ANY);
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
  snprintf(g.app_name, sizeof(g.app_name), "%s", config->app_name ? config->app_name : "Application");
  snprintf(g.platform, sizeof(g.platform), "%s", config->platform ? config->platform : plp_os_name());
  g.config.app_name = g.app_name;
  g.config.platform = g.platform;
  g.config.capture_path = NULL;
  g.discard_threshold_ms = (float)config->min_scope_us / 1000.0f;
  memset(&g.stats, 0, sizeof(g.stats));

  if (config->capture_path)
  {
    g.file = fopen(config->capture_path, "wb");
    if (!g.file)
    {
      plp_lock_release(&g.lock);
      return -1;
    }
  }

  g.frame_index = 1;
  g.frame_begin_us = plp_now_us();
  g.has_pending = 0;
  g.counter_count = 0;
  g.running = 1;

  /* strings and threads outlive a shutdown, so cached string ids stay valid; a new session sends them again */
  g.strings_sent = 0;
  g.threads_dirty = 1;
  {
    plp_thread* t;
    for (t = g.threads; t; t = t->next)
    {
      plp_lock_acquire(&t->lock);
      t->record_count = 0;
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
  /* the last frame ends now: joining the server thread below takes tens of milliseconds and is not frame time */
  const uint64_t end_us = plp_now_us();
  plp_frame_info last;

  plp_stop_server();

  plp_lock_acquire(&g.lock);

  if (!g.running)
  {
    plp_lock_release(&g.lock);
    return;
  }

  /* the pending frame and the current one; scopes still open are dropped */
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
  plp_flush_locked(&last, 0, 0, 0);

  if (g.file)
  {
    plp_buffer goodbye = {0};
    plp_end_packet(&goodbye, plp_begin_packet(&goodbye, PPRF_GOODBYE, 0));
    plp_write_file(goodbye.data, goodbye.size);
    free(goodbye.data);

    fclose(g.file);
    g.file = NULL;
  }

  g.running = 0;
  g.counter_count = 0;

  plp_lock_release(&g.lock);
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
  record.depth = (uint8_t)t->depth;

  plp_lock_acquire(&t->lock);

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
