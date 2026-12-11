/*
 * Plasma Profiler GPU timing for Direct3D 12. Header only, C++, optional: include it next to plasma_profiler.h in an app
 * that wants its D3D12 passes on the GPU page and has no GPU timer of its own. An app that only uses scopes never needs
 * it. Engines with their own timestamp queries call plp_gpu_pass directly instead.
 *
 * One context times the passes of one command queue: a graphics (direct), compute or copy queue. Each pass writes two
 * timestamp queries; at the end of the frame they are resolved into a readback buffer, and a few frames later, once the
 * GPU is done with them, the context reports them with plp_gpu_pass. The queue's clock is calibrated against the CPU
 * clock with GetClockCalibration once a second.
 *
 *   plp_d3d12_desc desc;
 *   plp_d3d12_desc_defaults(&desc);
 *   desc.device = device;
 *   desc.queue = directQueue;
 *   desc.kind = PLP_GPU_GRAPHICS;
 *   plp_d3d12* gpu = plp_d3d12_create(&desc);
 *
 *   while (running)
 *   {
 *     PLP_FRAME();
 *     plp_d3d12_new_frame(gpu);                 // after the previous frame's lists went to the queue
 *     const uint32_t pass = plp_d3d12_begin(gpu, list, "Shadow maps");
 *     ...                                       // record the pass
 *     plp_d3d12_end(gpu, list, pass);
 *     plp_d3d12_resolve(gpu, list);             // in the frame's last list on this queue
 *     queue->ExecuteCommandLists(...);
 *   }
 *
 *   // before releasing the device, once the GPU is idle:
 *   plp_d3d12_destroy(gpu);
 *
 * Every function accepts a NULL context and then does nothing, so an app can keep its calls when timing is off (or when
 * a copy queue cannot write timestamps). plp_d3d12_begin and plp_d3d12_end may be called from several threads that
 * record command lists for the same frame; plp_d3d12_new_frame and plp_d3d12_resolve from one thread. Link d3d12.lib.
 *
 * MIT License, Copyright (c) 2026 Plasma Technology. See SDK/LICENSE.
 */

#ifndef PLASMA_PROFILER_D3D12_H
#define PLASMA_PROFILER_D3D12_H

#ifndef __cplusplus
#  error plasma_profiler_d3d12.h is C++: D3D12 apps in C report passes with plp_gpu_pass from plasma_profiler.h
#endif

#include "plasma_profiler.h"

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>

#include <stdlib.h>
#include <string.h>

/* plp_d3d12_begin returns it when the pass is not timed: no context, no free slot, or too many passes this frame. */
#define PLP_D3D12_NO_PASS 0xFFFFFFFFu

struct plp_d3d12_desc
{
  ID3D12Device* device;
  ID3D12CommandQueue* queue;
  plp_gpu_queue kind;        /* the queue's type: PLP_GPU_GRAPHICS (direct), PLP_GPU_COMPUTE or PLP_GPU_COPY */
  uint32_t max_passes;       /* passes per frame; default 64 */
  uint32_t frames_in_flight; /* frames whose results may still be on their way; default 4 */
  uint32_t calibrate_ms;     /* how often the GPU clock is calibrated again; default 1000 */
};

struct plp_d3d12_stats
{
  uint64_t passes_reported;
  uint64_t frames_skipped; /* frames not timed because every slot was still waiting for the GPU */
  uint64_t passes_skipped; /* passes past max_passes */
};

struct plp_d3d12
{
  ID3D12Device* device;
  ID3D12CommandQueue* queue;
  plp_gpu_queue kind;
  ID3D12QueryHeap* heap;
  ID3D12Resource* readback; /* 2 timestamps per pass, max_passes per slot, one slot per frame in flight */
  ID3D12Fence* fence;
  uint64_t fence_value;
  uint64_t ticks_per_second;
  uint64_t qpc_per_second;
  uint64_t next_calibration_us;
  uint32_t calibrate_ms;
  uint32_t max_passes;
  uint32_t frames;
  uint32_t current; /* the slot recording this frame; PLP_D3D12_NO_PASS when this frame is not timed */
  uint32_t next;    /* the slot the next frame records into */
  plp_d3d12_stats stats;

