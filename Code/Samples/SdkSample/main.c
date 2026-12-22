/*
 * Plasma Profiler SDK integration in plain C: a fake game that runs at 60 frames per second for a few seconds, streams
 * to a viewer on port 8086 (or one of the next nine) and writes SdkSample.plprof to the working directory.
 *
 * Each frame the main thread updates, hands animation and particle jobs to two worker threads, runs AI meanwhile, waits
 * for the jobs, renders and sleeps until the next frame is due. Now and then a level chunk streams in on the main thread
 * (a hitch) or a garbage collection runs, and both leave a marker.
 *
 * It also shows the parts of the SDK that need no graphics API: memory categories fed by allocator hooks, and GPU passes
 * from an engine's own GPU timer. The "GPU" here is simulated on the CPU clock, so the sample runs anywhere; the GPU
 * samples (GpuSampleD3D12, GpuSampleVulkan) time a real GPU.
 *
 *   SdkSample [seconds]
 *
 * Read the capture with: plasmaprof digest SdkSample.plprof
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L /* clock_gettime and nanosleep under -std=c99 */
#endif

#include <plasma_profiler.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#    define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#  endif
#else
#  include <pthread.h>
#  include <time.h>
#endif

/* 60 frames per second. Frames are paced a little under 1/60 s, so the ones that keep up stay within the 16.67 ms budget
   instead of landing a few microseconds over it. */
#define FRAME_US 16600
#define BUDGET_MS (1000.0 / 60.0)
#define WORKERS 2

/* ---- clock, sleep and threads, for Windows and POSIX ---- */

static uint64_t NowUs(void)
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

/* Sleeps about 'us' microseconds. Plain Sleep() rounds up to the 15.6 ms timer tick on Windows, so a high-resolution
   waitable timer is used where the OS has one. */
static void SleepFor(uint64_t us)
{
#if defined(_WIN32)
  {
    static HANDLE timer;
    if (timer == NULL)
      timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    if (timer != NULL)
    {
      LARGE_INTEGER due;
      due.QuadPart = -(LONGLONG)(us * 10u); /* relative, in 100 ns units */
      if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
      {
        WaitForSingleObject(timer, INFINITE);
        return;
      }
    }
    Sleep((DWORD)(us / 1000u));
  }
#else
  {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000u);
    ts.tv_nsec = (long)(us % 1000000u) * 1000L;
    nanosleep(&ts, NULL);
  }
#endif
}

/* Sleeps until about a millisecond before 'deadline_us' and spins the rest, because sleeps overshoot. */
static void SleepUntil(uint64_t deadline_us)
{
  const uint64_t now = NowUs();
  if (deadline_us > now + 1000u)
    SleepFor(deadline_us - 1000u - now);
  while (NowUs() < deadline_us)
  {
  }
}

