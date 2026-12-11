/*
 * Plasma Profiler SDK integration in plain C: a fake game that runs at 60 frames per second for a few seconds, streams
 * to a viewer on port 8086 (or one of the next nine) and writes SdkSample.plprof to the working directory.
 *
 * Each frame the main thread updates, hands animation and particle jobs to two worker threads, runs AI meanwhile, waits
 * for the jobs, renders and sleeps until the next frame is due. Now and then a level chunk streams in on the main thread
 * (a hitch) or a garbage collection runs, and both leave a marker.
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

static void UpdateGame(int frame)
{
  PLP_SCOPE_BEGIN("Update");

  PLP_SCOPE_BEGIN("Input");
  Work(150, Random() % 50u);
  PLP_SCOPE_END();

  PLP_SCOPE_BEGIN("Physics");
  PLP_SCOPE_BEGIN("Broad phase");
  Work(450, Random() % 150u);
  PLP_SCOPE_END();
  PLP_SCOPE_BEGIN("Solve");
  Work(1200, Random() % 400u);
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
}

int main(int argc, char** argv)
{
  plp_config config;
  plp_stats stats;
  Thread workers[WORKERS];
  const double seconds = argc > 1 ? atof(argv[1]) : 5.0;
  const uint64_t start = NowUs();
  const uint64_t end = start + (uint64_t)(seconds * 1000000.0);
  uint64_t next_frame = start;
  int frame = 0;
  int i;

  plp_config_defaults(&config);
  config.app_name = "SdkSample";
  config.capture_path = "SdkSample.plprof";
  config.frame_budget_ms = BUDGET_MS;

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
  printf("Wrote SdkSample.plprof (%d frames)\n", frame);
  return 0;
}