  struct slot
  {
    uint64_t frame_index;
    uint64_t fence_value;
    volatile LONG pass_count;
    int state; /* 0 free, 1 recording, 2 submitted */
    int resolved;
  }* slots;
  uint32_t* names;  /* per slot and pass */
  uint32_t* counts; /* per slot and pass: draws, dispatches, barriers */
  uint8_t* ended;   /* per slot and pass */
};

inline void plp_d3d12_desc_defaults(plp_d3d12_desc* desc)
{
  memset(desc, 0, sizeof(*desc));
  desc->kind = PLP_GPU_GRAPHICS;
  desc->max_passes = 64;
  desc->frames_in_flight = 4;
  desc->calibrate_ms = 1000;
}

/* QueryPerformanceCounter ticks on the SDK clock (plp_time_us), the same conversion it uses. */
inline uint64_t plp_d3d12_qpc_to_us(uint64_t qpc, uint64_t qpc_per_second)
{
  return qpc / qpc_per_second * 1000000u + qpc % qpc_per_second * 1000000u / qpc_per_second;
}

inline void plp_d3d12_calibrate(plp_d3d12* ctx)
{
  UINT64 gpu = 0;
  UINT64 cpu = 0;
  if (ctx && SUCCEEDED(ctx->queue->GetClockCalibration(&gpu, &cpu)))
    plp_gpu_calibrate_queue(ctx->kind, plp_d3d12_qpc_to_us(cpu, ctx->qpc_per_second), gpu, ctx->ticks_per_second);
}

inline void plp_d3d12_destroy(plp_d3d12* ctx)
{
  if (!ctx)
    return;
  if (ctx->heap)
    ctx->heap->Release();
  if (ctx->readback)
    ctx->readback->Release();
  if (ctx->fence)
    ctx->fence->Release();
  free(ctx->slots);
  free(ctx->names);
  free(ctx->counts);
  free(ctx->ended);
  free(ctx);
}

/* Returns NULL when the queue cannot write timestamps (some copy queues) or a resource cannot be created. */
inline plp_d3d12* plp_d3d12_create(const plp_d3d12_desc* desc)
{
  plp_d3d12* ctx;
  D3D12_QUERY_HEAP_DESC heap = {};
  D3D12_HEAP_PROPERTIES props = {};
  D3D12_RESOURCE_DESC buffer = {};
  UINT64 frequency = 0;
  LARGE_INTEGER qpc;
  uint32_t total;

  if (!desc || !desc->device || !desc->queue || desc->max_passes == 0 || desc->frames_in_flight == 0)
    return NULL;

  if (desc->kind == PLP_GPU_COPY)
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options = {};
    if (FAILED(desc->device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) || !options.CopyQueueTimestampQueriesSupported)
      return NULL;
  }

  if (FAILED(desc->queue->GetTimestampFrequency(&frequency)) || frequency == 0)
    return NULL;

  ctx = (plp_d3d12*)calloc(1, sizeof(plp_d3d12));
  if (!ctx)
    return NULL;

  ctx->device = desc->device;
  ctx->queue = desc->queue;
  ctx->kind = desc->kind;
  ctx->max_passes = desc->max_passes;
  ctx->frames = desc->frames_in_flight;
  ctx->calibrate_ms = desc->calibrate_ms;
  ctx->current = PLP_D3D12_NO_PASS;
  ctx->ticks_per_second = frequency;
  QueryPerformanceFrequency(&qpc);
  ctx->qpc_per_second = (uint64_t)qpc.QuadPart;

  total = ctx->max_passes * ctx->frames;
  ctx->slots = (plp_d3d12::slot*)calloc(ctx->frames, sizeof(plp_d3d12::slot));
  ctx->names = (uint32_t*)calloc(total, sizeof(uint32_t));
  ctx->counts = (uint32_t*)calloc(total * 3u, sizeof(uint32_t));
  ctx->ended = (uint8_t*)calloc(total, 1);

  heap.Type = desc->kind == PLP_GPU_COPY ? D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP : D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  heap.Count = total * 2u;

  props.Type = D3D12_HEAP_TYPE_READBACK;
  buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  buffer.Width = (UINT64)total * 2u * sizeof(uint64_t);
  buffer.Height = 1;
  buffer.DepthOrArraySize = 1;
  buffer.MipLevels = 1;
  buffer.SampleDesc.Count = 1;
  buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

  if (!ctx->slots || !ctx->names || !ctx->counts || !ctx->ended ||
      FAILED(desc->device->CreateQueryHeap(&heap, __uuidof(ID3D12QueryHeap), (void**)&ctx->heap)) ||
      FAILED(desc->device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void**)&ctx->readback)) ||
      FAILED(desc->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&ctx->fence)))
  {
    plp_d3d12_destroy(ctx);
    return NULL;
  }

  plp_d3d12_calibrate(ctx);
  ctx->next_calibration_us = plp_time_us() + (uint64_t)ctx->calibrate_ms * 1000u;
  return ctx;
}