#if defined(_WIN32)
typedef SRWLOCK Lock;
typedef CONDITION_VARIABLE Condition;
typedef HANDLE Thread;
static void LockInit(Lock* l, Condition* c) { InitializeSRWLock(l); InitializeConditionVariable(c); }
static void LockAcquire(Lock* l) { AcquireSRWLockExclusive(l); }
static void LockRelease(Lock* l) { ReleaseSRWLockExclusive(l); }
static void ConditionWait(Condition* c, Lock* l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
static void ConditionWakeAll(Condition* c) { WakeAllConditionVariable(c); }
#else
typedef pthread_mutex_t Lock;
typedef pthread_cond_t Condition;
typedef pthread_t Thread;
static void LockInit(Lock* l, Condition* c) { pthread_mutex_init(l, NULL); pthread_cond_init(c, NULL); }
static void LockAcquire(Lock* l) { pthread_mutex_lock(l); }
static void LockRelease(Lock* l) { pthread_mutex_unlock(l); }
static void ConditionWait(Condition* c, Lock* l) { pthread_cond_wait(c, l); }
static void ConditionWakeAll(Condition* c) { pthread_cond_broadcast(c); }
#endif

/* ---- simulated work ---- */

static uint32_t g_random = 12345u;

/* A small deterministic generator, so every run has the same shape. Only the main thread calls it. */
static uint32_t Random(void)
{
  g_random = g_random * 1664525u + 1013904223u;
  return g_random >> 8;
}

/* Keeps the CPU busy for about 'us' microseconds; 'jitter' is added on top, up to that many microseconds. */
static void Work(uint32_t us, uint32_t jitter)
{
  const uint64_t end = NowUs() + us + jitter;
  while (NowUs() < end)
  {
  }
}

/* ---- memory: allocations go through hooks that report them to the profiler by category ---- */

static uint32_t g_mem_entities;
static uint32_t g_mem_contacts;
static uint32_t g_mem_level;
static uint32_t g_mem_meshes;
static uint32_t g_mem_textures;

static void SetUpMemoryCategories(void)
{
  g_mem_entities = plp_memory_category("Entities", "Game");
  g_mem_contacts = plp_memory_category("Contacts", "Physics");
  g_mem_level = plp_memory_category("Level chunks", "Streaming");
  g_mem_meshes = plp_memory_category("Meshes", "Renderer");
  g_mem_textures = plp_memory_category("Textures", "Renderer");
}

/* The sample's allocator: malloc with a small header that remembers the category and size for the free. */
typedef struct AllocationHeader
{
  uint32_t category;
  size_t bytes;
  double align; /* keeps the block after the header aligned for any type */
} AllocationHeader;

static void* TrackedAlloc(uint32_t category, size_t bytes)
{
  AllocationHeader* h = (AllocationHeader*)malloc(sizeof(AllocationHeader) + bytes);
  if (!h)
    return NULL;
  h->category = category;
  h->bytes = bytes;
  plp_memory_alloc(category, bytes);
  return h + 1;
}

static void TrackedFree(void* block)
{
  AllocationHeader* h;
  if (!block)
    return;
  h = (AllocationHeader*)block - 1;
  plp_memory_free(h->category, h->bytes);
  free(h);
}

/* ---- a simulated GPU: the passes of each frame, timed on the CPU clock, reported two frames late ---- */

#define GPU_LATENCY 2

typedef struct GpuFrame
{
  uint64_t frame_index; /* 0 = nothing recorded */
  uint64_t submit_us;   /* when the frame's commands went to the "GPU" */
  int busy;             /* 1 in frames with a bigger scene */
} GpuFrame;

static GpuFrame g_gpu_frames[GPU_LATENCY + 1];

/* Records that this frame submitted GPU work at the current time. */
static void SubmitGpuFrame(int frame, int busy)
{
  GpuFrame* f = &g_gpu_frames[frame % (GPU_LATENCY + 1)];
  f->frame_index = plp_frame_index();
  f->submit_us = plp_time_us();
  f->busy = busy;
}

/* Reports the passes of the frame submitted GPU_LATENCY frames ago, as an engine does once its timestamp queries are
   ready. Its "GPU" clock ticks in microseconds on the SDK clock, so one calibration point at start-up is exact. */
static void ReportGpuFrame(int frame)
{
  const GpuFrame* f = &g_gpu_frames[(frame + 1) % (GPU_LATENCY + 1)];
  uint64_t t;
  uint64_t compute;

  if (f->frame_index == 0)
    return;

  plp_gpu_frame(f->frame_index);

  /* the graphics queue starts a little after the submit; light culling runs on the compute queue alongside it */
  t = f->submit_us + 300;
  compute = t + 400;

  plp_gpu_pass(PLP_GPU_GRAPHICS, "Shadow maps", t, t + 1800 + (f->busy ? 600 : 0), 0);
  plp_gpu_pass_counts(420, 0, 4);
  t += 1800 + (f->busy ? 600 : 0) + 40;

  plp_gpu_pass(PLP_GPU_COMPUTE, "Light culling", compute, compute + 1500, 0);
  plp_gpu_pass_counts(0, 3, 2);

  plp_gpu_pass(PLP_GPU_GRAPHICS, "Opaque", t, t + 4200 + (f->busy ? 1500 : 0), 0);
  plp_gpu_pass_counts(1650, 0, 6);
  t += 4200 + (f->busy ? 1500 : 0) + 40;

  plp_gpu_pass(PLP_GPU_GRAPHICS, "Post processing", t, t + 900, 0);
  plp_gpu_pass_counts(6, 4, 5);
  plp_gpu_frame(0);
}

/* ---- job system: the main thread posts one batch of jobs per frame and waits for it ---- */

static struct
{
  Lock lock;
  Condition changed;
  int batch;   /* goes up by one per posted batch */
  int pending; /* workers still busy with the current batch */
  int quit;
  uint32_t jitter[WORKERS]; /* per batch, so the workers need no random generator of their own */
} g_jobs;

#if defined(_WIN32)
static DWORD WINAPI WorkerMain(LPVOID argument)
#else
static void* WorkerMain(void* argument)
#endif
{
  const int index = (int)(intptr_t)argument;
  int seen = 0;
  uint32_t jitter;

  PLP_THREAD_NAME(index == 0 ? "Worker 0" : "Worker 1", PLP_THREAD_WORKER);

  for (;;)
  {
    LockAcquire(&g_jobs.lock);
    while (g_jobs.batch == seen && !g_jobs.quit)
      ConditionWait(&g_jobs.changed, &g_jobs.lock);
    seen = g_jobs.batch;
    jitter = g_jobs.jitter[index];
    if (g_jobs.quit)
    {
      LockRelease(&g_jobs.lock);
      break;
    }
    LockRelease(&g_jobs.lock);

    if (index == 0)
    {
      PLP_SCOPE_BEGIN("Animation");
      PLP_SCOPE_BEGIN("Sample clips");
      Work(1100, jitter / 2);
      PLP_SCOPE_END();
      PLP_SCOPE_BEGIN("Skinning");
      Work(1700, jitter);
      PLP_SCOPE_END();
      PLP_SCOPE_END();
    }
    else
    {
      PLP_SCOPE_BEGIN("Particles");
      Work(1300, jitter);
      PLP_SCOPE_END();
      PLP_SCOPE_BEGIN("Audio mix");
      Work(600, jitter / 4);
      PLP_SCOPE_END();
    }

    LockAcquire(&g_jobs.lock);
    if (--g_jobs.pending == 0)
      ConditionWakeAll(&g_jobs.changed);
    LockRelease(&g_jobs.lock);
  }

#if defined(_WIN32)
  return 0;
#else
  return NULL;
#endif
}

static void PostJobs(void)
{
  int i;
  LockAcquire(&g_jobs.lock);
  ++g_jobs.batch;
  g_jobs.pending = WORKERS;
  for (i = 0; i < WORKERS; ++i)
    g_jobs.jitter[i] = Random() % 500u;
  ConditionWakeAll(&g_jobs.changed);
  LockRelease(&g_jobs.lock);
}

static void WaitForJobs(void)
{
  PLP_SCOPE_BEGIN("Wait for jobs");
  LockAcquire(&g_jobs.lock);
  while (g_jobs.pending > 0)
    ConditionWait(&g_jobs.changed, &g_jobs.lock);
  LockRelease(&g_jobs.lock);
  PLP_SCOPE_END();
}

/* ---- one frame of the game ---- */

static void* g_level_chunks[64];
static int g_level_chunk_count;

static void UpdateGame(int frame)
{
  void* contacts;

  PLP_SCOPE_BEGIN("Update");

  PLP_SCOPE_BEGIN("Input");
  Work(150, Random() % 50u);
  PLP_SCOPE_END();

  PLP_SCOPE_BEGIN("Physics");
  PLP_SCOPE_BEGIN("Broad phase");
  Work(450, Random() % 150u);
  PLP_SCOPE_END();
  PLP_SCOPE_BEGIN("Solve");
  /* contacts live for one frame */
  contacts = TrackedAlloc(g_mem_contacts, 48u * 1024u + (Random() % 16u) * 1024u);
  Work(1200, Random() % 400u);
  TrackedFree(contacts);
  PLP_SCOPE_END();
  PLP_SCOPE_END();

  /* the workers animate while the main thread runs AI */
  PostJobs();
  PLP_SCOPE_BEGIN("AI");
  Work(1000, Random() % 600u);
  PLP_SCOPE_END();
  WaitForJobs();

  /* a level chunk streams in now and then: the hitch of this sample */
  if (frame % 150 == 90)
  {
    PLP_MARKER(PLP_MARKER_STREAM, "Level chunk streamed in");
    PLP_SCOPE_BEGIN("Stream level chunk");
    if (g_level_chunk_count < 64)
      g_level_chunks[g_level_chunk_count++] = TrackedAlloc(g_mem_level, 6u * 1024u * 1024u);
    Work(28000, Random() % 4000u);
    PLP_SCOPE_END();
  }

  PLP_SCOPE_END();
}

static void RenderGame(int frame)
{
  int visible = 1800 + (int)(Random() % 400u);

  PLP_SCOPE_BEGIN("Render");

  PLP_SCOPE_BEGIN("Culling");
  Work(600, Random() % 200u);
  PLP_SCOPE_END();

  PLP_SCOPE_BEGIN("Draw");
  Work(2000, Random() % 500u);
  PLP_SCOPE_END();

  /* a smaller spike: a garbage collection every four seconds */
  if (frame % 240 == 60)
  {
    PLP_MARKER(PLP_MARKER_GC, "Garbage collection");
    PLP_SCOPE_BEGIN("Collect garbage");
    Work(6000, Random() % 1000u);
    PLP_SCOPE_END();
    visible -= 300;
  }

  PLP_SCOPE_END();

  PLP_COUNTER("Visible objects", visible);
  PLP_COUNTER("Draw calls", visible / 3);

  /* the frame's commands go to the GPU; the results of an older frame come back */
  SubmitGpuFrame(frame, frame % 240 >= 120 && frame % 240 < 180);
  ReportGpuFrame(frame);
}

/* The public API only knows a row dictionary and typed measurements. */
static const plp_group_desc work = {
  "org.example.work", 1, "Work queues", "Lane", 3, 2,
  {"Alpha", "Beta", "Gamma"},
  {{"Completed", PLP_DELTA_U32, PLP_COUNT, PLP_CHART | PLP_TABLE},
   {"Latency", PLP_GAUGE_F32, PLP_MS, PLP_CHART | PLP_TABLE}}
};

/* Optional adapter shape only. Closed categories and synthetic counters,
   no sockets, packet contents, player or connection identifiers. */
static const plp_group_desc traffic = {
  "org.example.traffic", 1, "Traffic", "Category", 2, 4,
  {"State", "Control"},
  {{"Sent", PLP_DELTA_U32, PLP_BYTES, PLP_CHART | PLP_TABLE},
   {"Received", PLP_DELTA_U32, PLP_BYTES, PLP_CHART | PLP_TABLE},
   {"Sent messages", PLP_DELTA_U32, PLP_COUNT, PLP_CHART | PLP_TABLE},
   {"Received messages", PLP_DELTA_U32, PLP_COUNT, PLP_CHART | PLP_TABLE}}
};

static void EmitWork(plp_group group, unsigned frame)
{
  plp_value matrix[6];
  unsigned row;
  for (row = 0; row < 3; ++row)
  {
    const unsigned phase = (frame + 32 * row) % 96;
    const unsigned load = 12 + row * 7 + (phase < 48 ? phase : 96 - phase);
    matrix[2 * row].delta = load + (phase == 20 ? 32 : 0);
    matrix[2 * row + 1].gauge = (float)load * 0.125f;
  }
  plp_group_sample(group, matrix, 6);
}

static void EmitTraffic(plp_group group, unsigned frame)
{
  plp_value matrix[8];
  unsigned row;
  for (row = 0; row < 2; ++row)
  {
    plp_value* cells = matrix + row * 4;
    cells[2].delta = 1 + frame % (5 + row);
    cells[3].delta = 2 + frame % (8 + row);
    cells[0].delta = cells[2].delta * 128;
    cells[1].delta = cells[3].delta * 64;
  }
  plp_group_sample(group, matrix, 8);
}

/* --views uses only deterministic aggregates and anonymous fixed subjects.
   Names and domain conventions live here, never in the viewer or decoder. */
#define BAND(name) {name, PLP_GAUGE_F32, PLP_COUNT, PLP_CHART | PLP_TABLE | PLP_LANES}
#define CONTRIBUTION(name) {name, PLP_DELTA_U32, PLP_BYTES, PLP_CHART | PLP_TABLE | PLP_STACKED}
static const plp_group_desc scenes[] = {
  {"org.example.instances", 1, "Instances", "Instance", 4, 3,
    {"Pulse A", "Pulse B", "Pad A", "Lead A"}, {BAND("Real"), BAND("Virtual"), BAND("Stopping")}},
  {"org.example.stages", 1, "Stage budgets", "Stage", 4, 4,
    {"Read", "Deserialize", "Upload", "Activate"},
    {{"Elapsed", PLP_GAUGE_F32, PLP_MS, PLP_CHART | PLP_TABLE | PLP_REFERENCE},
     {"Budget", PLP_GAUGE_F32, PLP_MS, PLP_CHART | PLP_TABLE},
     {"Over", PLP_DELTA_U32, PLP_COUNT, PLP_CHART | PLP_TABLE},
     {"Queued", PLP_GAUGE_F32, PLP_COUNT, PLP_CHART | PLP_TABLE | PLP_HEATMAP}}},
  {"org.example.categories", 1, "Traffic mix", "Category", 4, 2,
    {"Replication", "Transform", "RPC", "Protocol"}, {CONTRIBUTION("Sent"), CONTRIBUTION("Received")}},
  {"org.example.decisions", 1, "Decisions", "Subject", 3, 4,
    {"Scout", "Guard", "Support"}, {BAND("Patrol"), BAND("Investigate"), BAND("Pursue"), BAND("Retreat")}}
};

static int EmitScenes(const plp_group* groups, unsigned frame)
{
  plp_value instances[12] = {0}, stages[16], categories[8], decisions[12] = {0};
  unsigned row;
  for (row = 0; row < 4; ++row)
  {
    const unsigned phase = (frame + 17 * row) % 96;
    const float budget = 1.0f + row * 0.5f;
    const float elapsed = budget * (0.4f + (phase % 40) * 0.025f);
    if (phase < 88)
      instances[3 * row + (phase < 42 ? 0 : phase < 74 ? 1 : 2)].gauge = 1;
    stages[4 * row].gauge = elapsed;
    stages[4 * row + 1].gauge = budget;
    stages[4 * row + 2].delta = elapsed > budget;
    stages[4 * row + 3].gauge = (float)(phase % 13);
    categories[2 * row].delta = (4 - row) * (24 + phase);
    categories[2 * row + 1].delta = (row + 1) * (16 + phase % 48);
    if (row < 3)
      decisions[4 * row + phase / 24].gauge = 1;
  }
  return plp_group_sample(groups[0], instances, 12) && plp_group_sample(groups[1], stages, 16) &&
         plp_group_sample(groups[2], categories, 8) && plp_group_sample(groups[3], decisions, 12);
}

int main(int argc, char** argv)
{
  plp_config config;
  plp_stats stats;
  Thread workers[WORKERS];
  const double seconds = argc > 1 ? atof(argv[1]) : 5.0;
  const int with_traffic = argc > 2 && strcmp(argv[2], "--traffic") == 0;
  const int with_views = argc > 2 && strcmp(argv[2], "--views") == 0;
  const int with_grid = argc > 2 && strcmp(argv[2], "--grid") == 0;
  plp_group grid = 0;
  uint64_t submission_us = 0;
  uint64_t longest_us = 0;
  plp_group work_group = 0, traffic_group = 0, fixture[4];
  int failed = 0;
  const uint64_t start = NowUs();
  const uint64_t end = start + (uint64_t)(seconds * 1000000.0);
  uint64_t next_frame = start;
  int frame = 0;
  int i;

  plp_config_defaults(&config);
  config.app_name = "SdkSample";
  config.capture_path = "SdkSample.plprof";
  config.frame_budget_ms = BUDGET_MS;
  if (argc > 3)
    config.listen_port = (uint16_t)atoi(argv[3]);

  if (plp_init(&config) != 0)
  {
    fprintf(stderr, "plp_init failed (are ports %d to %d all in use?)\n", PLP_DEFAULT_PORT, PLP_DEFAULT_PORT + 9);
    return 1;
  }

  /* the port can be one of the next nine when the default one is taken, for example by a second instance */
  plp_get_stats(&stats);
  printf("Profiling for %.1f s; connect a viewer to port %u\n", seconds, (unsigned)stats.listen_port);
  fflush(stdout); /* scripts that start the sample read the port from its output, which may be a pipe or a file */
  PLP_MARKER(PLP_MARKER_SCENE, "Sample started");
  if (with_grid)
  {
    const plp_group_desc desc = {"org.example.field", 1, "Intensity", "Surface", 1, 1, {"A"},
      {{"Peak", PLP_GAUGE_F32, PLP_RATIO, PLP_CHART | PLP_TABLE | PLP_GRID}}};
    grid = plp_register_group(&desc);
  }
  else if (with_views)
  {
    for (i = 0; i < 4; ++i)
      fixture[i] = plp_register_group(&scenes[i]);
  }
  else
    work_group = plp_register_group(&work);

  /* the simulated GPU clock is the SDK clock in microseconds */
  {
    const uint64_t now = plp_time_us();
    plp_gpu_calibrate(now, now, 1000000u);
  }

  /* resident memory: entities, meshes and textures allocated up front; audio and GPU memory are totals the engine keeps */
  SetUpMemoryCategories();
  {
    void* resident[3];
    resident[0] = TrackedAlloc(g_mem_entities, 12u * 1024u * 1024u);
    resident[1] = TrackedAlloc(g_mem_meshes, 96u * 1024u * 1024u);
    resident[2] = TrackedAlloc(g_mem_textures, 180u * 1024u * 1024u);
    (void)resident; /* freed when the process exits */
  }
  PLP_MEMORY("Audio", 24u * 1024u * 1024u);
  PLP_GPU_MEMORY("Textures", 420u * 1024u * 1024u);
  PLP_GPU_MEMORY("Buffers", 96u * 1024u * 1024u);
  PLP_GPU_MEMORY("Render targets", 160u * 1024u * 1024u);

  LockInit(&g_jobs.lock, &g_jobs.changed);
  for (i = 0; i < WORKERS; ++i)
  {
#if defined(_WIN32)
    workers[i] = CreateThread(NULL, 0, WorkerMain, (LPVOID)(intptr_t)i, 0, NULL);
#else
    pthread_create(&workers[i], NULL, WorkerMain, (void*)(intptr_t)i);
#endif
  }

  while (NowUs() < end)
  {
    PLP_FRAME();
    PLP_SCOPE_BEGIN("Frame");

    UpdateGame(frame);
    RenderGame(frame);
    PLP_COUNTER("Frame", frame);
    const uint64_t before_submission = NowUs();
    if (with_grid)
    {
      float cells[512];
      unsigned cell;
      for (cell = 0; cell < 512; ++cell)
      {
        const int dx = (int)(cell % 32) - (int)(frame % 32);
        const int dy = (int)(cell / 32) - 8;
        cells[cell] = 1.0f / (1.0f + (float)(dx * dx + dy * dy) / 16.0f);
      }
      failed |= !plp_group_grid(grid, 32, 16, cells, 512);
    }
    else if (with_views)
    {
      failed |= !EmitScenes(fixture, (unsigned)frame);
    }
    else
    {
      EmitWork(work_group, (unsigned)frame);
    }
    if (with_traffic && frame == 60)
      traffic_group = plp_register_group(&traffic); /* late registration */
    if (traffic_group)
    {
      EmitTraffic(traffic_group, (unsigned)frame);
    }

    const uint64_t duration = NowUs() - before_submission;
    submission_us += duration;
    if (duration > longest_us)
    {
      longest_us = duration;
    }

    if (frame == 180)
      PLP_MARKER(PLP_MARKER_USER, "Checkpoint reached");

    PLP_SCOPE_END();
    ++frame;

    /* wait for the next frame; after a frame that ran late, the next one starts at once and the schedule moves */
    next_frame += FRAME_US;
    if (next_frame < NowUs())
      next_frame = NowUs();
    SleepUntil(next_frame);
  }

  LockAcquire(&g_jobs.lock);
  g_jobs.quit = 1;
  ConditionWakeAll(&g_jobs.changed);
  LockRelease(&g_jobs.lock);
  for (i = 0; i < WORKERS; ++i)
  {
#if defined(_WIN32)
    WaitForSingleObject(workers[i], INFINITE);
    CloseHandle(workers[i]);
#else
    pthread_join(workers[i], NULL);
#endif
  }

  plp_shutdown();
  for (i = 0; i < g_level_chunk_count; ++i)
    TrackedFree(g_level_chunks[i]);
  printf("Wrote SdkSample.plprof (%d frames)\n", frame);
  if (frame > 0)
  {
    printf("Fixture generation and submission: %.3f us/frame, %llu us max\n",
      (double)submission_us / frame, (unsigned long long)longest_us);
  }
  return failed;
}
