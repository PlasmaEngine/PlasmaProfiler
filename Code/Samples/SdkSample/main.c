/*
 * Minimal Plasma Profiler SDK integration in plain C. Runs a fake game loop for a few seconds, streams it to a viewer on
 * port 8086 and writes SdkSample.plprof next to the working directory.
 *
 *   SdkSample [seconds]
 *
 * Read the capture with: plasmaprof digest SdkSample.plprof
 */

#include <plasma_profiler.h>

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static volatile double g_sink;

/* Burns roughly 'iterations' units of CPU so the scopes have something to measure. */
static void Work(int iterations)
{
  double x = 0;
  int i;
  for (i = 0; i < iterations; ++i)
    x += (double)i * 0.5;
  g_sink = x;
}

static void UpdateGame(int frame)
{
  PLP_SCOPE_BEGIN("Update");

  PLP_SCOPE_BEGIN("Physics");
  Work(200000 + (frame % 60 == 0 ? 2000000 : 0)); /* every 60th frame spikes */
  PLP_SCOPE_END();

  PLP_SCOPE_BEGIN("AI");
  Work(100000);
  PLP_SCOPE_END();

  PLP_SCOPE_END();
}

static void RenderGame(void)
{
  PLP_SCOPE_BEGIN("Render");
  Work(300000);
  PLP_SCOPE_END();
}

int main(int argc, char** argv)
{
  plp_config config;
  plp_stats stats;
  const double seconds = argc > 1 ? atof(argv[1]) : 5.0;
  const clock_t end = clock() + (clock_t)(seconds * CLOCKS_PER_SEC);
  int frame = 0;

  plp_config_defaults(&config);
  config.app_name = "SdkSample";
  config.capture_path = "SdkSample.plprof";

  if (plp_init(&config) != 0)
  {
    fprintf(stderr, "plp_init failed (are ports %d to %d all in use?)\n", PLP_DEFAULT_PORT, PLP_DEFAULT_PORT + 9);
    return 1;
  }

  /* the port can be one of the next nine when the default one is taken, for example by a second instance */
  plp_get_stats(&stats);
  printf("Profiling for %.1f s; connect a viewer to port %u\n", seconds, (unsigned)stats.listen_port);
  PLP_MARKER(PLP_MARKER_SCENE, "Sample started");

  while (clock() < end)
  {
    PLP_FRAME();
    PLP_SCOPE_BEGIN("Frame");

    UpdateGame(frame);
    RenderGame();
    PLP_COUNTER("Frame", frame);

    PLP_SCOPE_END();
    ++frame;
  }

  plp_shutdown();
  printf("Wrote SdkSample.plprof (%d frames)\n", frame);
  return 0;
}
