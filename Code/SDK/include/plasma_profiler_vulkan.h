/*
 * Plasma Profiler GPU timing for Vulkan. Header only, C99 or C++, optional: include it next to plasma_profiler.h in an
 * app that wants its Vulkan passes on the GPU page and has no GPU timer of its own. An app that only uses scopes never
 * needs it. Engines with their own timestamp queries call plp_gpu_pass directly instead.
 *
 * One context times the passes of one VkQueue. Each pass writes two timestamps into a VkQueryPool; a few frames later,
 * once they are available, the context reports them with plp_gpu_pass. The GPU clock is calibrated against the CPU clock
 * with VK_KHR_calibrated_timestamps or VK_EXT_calibrated_timestamps when the device was created with one of them. On
 * drivers without them it falls back to a host sync: it drains the queue, writes one timestamp and takes the CPU time
 * around it, at start-up and then every few seconds (the drain is a short GPU bubble, so the interval is configurable).
 *
 *   plp_vulkan_desc desc;
 *   plp_vulkan_desc_defaults(&desc);
 *   desc.instance = instance;
 *   desc.physical_device = physicalDevice;
 *   desc.device = device;
 *   desc.queue = graphicsQueue;
 *   desc.queue_family = graphicsFamily;
 *   desc.kind = PLP_GPU_GRAPHICS;
 *   desc.calibrated_timestamps = 1;           // the device was created with VK_KHR or VK_EXT_calibrated_timestamps
 *   plp_vulkan* gpu = plp_vulkan_create(&desc);
 *
 *   while (running)
 *   {
 *     PLP_FRAME();
 *     vkBeginCommandBuffer(cmd, ...);
 *     plp_vulkan_new_frame(gpu, cmd);          // first: resets this frame's queries, outside a render pass
 *     uint32_t pass = plp_vulkan_begin(gpu, cmd, "Shadow maps");
 *     ...                                      // record the pass
 *     plp_vulkan_end(gpu, cmd, pass);
 *     vkEndCommandBuffer(cmd);
 *     vkQueueSubmit(graphicsQueue, ...);
 *   }
 *
 *   vkDeviceWaitIdle(device);
 *   plp_vulkan_new_frame(gpu, VK_NULL_HANDLE); // reports the last frames
 *   plp_vulkan_destroy(gpu);
 *
 * Every function accepts a NULL context and then does nothing. plp_vulkan_new_frame may submit to the queue (for the
 * host sync), so call it from the thread that submits to that queue. Timestamps are written at the bottom of the pipe,
 * as Direct3D 12 writes them, so a pass ends when all its work has. With VK_NO_PROTOTYPES (volk and similar), set
 * desc.get_instance_proc_addr; otherwise the loader's vkGetInstanceProcAddr is used.
 *
 * MIT License, Copyright (c) 2026 Plasma Technology. See SDK/LICENSE.
 */

#ifndef PLASMA_PROFILER_VULKAN_H
#define PLASMA_PROFILER_VULKAN_H

#include "plasma_profiler.h"

#include <vulkan/vulkan.h>

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* plp_vulkan_begin returns it when the pass is not timed: no context, no free slot, or too many passes this frame. */
#define PLP_VULKAN_NO_PASS 0xFFFFFFFFu

typedef struct plp_vulkan_desc
{
  VkInstance instance;
  VkPhysicalDevice physical_device;
  VkDevice device;
  VkQueue queue;
  uint32_t queue_family;
  plp_gpu_queue kind;            /* PLP_GPU_GRAPHICS, PLP_GPU_COMPUTE or PLP_GPU_COPY (a transfer queue) */
  int calibrated_timestamps;     /* 1 when the device was created with VK_KHR_ or VK_EXT_calibrated_timestamps */
  int host_query_reset;          /* 1 when the device has hostQueryReset on (Vulkan 1.2 or VK_EXT_host_query_reset): queries
                                    are reset on the CPU, which a transfer-only queue needs */
  PFN_vkGetInstanceProcAddr get_instance_proc_addr; /* NULL: the loader's vkGetInstanceProcAddr */
  uint32_t max_passes;           /* passes per frame; default 64 */
  uint32_t frames_in_flight;     /* frames whose results may still be on their way; default 4 */
  uint32_t calibrate_ms;         /* how often the clock is calibrated with calibrated timestamps; default 1000 */
  uint32_t host_sync_ms;         /* how often the host sync fallback runs again; default 5000, 0 = only at start-up */
} plp_vulkan_desc;