/* Reports the passes of every frame the GPU has finished. */
inline void plp_d3d12_collect(plp_d3d12* ctx)
{
  const uint64_t completed = ctx->fence->GetCompletedValue();
  uint32_t k;

  /* oldest first: the slot due next was filled longest ago */
  for (k = 0; k < ctx->frames; ++k)
  {
    const uint32_t s = (ctx->next + k) % ctx->frames;
    plp_d3d12::slot* slot = &ctx->slots[s];
    uint32_t count;
    uint32_t i;
    const uint64_t* ticks = NULL;
    D3D12_RANGE range;
    D3D12_RANGE written = {0, 0};
    void* mapped = NULL;

    if (slot->state != 2 || slot->fence_value > completed)
      continue;

    count = (uint32_t)slot->pass_count < ctx->max_passes ? (uint32_t)slot->pass_count : ctx->max_passes;
    range.Begin = (SIZE_T)s * ctx->max_passes * 2u * sizeof(uint64_t);
    range.End = range.Begin + (SIZE_T)count * 2u * sizeof(uint64_t);

    if (slot->resolved && count > 0 && SUCCEEDED(ctx->readback->Map(0, &range, &mapped)))
    {
      ticks = (const uint64_t*)((const uint8_t*)mapped + range.Begin);
      plp_gpu_frame(slot->frame_index);
      for (i = 0; i < count; ++i)
      {
        const uint32_t p = s * ctx->max_passes + i;
        if (!ctx->ended[p])
          continue;
        plp_gpu_pass_id(ctx->kind, ctx->names[p], ticks[i * 2u], ticks[i * 2u + 1u], 0);
        plp_gpu_pass_counts(ctx->counts[p * 3u], ctx->counts[p * 3u + 1u], ctx->counts[p * 3u + 2u]);
        ++ctx->stats.passes_reported;
      }
      plp_gpu_frame(0);
      ctx->readback->Unmap(0, &written);
    }

    slot->state = 0;
  }
}

/* Starts timing a new frame: call it once per frame after PLP_FRAME, once the previous frame's command lists for this
   queue have been executed. It reports the frames the GPU has finished and calibrates the clock when it is due. */
inline void plp_d3d12_new_frame(plp_d3d12* ctx)
{
  uint64_t now;

  if (!ctx)
    return;

  /* the previous frame's work is on the queue: the fence passes it once the GPU is done */
  if (ctx->current != PLP_D3D12_NO_PASS)
  {
    plp_d3d12::slot* slot = &ctx->slots[ctx->current];
    if (SUCCEEDED(ctx->queue->Signal(ctx->fence, ++ctx->fence_value)))
    {
      slot->fence_value = ctx->fence_value;
      slot->state = 2;
    }
    else
    {
      slot->state = 0;
    }
  }

  plp_d3d12_collect(ctx);

  now = plp_time_us();
  if (now >= ctx->next_calibration_us)
  {
    plp_d3d12_calibrate(ctx);
    ctx->next_calibration_us = now + (uint64_t)ctx->calibrate_ms * 1000u;
  }

  if (ctx->slots[ctx->next].state != 0)
  {
    /* the GPU is more than frames_in_flight frames behind: this frame is not timed */
    ++ctx->stats.frames_skipped;
    ctx->current = PLP_D3D12_NO_PASS;
    return;
  }

  ctx->current = ctx->next;
  ctx->next = (ctx->next + 1) % ctx->frames;
  ctx->slots[ctx->current].frame_index = plp_frame_index();
  ctx->slots[ctx->current].pass_count = 0;
  ctx->slots[ctx->current].resolved = 0;
  ctx->slots[ctx->current].state = 1;
}