typedef struct plp_vulkan_stats
{
  uint64_t passes_reported;
  uint64_t frames_skipped; /* frames not timed because every slot was still waiting for the GPU */
  uint64_t frames_lost;    /* frames whose timestamps never became available (their commands were not submitted) */
  uint64_t passes_skipped; /* passes past max_passes */
  uint64_t calibrations;
  int calibrated_timestamps; /* 1 when the context calibrates with calibrated timestamps, 0 with the host sync */
} plp_vulkan_stats;

typedef struct plp_vulkan_slot
{
  uint64_t frame_index;
  uint64_t new_frame; /* the context's frame count when the slot was filled */
  uint32_t pass_count;
  int state; /* 0 free, 1 recording, 2 waiting for results */
} plp_vulkan_slot;

typedef struct plp_vulkan
{
  VkDevice device;
  VkQueue queue;
  plp_gpu_queue kind;
  VkQueryPool pool;
  uint64_t valid_mask;   /* timestampValidBits */
  double ns_per_tick;    /* timestampPeriod */
  uint32_t max_passes;
  uint32_t frames;
  uint32_t current;      /* the slot recording this frame; PLP_VULKAN_NO_PASS when this frame is not timed */
  uint32_t next;
  uint64_t frame_count;  /* plp_vulkan_new_frame calls */
  uint64_t next_calibration_us;
  uint32_t calibrate_ms;
  VkTimeDomainEXT host_domain;
  int use_calibrated;
  int host_reset;
  plp_vulkan_slot* slots;
  uint32_t* names;  /* per slot and pass */
  uint32_t* counts; /* per slot and pass: draws, dispatches, barriers */
  uint8_t* ended;   /* per slot and pass */
  uint64_t* results;
  plp_vulkan_stats stats;

  /* the host sync fallback: its own command buffer, fence and query */
  VkCommandPool sync_pool;
  VkCommandBuffer sync_cmd;
  VkFence sync_fence;
  uint32_t sync_query;

  PFN_vkDestroyQueryPool DestroyQueryPool;
  PFN_vkCmdResetQueryPool CmdResetQueryPool;
  PFN_vkCmdWriteTimestamp CmdWriteTimestamp;
  PFN_vkGetQueryPoolResults GetQueryPoolResults;
  PFN_vkDestroyCommandPool DestroyCommandPool;
  PFN_vkBeginCommandBuffer BeginCommandBuffer;
  PFN_vkEndCommandBuffer EndCommandBuffer;
  PFN_vkResetCommandBuffer ResetCommandBuffer;
  PFN_vkDestroyFence DestroyFence;
  PFN_vkResetFences ResetFences;
  PFN_vkWaitForFences WaitForFences;
  PFN_vkQueueSubmit QueueSubmit;
  PFN_vkQueueWaitIdle QueueWaitIdle;
  PFN_vkGetCalibratedTimestampsEXT GetCalibratedTimestamps;
  PFN_vkResetQueryPoolEXT ResetQueryPool;
} plp_vulkan;

static inline void plp_vulkan_desc_defaults(plp_vulkan_desc* desc)
{
  memset(desc, 0, sizeof(*desc));
  desc->kind = PLP_GPU_GRAPHICS;
  desc->max_passes = 64;
  desc->frames_in_flight = 4;
  desc->calibrate_ms = 1000;
  desc->host_sync_ms = 5000;
}

/* GPU ticks in nanoseconds, so every GPU reports at 1 GHz whatever its timestampPeriod. */
static inline uint64_t plp_vulkan_ticks_to_ns(const plp_vulkan* ctx, uint64_t ticks)
{
  ticks &= ctx->valid_mask;
  return ctx->ns_per_tick == 1.0 ? ticks : (uint64_t)((double)ticks * ctx->ns_per_tick);
}

/* A host time domain value on the SDK clock (plp_time_us): QueryPerformanceCounter on Windows, CLOCK_MONOTONIC in
   nanoseconds elsewhere. */