/* Starts a pass: writes its first timestamp into 'list'. Returns the pass for plp_d3d12_end, or PLP_D3D12_NO_PASS. */
inline uint32_t plp_d3d12_begin_id(plp_d3d12* ctx, ID3D12GraphicsCommandList* list, uint32_t name_id)
{
  uint32_t pass;
  uint32_t p;

  if (!ctx || ctx->current == PLP_D3D12_NO_PASS)
    return PLP_D3D12_NO_PASS;

  pass = (uint32_t)InterlockedIncrement(&ctx->slots[ctx->current].pass_count) - 1u;
  if (pass >= ctx->max_passes)
  {
    ++ctx->stats.passes_skipped;
    return PLP_D3D12_NO_PASS;
  }

  p = ctx->current * ctx->max_passes + pass;
  ctx->names[p] = name_id;
  ctx->counts[p * 3u] = ctx->counts[p * 3u + 1u] = ctx->counts[p * 3u + 2u] = 0;
  ctx->ended[p] = 0;
  list->EndQuery(ctx->heap, D3D12_QUERY_TYPE_TIMESTAMP, p * 2u);
  return pass;
}

inline uint32_t plp_d3d12_begin(plp_d3d12* ctx, ID3D12GraphicsCommandList* list, const char* name)
{
  return ctx && ctx->current != PLP_D3D12_NO_PASS ? plp_d3d12_begin_id(ctx, list, plp_string(name)) : PLP_D3D12_NO_PASS;
}

/* Ends a pass: writes its second timestamp into 'list' (the list that began it, or a later one on the same queue). */
inline void plp_d3d12_end(plp_d3d12* ctx, ID3D12GraphicsCommandList* list, uint32_t pass)
{
  uint32_t p;

  if (!ctx || ctx->current == PLP_D3D12_NO_PASS || pass >= ctx->max_passes)
    return;

  p = ctx->current * ctx->max_passes + pass;
  list->EndQuery(ctx->heap, D3D12_QUERY_TYPE_TIMESTAMP, p * 2u + 1u);
  ctx->ended[p] = 1;
}

/* Draw, dispatch and barrier counts of a pass, shown on the GPU page. */
inline void plp_d3d12_counts(plp_d3d12* ctx, uint32_t pass, uint32_t draws, uint32_t dispatches, uint32_t barriers)
{
  uint32_t p;

  if (!ctx || ctx->current == PLP_D3D12_NO_PASS || pass >= ctx->max_passes)
    return;

  p = ctx->current * ctx->max_passes + pass;
  ctx->counts[p * 3u] = draws;
  ctx->counts[p * 3u + 1u] = dispatches;
  ctx->counts[p * 3u + 2u] = barriers;
}

/* Copies this frame's timestamps to the readback buffer. Record it in the frame's last command list on this queue,
   after every pass has ended. */
inline void plp_d3d12_resolve(plp_d3d12* ctx, ID3D12GraphicsCommandList* list)
{
  plp_d3d12::slot* slot;
  uint32_t count;
  uint32_t first;

  if (!ctx || ctx->current == PLP_D3D12_NO_PASS)
    return;

  slot = &ctx->slots[ctx->current];
  count = (uint32_t)slot->pass_count < ctx->max_passes ? (uint32_t)slot->pass_count : ctx->max_passes;
  if (count == 0)
    return;

  first = ctx->current * ctx->max_passes * 2u;
  list->ResolveQueryData(ctx->heap, D3D12_QUERY_TYPE_TIMESTAMP, first, count * 2u, ctx->readback, (UINT64)first * sizeof(uint64_t));
  slot->resolved = 1;
}

inline void plp_d3d12_get_stats(const plp_d3d12* ctx, plp_d3d12_stats* out_stats)
{
  if (ctx)
    *out_stats = ctx->stats;
  else
    memset(out_stats, 0, sizeof(*out_stats));
}

#endif /* PLASMA_PROFILER_D3D12_H */