static inline uint64_t plp_vulkan_host_to_us(uint64_t host)
{
#if defined(_WIN32)
  LARGE_INTEGER f;
  uint64_t qpc_per_second;
  QueryPerformanceFrequency(&f);
  qpc_per_second = (uint64_t)f.QuadPart;
  return host / qpc_per_second * 1000000u + host % qpc_per_second * 1000000u / qpc_per_second;
#else
  return host / 1000u;
#endif
}

/* Calibrates with calibrated timestamps: one call returns the GPU and the host clock at the same moment. */
static inline int plp_vulkan_calibrate_calibrated(plp_vulkan* ctx)
{
  VkCalibratedTimestampInfoEXT info[2];
  uint64_t values[2] = {0, 0};
  uint64_t deviation = 0;

  memset(info, 0, sizeof(info));
  info[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
  info[0].timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
  info[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
  info[1].timeDomain = ctx->host_domain;

  if (ctx->GetCalibratedTimestamps(ctx->device, 2, info, values, &deviation) != VK_SUCCESS)
    return 0;

  plp_gpu_calibrate_queue(ctx->kind, plp_vulkan_host_to_us(values[1]), plp_vulkan_ticks_to_ns(ctx, values[0]), 1000000000u);
  ++ctx->stats.calibrations;
  return 1;
}

/* Calibrates without the extension: drains the queue, writes one timestamp and takes the CPU time around it. The
   timestamp was written between the two CPU times; the middle is the best guess. */
static inline int plp_vulkan_calibrate_host_sync(plp_vulkan* ctx)
{
  VkCommandBufferBeginInfo begin;
  VkSubmitInfo submit;
  uint64_t before;
  uint64_t after;
  uint64_t ticks = 0;

  if (!ctx->sync_cmd)
    return 0;

  memset(&begin, 0, sizeof(begin));
  begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (ctx->ResetCommandBuffer(ctx->sync_cmd, 0) != VK_SUCCESS || ctx->BeginCommandBuffer(ctx->sync_cmd, &begin) != VK_SUCCESS)
    return 0;
  if (ctx->host_reset)
    ctx->ResetQueryPool(ctx->device, ctx->pool, ctx->sync_query, 1);
  else
    ctx->CmdResetQueryPool(ctx->sync_cmd, ctx->pool, ctx->sync_query, 1);
  ctx->CmdWriteTimestamp(ctx->sync_cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx->pool, ctx->sync_query);
  if (ctx->EndCommandBuffer(ctx->sync_cmd) != VK_SUCCESS)
    return 0;

  memset(&submit, 0, sizeof(submit));
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &ctx->sync_cmd;

  ctx->QueueWaitIdle(ctx->queue);
  ctx->ResetFences(ctx->device, 1, &ctx->sync_fence);
  before = plp_time_us();
  if (ctx->QueueSubmit(ctx->queue, 1, &submit, ctx->sync_fence) != VK_SUCCESS)
    return 0;
  if (ctx->WaitForFences(ctx->device, 1, &ctx->sync_fence, VK_TRUE, 1000000000u) != VK_SUCCESS)
    return 0;
  after = plp_time_us();

  if (ctx->GetQueryPoolResults(ctx->device, ctx->pool, ctx->sync_query, 1, sizeof(ticks), &ticks, sizeof(ticks), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
    return 0;

  plp_gpu_calibrate_queue(ctx->kind, before + (after - before) / 2u, plp_vulkan_ticks_to_ns(ctx, ticks), 1000000000u);
  ++ctx->stats.calibrations;
  return 1;
}

static inline int plp_vulkan_calibrate(plp_vulkan* ctx)
{
  return ctx->use_calibrated ? plp_vulkan_calibrate_calibrated(ctx) : plp_vulkan_calibrate_host_sync(ctx);
}

static inline void plp_vulkan_destroy(plp_vulkan* ctx)
{
  if (!ctx)
    return;
  if (ctx->sync_fence)
    ctx->DestroyFence(ctx->device, ctx->sync_fence, NULL);
  if (ctx->sync_pool)
    ctx->DestroyCommandPool(ctx->device, ctx->sync_pool, NULL); /* frees sync_cmd */
  if (ctx->pool)
    ctx->DestroyQueryPool(ctx->device, ctx->pool, NULL);
  free(ctx->slots);
  free(ctx->names);
  free(ctx->counts);
  free(ctx->ended);
  free(ctx->results);
  free(ctx);
}

/* Returns NULL when the queue family cannot write timestamps or a Vulkan object cannot be created. */
static inline plp_vulkan* plp_vulkan_create(const plp_vulkan_desc* desc)
{
  PFN_vkGetInstanceProcAddr gipa;
  PFN_vkGetDeviceProcAddr gdpa;
  PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
  PFN_vkCreateQueryPool CreateQueryPool;
  PFN_vkCreateCommandPool CreateCommandPool;
  PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
  PFN_vkCreateFence CreateFence;
  VkPhysicalDeviceProperties properties;
  VkQueueFamilyProperties* families;
  uint32_t family_count = 0;
  uint32_t valid_bits;
  VkQueueFlags queue_flags;
  VkQueryPoolCreateInfo pool_info;
  plp_vulkan* ctx;
  uint32_t total;

  if (!desc || !desc->device || !desc->physical_device || !desc->instance || !desc->queue || desc->max_passes == 0 || desc->frames_in_flight == 0)
    return NULL;

#if defined(VK_NO_PROTOTYPES)
  gipa = desc->get_instance_proc_addr;
#else
  gipa = desc->get_instance_proc_addr ? desc->get_instance_proc_addr : vkGetInstanceProcAddr;
#endif
  if (!gipa)
    return NULL;

  gdpa = (PFN_vkGetDeviceProcAddr)gipa(desc->instance, "vkGetDeviceProcAddr");
  GetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)gipa(desc->instance, "vkGetPhysicalDeviceProperties");
  GetPhysicalDeviceQueueFamilyProperties = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(desc->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
  if (!gdpa || !GetPhysicalDeviceProperties || !GetPhysicalDeviceQueueFamilyProperties)
    return NULL;

  /* the queue family must write timestamps */
  GetPhysicalDeviceQueueFamilyProperties(desc->physical_device, &family_count, NULL);
  if (desc->queue_family >= family_count)
    return NULL;
  families = (VkQueueFamilyProperties*)malloc(family_count * sizeof(VkQueueFamilyProperties));
  if (!families)
    return NULL;
  GetPhysicalDeviceQueueFamilyProperties(desc->physical_device, &family_count, families);
  valid_bits = families[desc->queue_family].timestampValidBits;
  queue_flags = families[desc->queue_family].queueFlags;
  free(families);
  if (valid_bits == 0)
    return NULL;
  /* vkCmdResetQueryPool needs a graphics or compute queue: a transfer queue needs host query reset */
  if (!(queue_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) && !desc->host_query_reset)
    return NULL;

  GetPhysicalDeviceProperties(desc->physical_device, &properties);

  ctx = (plp_vulkan*)calloc(1, sizeof(plp_vulkan));
  if (!ctx)
    return NULL;

  ctx->device = desc->device;
  ctx->queue = desc->queue;
  ctx->kind = desc->kind;
  ctx->valid_mask = valid_bits >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << valid_bits) - 1u);
  ctx->ns_per_tick = properties.limits.timestampPeriod > 0.0f ? (double)properties.limits.timestampPeriod : 1.0;
  ctx->max_passes = desc->max_passes;
  ctx->frames = desc->frames_in_flight;
  ctx->current = PLP_VULKAN_NO_PASS;

#define PLP_VK_LOAD(name) ctx->name = (PFN_vk##name)gdpa(desc->device, "vk" #name)
  PLP_VK_LOAD(DestroyQueryPool);
  PLP_VK_LOAD(CmdResetQueryPool);
  PLP_VK_LOAD(CmdWriteTimestamp);
  PLP_VK_LOAD(GetQueryPoolResults);
  PLP_VK_LOAD(DestroyCommandPool);
  PLP_VK_LOAD(BeginCommandBuffer);
  PLP_VK_LOAD(EndCommandBuffer);
  PLP_VK_LOAD(ResetCommandBuffer);
  PLP_VK_LOAD(DestroyFence);
  PLP_VK_LOAD(ResetFences);
  PLP_VK_LOAD(WaitForFences);
  PLP_VK_LOAD(QueueSubmit);
  PLP_VK_LOAD(QueueWaitIdle);
#undef PLP_VK_LOAD
  CreateQueryPool = (PFN_vkCreateQueryPool)gdpa(desc->device, "vkCreateQueryPool");
  CreateCommandPool = (PFN_vkCreateCommandPool)gdpa(desc->device, "vkCreateCommandPool");
  AllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)gdpa(desc->device, "vkAllocateCommandBuffers");
  CreateFence = (PFN_vkCreateFence)gdpa(desc->device, "vkCreateFence");

  if (desc->host_query_reset)
  {
    ctx->ResetQueryPool = (PFN_vkResetQueryPoolEXT)gdpa(desc->device, "vkResetQueryPool");
    if (!ctx->ResetQueryPool)
      ctx->ResetQueryPool = (PFN_vkResetQueryPoolEXT)gdpa(desc->device, "vkResetQueryPoolEXT");
    ctx->host_reset = ctx->ResetQueryPool != NULL;
    if (!ctx->host_reset && !(queue_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
    {
      free(ctx);
      return NULL;
    }
  }

  if (!ctx->DestroyQueryPool || !ctx->CmdResetQueryPool || !ctx->CmdWriteTimestamp || !ctx->GetQueryPoolResults || !ctx->DestroyCommandPool ||
      !ctx->BeginCommandBuffer || !ctx->EndCommandBuffer || !ctx->ResetCommandBuffer || !ctx->DestroyFence || !ctx->ResetFences ||
      !ctx->WaitForFences || !ctx->QueueSubmit || !ctx->QueueWaitIdle || !CreateQueryPool || !CreateCommandPool || !AllocateCommandBuffers || !CreateFence)
  {
    free(ctx);
    return NULL;
  }

  total = ctx->max_passes * ctx->frames;
  ctx->slots = (plp_vulkan_slot*)calloc(ctx->frames, sizeof(plp_vulkan_slot));
  ctx->names = (uint32_t*)calloc(total, sizeof(uint32_t));
  ctx->counts = (uint32_t*)calloc((size_t)total * 3u, sizeof(uint32_t));
  ctx->ended = (uint8_t*)calloc(total, 1);
  ctx->results = (uint64_t*)calloc((size_t)ctx->max_passes * 2u, sizeof(uint64_t));
  ctx->sync_query = total * 2u;

  memset(&pool_info, 0, sizeof(pool_info));
  pool_info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
  pool_info.queryType = VK_QUERY_TYPE_TIMESTAMP;
  pool_info.queryCount = total * 2u + 1u; /* and one for the host sync */
  if (!ctx->slots || !ctx->names || !ctx->counts || !ctx->ended || !ctx->results || CreateQueryPool(desc->device, &pool_info, NULL, &ctx->pool) != VK_SUCCESS)
  {
    plp_vulkan_destroy(ctx);
    return NULL;
  }

  /* calibrated timestamps, when the device has them for a host clock the SDK uses */
  if (desc->calibrated_timestamps)
  {
    PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT GetDomains = (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)gipa(desc->instance, "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR");
    if (!GetDomains)
      GetDomains = (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)gipa(desc->instance, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT");
    ctx->GetCalibratedTimestamps = (PFN_vkGetCalibratedTimestampsEXT)gdpa(desc->device, "vkGetCalibratedTimestampsKHR");
    if (!ctx->GetCalibratedTimestamps)
      ctx->GetCalibratedTimestamps = (PFN_vkGetCalibratedTimestampsEXT)gdpa(desc->device, "vkGetCalibratedTimestampsEXT");

#if defined(_WIN32)
    ctx->host_domain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT;
#else
    ctx->host_domain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT;
#endif

    if (GetDomains && ctx->GetCalibratedTimestamps)
    {
      VkTimeDomainEXT domains[16];
      uint32_t count = 16;
      uint32_t i;
      int device_domain = 0;
      int host_domain = 0;
      if (GetDomains(desc->physical_device, &count, domains) >= 0)
      {
        for (i = 0; i < count; ++i)
        {
          device_domain |= domains[i] == VK_TIME_DOMAIN_DEVICE_EXT;
          host_domain |= domains[i] == ctx->host_domain;
        }
      }
      ctx->use_calibrated = device_domain && host_domain;
    }
  }
  ctx->stats.calibrated_timestamps = ctx->use_calibrated;

  if (ctx->use_calibrated)
  {
    ctx->calibrate_ms = desc->calibrate_ms;
  }
  else
  {
    VkCommandPoolCreateInfo cp;
    VkCommandBufferAllocateInfo ca;
    VkFenceCreateInfo fi;

    memset(&cp, 0, sizeof(cp));
    cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp.queueFamilyIndex = desc->queue_family;
    memset(&ca, 0, sizeof(ca));
    ca.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1;
    memset(&fi, 0, sizeof(fi));
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

    if (CreateCommandPool(desc->device, &cp, NULL, &ctx->sync_pool) != VK_SUCCESS ||
        (ca.commandPool = ctx->sync_pool, AllocateCommandBuffers(desc->device, &ca, &ctx->sync_cmd)) != VK_SUCCESS ||
        CreateFence(desc->device, &fi, NULL, &ctx->sync_fence) != VK_SUCCESS)
    {
      plp_vulkan_destroy(ctx);
      return NULL;
    }
    ctx->calibrate_ms = desc->host_sync_ms;
  }

  plp_vulkan_calibrate(ctx);
  ctx->next_calibration_us = ctx->calibrate_ms ? plp_time_us() + (uint64_t)ctx->calibrate_ms * 1000u : ~(uint64_t)0;
  return ctx;
}

/* Reports the passes of every frame whose timestamps are available. */
static inline void plp_vulkan_collect(plp_vulkan* ctx)
{
  uint32_t k;

  /* oldest first: the slot due next was filled longest ago */
  for (k = 0; k < ctx->frames; ++k)
  {
    const uint32_t s = (ctx->next + k) % ctx->frames;
    plp_vulkan_slot* slot = &ctx->slots[s];
    const uint32_t count = slot->pass_count < ctx->max_passes ? slot->pass_count : ctx->max_passes;
    VkResult result;
    uint32_t i;

    if (slot->state != 2)
      continue;

    if (count == 0)
    {
      slot->state = 0;
      continue;
    }

    result = ctx->GetQueryPoolResults(ctx->device, ctx->pool, s * ctx->max_passes * 2u, count * 2u, (size_t)count * 2u * sizeof(uint64_t), ctx->results, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (result == VK_NOT_READY)
    {
      /* a frame that stays unavailable this long was never submitted, or a pass never ended */
      if (ctx->frame_count - slot->new_frame > (uint64_t)ctx->frames * 4u)
      {
        ++ctx->stats.frames_lost;
        slot->state = 0;
      }
      continue;
    }

    if (result == VK_SUCCESS)
    {
      plp_gpu_frame(slot->frame_index);
      for (i = 0; i < count; ++i)
      {
        const uint32_t p = s * ctx->max_passes + i;
        if (!ctx->ended[p])
          continue;
        plp_gpu_pass_id(ctx->kind, ctx->names[p], plp_vulkan_ticks_to_ns(ctx, ctx->results[i * 2u]), plp_vulkan_ticks_to_ns(ctx, ctx->results[i * 2u + 1u]), 0);
        plp_gpu_pass_counts(ctx->counts[p * 3u], ctx->counts[p * 3u + 1u], ctx->counts[p * 3u + 2u]);
        ++ctx->stats.passes_reported;
      }
      plp_gpu_frame(0);
    }
    slot->state = 0;
  }
}

/* Starts timing a new frame: call it once per frame after PLP_FRAME, as the first command of a command buffer that runs
   on this queue before the frame's passes, outside a render pass. It reports the frames whose timestamps are available,
   calibrates the clock when it is due and resets this frame's queries in 'cmd' (or on the CPU with host_query_reset). With VK_NULL_HANDLE it only reports:
   call it so after vkDeviceWaitIdle at shutdown, to send the last frames. */
static inline void plp_vulkan_new_frame(plp_vulkan* ctx, VkCommandBuffer cmd)
{
  uint64_t now;

  if (!ctx)
    return;

  ++ctx->frame_count;
  if (ctx->current != PLP_VULKAN_NO_PASS)
    ctx->slots[ctx->current].state = 2;
  ctx->current = PLP_VULKAN_NO_PASS;

  plp_vulkan_collect(ctx);
  if (cmd == VK_NULL_HANDLE)
    return;

  now = plp_time_us();
  if (now >= ctx->next_calibration_us)
  {
    plp_vulkan_calibrate(ctx);
    ctx->next_calibration_us = now + (uint64_t)ctx->calibrate_ms * 1000u;
  }

  if (ctx->slots[ctx->next].state != 0)
  {
    /* the GPU is more than frames_in_flight frames behind: this frame is not timed */
    ++ctx->stats.frames_skipped;
    ctx->current = PLP_VULKAN_NO_PASS;
    return;
  }

  ctx->current = ctx->next;
  ctx->next = (ctx->next + 1) % ctx->frames;
  ctx->slots[ctx->current].frame_index = plp_frame_index();
  ctx->slots[ctx->current].new_frame = ctx->frame_count;
  ctx->slots[ctx->current].pass_count = 0;
  ctx->slots[ctx->current].state = 1;
  /* the slot's earlier results have been read, so the GPU is done with its queries */
  if (ctx->host_reset)
    ctx->ResetQueryPool(ctx->device, ctx->pool, ctx->current * ctx->max_passes * 2u, ctx->max_passes * 2u);
  else
    ctx->CmdResetQueryPool(cmd, ctx->pool, ctx->current * ctx->max_passes * 2u, ctx->max_passes * 2u);
}

/* Starts a pass: writes its first timestamp into 'cmd'. Returns the pass for plp_vulkan_end, or PLP_VULKAN_NO_PASS. */
static inline uint32_t plp_vulkan_begin_id(plp_vulkan* ctx, VkCommandBuffer cmd, uint32_t name_id)
{
  plp_vulkan_slot* slot;
  uint32_t pass;
  uint32_t p;

  if (!ctx || ctx->current == PLP_VULKAN_NO_PASS)
    return PLP_VULKAN_NO_PASS;

  slot = &ctx->slots[ctx->current];
  if (slot->pass_count >= ctx->max_passes)
  {
    ++ctx->stats.passes_skipped;
    return PLP_VULKAN_NO_PASS;
  }

  pass = slot->pass_count++;
  p = ctx->current * ctx->max_passes + pass;
  ctx->names[p] = name_id;
  ctx->counts[p * 3u] = ctx->counts[p * 3u + 1u] = ctx->counts[p * 3u + 2u] = 0;
  ctx->ended[p] = 0;
  ctx->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx->pool, p * 2u);
  return pass;
}

static inline uint32_t plp_vulkan_begin(plp_vulkan* ctx, VkCommandBuffer cmd, const char* name)
{
  return ctx && ctx->current != PLP_VULKAN_NO_PASS ? plp_vulkan_begin_id(ctx, cmd, plp_string(name)) : PLP_VULKAN_NO_PASS;
}

/* Ends a pass: writes its second timestamp into 'cmd' (the command buffer that began it, or a later one on the queue). */
static inline void plp_vulkan_end(plp_vulkan* ctx, VkCommandBuffer cmd, uint32_t pass)
{
  uint32_t p;

  if (!ctx || ctx->current == PLP_VULKAN_NO_PASS || pass >= ctx->max_passes)
    return;

  p = ctx->current * ctx->max_passes + pass;
  ctx->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx->pool, p * 2u + 1u);
  ctx->ended[p] = 1;
}

/* Draw, dispatch and barrier counts of a pass, shown on the GPU page. */
static inline void plp_vulkan_counts(plp_vulkan* ctx, uint32_t pass, uint32_t draws, uint32_t dispatches, uint32_t barriers)
{
  uint32_t p;

  if (!ctx || ctx->current == PLP_VULKAN_NO_PASS || pass >= ctx->max_passes)
    return;

  p = ctx->current * ctx->max_passes + pass;
  ctx->counts[p * 3u] = draws;
  ctx->counts[p * 3u + 1u] = dispatches;
  ctx->counts[p * 3u + 2u] = barriers;
}

static inline void plp_vulkan_get_stats(const plp_vulkan* ctx, plp_vulkan_stats* out_stats)
{
  if (ctx)
    *out_stats = ctx->stats;
  else
    memset(out_stats, 0, sizeof(*out_stats));
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PLASMA_PROFILER_VULKAN_H */
