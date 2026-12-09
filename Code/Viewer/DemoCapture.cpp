// The built-in demo capture: a made-up game loop with every kind of data the viewer shows, so each view can be tried
// without an instrumented application. All names are invented.
#include <Viewer/Session.h>

#include <cmath>

namespace ppv
{
  namespace
  {
    constexpr std::uint32_t kFrames = 900;
    constexpr double kBudgetMs = 16.67;

    struct Rng
    {
      std::uint32_t state;
      explicit Rng(std::uint32_t seed)
        : state(seed * 2654435761u + 12345u)
      {
      }
      std::uint32_t Next()
      {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
      }
      /// 0..1
      double Unit() { return (Next() & 0xFFFFFF) / static_cast<double>(0x1000000); }
      /// A value around 1 that is sometimes noticeably larger, like real frame work.
      double Jitter(double amount = 0.12)
      {
        const double u = Unit();
        return 1.0 + (u - 0.5) * amount + (u > 0.97 ? amount * 2.5 : 0.0);
      }
    };

    struct Strings
    {
      std::vector<pprf::StringEntry> entries;
      std::unordered_map<std::string, std::uint32_t> lookup;

      std::uint32_t Id(const std::string& text)
      {
        const auto it = lookup.find(text);
        if (it != lookup.end())
          return it->second;
        const std::uint32_t id = static_cast<std::uint32_t>(entries.size()) + 1;
        entries.push_back({id, text});
        lookup.emplace(text, id);
        return id;
      }
    };

    std::uint32_t Us(double ms)
    {
      return ms <= 0 ? 0 : static_cast<std::uint32_t>(ms * 1000.0 + 0.5);
    }

    /// Appends scopes in call order and keeps the write position, so nested calls read like the code they stand for.
    struct ScopeWriter
    {
      pprf::ScopesPacket& packet;
      Strings& strings;
      double cursorMs = 0;
      std::uint8_t depth = 0;

      /// A leaf scope of 'ms' at the cursor.
      void Leaf(const char* name, double ms, std::uint8_t flags = 0)
      {
        packet.scopes.push_back({strings.Id(name), Us(cursorMs), Us(ms), depth, flags, 0});
        cursorMs += ms;
      }
      std::size_t Begin(const char* name, std::uint8_t flags = 0)
      {
        packet.scopes.push_back({strings.Id(name), Us(cursorMs), 0, depth, flags, 0});
        ++depth;
        return packet.scopes.size() - 1;
      }
      /// Ends a scope after 'overheadMs' of its own time.
      void End(std::size_t index, double overheadMs = 0.02)
      {
        cursorMs += overheadMs;
        --depth;
        packet.scopes[index].durationUs = Us(cursorMs) - packet.scopes[index].beginDeltaUs;
      }
    };
  } // namespace

  std::unique_ptr<Session> Session::Demo(std::uint32_t seed, double slowdown)
  {
    auto session = std::make_unique<Session>();
    pprf::Capture& cap = session->cap;
    Rng rng(seed);
    Strings strings;

    pprf::Hello hello;
    hello.processId = 4242;
    hello.appName = "Sample Game";
    hello.platform = "Windows x64";
    hello.qpcFrequency = 10'000'000;
    hello.frameBudgetMs = kBudgetMs;
    hello.detail = pprf::Detail::Full;
    cap.OnHello(hello);

    enum : std::uint64_t { MainThread = 1, RenderThread, Worker1, Worker2, Worker3, LoadingThread };
    const pprf::ThreadEntry threads[] = {
      {MainThread, strings.Id("Main"), pprf::ThreadKind::Main, true},
      {RenderThread, strings.Id("Render"), pprf::ThreadKind::Other, true},
      {Worker1, strings.Id("Worker 1"), pprf::ThreadKind::Worker, true},
      {Worker2, strings.Id("Worker 2"), pprf::ThreadKind::Worker, true},
      {Worker3, strings.Id("Worker 3"), pprf::ThreadKind::Worker, true},
      {LoadingThread, strings.Id("Loading"), pprf::ThreadKind::Loading, true},
    };
    cap.OnThreads(threads);

    // --- modules, symbols and stacks for the sampling views ---
    const pprf::Module modules[] = {
      {strings.Id("SampleGame.exe"), 0x140000000ull, 0x1800000, {0x1111, 0x2222}, 1, strings.Id("SampleGame.pdb")},
      {strings.Id("Physics.dll"), 0x180000000ull, 0x600000, {0x3333, 0x4444}, 1, strings.Id("Physics.pdb")},
      {strings.Id("Audio.dll"), 0x190000000ull, 0x200000, {}, 0, 0},
    };
    cap.OnModules(modules);

    struct Function
    {
      const char* name;
      const char* file;
      std::uint32_t line;
      std::uint64_t address;
    };
    const Function functions[] = {
      {"main", "Main.cpp", 41, 0x140001000ull},
      {"Game::RunFrame", "Game.cpp", 118, 0x140002000ull},
      {"Game::Update", "Game.cpp", 164, 0x140002400ull},
      {"Physics::Step", "PhysicsWorld.cpp", 77, 0x180001000ull},
      {"Physics::SolveContacts", "ContactSolver.cpp", 212, 0x180003000ull},
      {"Physics::SolveIsland", "ContactSolver.cpp", 301, 0x180003400ull},
      {"Math::Dot4", "Simd.h", 58, 0x140090000ull},
      {"Scripts::Tick", "ScriptHost.cpp", 93, 0x140040000ull},
      {"Scripts::CallFunction", "ScriptHost.cpp", 240, 0x140040800ull},
      {"Render::Cull", "Culling.cpp", 66, 0x140060000ull},
      {"Render::TestSphere", "Culling.cpp", 131, 0x140060400ull},
      {"Render::BuildDrawLists", "DrawLists.cpp", 49, 0x140061000ull},
      {"Animation::Blend", "Blend.cpp", 87, 0x140070000ull},
      {"Containers::HashFind", "HashTable.h", 144, 0x140091000ull},
    };
    std::vector<pprf::Symbol> symbols;
    for (const Function& f : functions)
      symbols.push_back({f.address, strings.Id(f.name), strings.Id(f.file), f.line});
    symbols.push_back({0x190000800ull, 0, 0, 0}); // a frame in a module without symbols
    cap.OnSymbols(symbols);

    // leaf first, as a stack walk gives them
    const std::vector<std::vector<int>> stackFunctions = {
      {6, 5, 4, 3, 2, 1, 0}, {5, 4, 3, 2, 1, 0}, {4, 3, 2, 1, 0}, {8, 7, 2, 1, 0}, {13, 8, 7, 2, 1, 0}, {10, 9, 1, 0}, {9, 1, 0}, {11, 1, 0}, {12, 2, 1, 0}, {13, 11, 1, 0},
    };
    const double stackWeights[] = {0.2, 0.12, 0.06, 0.14, 0.08, 0.12, 0.05, 0.1, 0.08, 0.05};
    std::vector<pprf::StackEntry> stacks;
    for (std::size_t i = 0; i < stackFunctions.size(); ++i)
    {
      pprf::StackEntry entry;
      entry.id = static_cast<std::uint32_t>(i) + 1;
      for (const int f : stackFunctions[i])
        entry.addresses.push_back(functions[f].address);
      stacks.push_back(entry);
    }
    stacks.push_back({static_cast<std::uint32_t>(stackFunctions.size()) + 1, {0x190000800ull, functions[1].address, functions[0].address}});
    cap.OnStacks(stacks);

    const pprf::Object objects[] = {
      {1, strings.Id("Crate stack"), {}},
      {2, strings.Id("Rope bridge"), {}},
      {3, strings.Id("Player ragdoll"), {}},
      {4, strings.Id("Debris field"), {}},
    };
    cap.OnObjects(objects);

    const std::uint32_t counterDraws = strings.Id("Draw calls");
    const std::uint32_t counterVisible = strings.Id("Visible objects");
    const std::uint32_t counterTriangles = strings.Id("Triangles (thousands)");
    const std::uint32_t counterJobs = strings.Id("Jobs queued");
    const std::uint32_t counterHeap = strings.Id("Heap (MB)");
    const std::uint32_t counterParticles = strings.Id("Particles alive");
    const std::uint32_t counterLights = strings.Id("Shadow-casting lights");
    const std::uint32_t counterBodies = strings.Id("Physics.ActiveBodies");
    const std::uint32_t counterContacts = strings.Id("Physics.Contacts");
    const std::uint32_t counterVoices = strings.Id("Audio.Voices");
    const std::uint32_t counterStreaming = strings.Id("Streaming in flight (MB)");
    const std::uint32_t counterScripts = strings.Id("Script objects");
    const std::uint32_t counterPaths = strings.Id("AI.PathRequests");
    const std::uint32_t counterUploads = strings.Id("GPU uploads (KB)");
    const std::uint32_t counterNetwork = strings.Id("Network packets out");
    const std::uint32_t counterTasks = strings.Id("Tasks started");

    std::uint64_t timeUs = 2'000'000;
    double heapMb = 412.0;
    std::uint32_t generation = 0;

    for (std::uint32_t i = 0; i < kFrames; ++i)
    {
      const double phase = i / static_cast<double>(kFrames);
      const double load = 1.0 + 0.12 * std::sin(phase * 19.0) + 0.06 * std::sin(phase * 71.0);
      const bool busyStretch = i >= 520 && i < 610; // a stretch where scripts run long and frames go over budget
      const bool physicsSpike = i == 173 || i == 388 || i == 741;
      const bool loadStall = i == 262 || i == 640;
      const bool gcPause = i == 455 || i == 803;

      // --- main thread ---
      pprf::ScopesPacket main;
      main.frameIndex = i;
      main.threadId = MainThread;
      ScopeWriter w{main, strings};

      const std::size_t frame = w.Begin("Frame");
      w.Leaf("Input.Poll", 0.14 * rng.Jitter());

      const std::size_t update = w.Begin("Update");
      {
        const std::size_t physics = w.Begin("Physics.Step");
        w.Leaf("Physics.Broadphase", 0.7 * load * rng.Jitter());
        const std::size_t solve = w.Begin("Physics.Solve");
        const int islands = 3 + static_cast<int>(rng.Next() % 3);
        for (int k = 0; k < islands; ++k)
        {
          main.scopes.push_back({strings.Id("Physics.SolveIsland"), Us(w.cursorMs), 0, w.depth, pprf::ScopeFlags::Deep, 1 + rng.Next() % 4});
          const double ms = (0.32 * load * slowdown * rng.Jitter(0.3)) + (physicsSpike && k == 0 ? 27.0 : 0.0);
          main.scopes.back().durationUs = Us(ms);
          w.cursorMs += ms;
        }
        w.End(solve, 0.05);
        w.Leaf("Physics.Sync", 0.2 * rng.Jitter());
        w.End(physics);

        const std::size_t animation = w.Begin("Animation.Update");
        w.Leaf("Animation.Sample", 0.45 * load * rng.Jitter());
        w.Leaf("Animation.Blend", 0.6 * load * rng.Jitter());
        w.End(animation);

        w.Leaf("AI.Think", 0.9 * load * rng.Jitter(0.25));

        const std::size_t scripts = w.Begin("Scripts.Tick");
        const int calls = 4 + static_cast<int>(rng.Next() % 4);
        for (int k = 0; k < calls; ++k)
          w.Leaf("Script.Call", (0.22 * slowdown + (busyStretch ? 0.95 : 0.0)) * rng.Jitter(0.4));
        if (gcPause)
          w.Leaf("Script.CollectGarbage", 26.5);
        w.End(scripts, 0.06);
      }
      w.End(update);

      if (loadStall)
        w.Leaf("Asset.Finalize", 24.0 * rng.Jitter(0.1));

      const std::size_t prepare = w.Begin("Render.Prepare");
      w.Leaf("Render.Cull", 1.1 * load * rng.Jitter());
      w.Leaf("Render.BuildDrawLists", 1.3 * load * rng.Jitter());
      w.Leaf("Render.Sort", 0.4 * (2.0 - slowdown) * rng.Jitter());
      w.End(prepare);

      w.Leaf("Audio.Mix", 0.5 * rng.Jitter());
      w.Leaf("UI.Layout", 0.6 * rng.Jitter(0.2));
      w.Leaf("Present", 0.3 * rng.Jitter());
      w.End(frame);

      const double cpuMs = w.cursorMs;
      const double waitMs = cpuMs < kBudgetMs ? kBudgetMs - cpuMs : 0.0;
      const double spanMs = cpuMs + waitMs;

      // --- render thread ---
      pprf::ScopesPacket render;
      render.frameIndex = i;
      render.threadId = RenderThread;
      ScopeWriter rw{render, strings};
      rw.cursorMs = 0.6;
      const std::size_t execute = rw.Begin("Render.Execute");
      rw.Leaf("Pass.Shadows", 1.2 * load * rng.Jitter());
      rw.Leaf("Pass.GBuffer", 1.6 * load * rng.Jitter());
      rw.Leaf("Pass.Lighting", 1.0 * rng.Jitter());
      rw.Leaf("Pass.PostFX", 0.7 * rng.Jitter());
      rw.End(execute);
      rw.Leaf("Render.SwapBuffers", 0.3 * rng.Jitter());

      // --- workers ---
      std::vector<pprf::ScopesPacket> workers;
      const char* const jobNames[] = {"Job.Culling", "Job.Animation", "Job.Particles", "Job.Pathfinding"};
      for (std::uint64_t t = Worker1; t <= Worker3; ++t)
      {
        pprf::ScopesPacket p;
        p.frameIndex = i;
        p.threadId = t;
        ScopeWriter ww{p, strings};
        ww.cursorMs = 1.0 + rng.Unit() * 1.5;
        const int jobs = 2 + static_cast<int>(rng.Next() % 3);
        for (int k = 0; k < jobs && ww.cursorMs < cpuMs - 1.0; ++k)
        {
          ww.Leaf(jobNames[rng.Next() % 4], (0.5 + rng.Unit() * 1.2) * load);
          ww.cursorMs += 0.2 + rng.Unit() * 0.9;
        }
        workers.push_back(std::move(p));
      }

      // --- loading thread: one long load that straddles many frames ---
      pprf::ScopesPacket loading;
      loading.frameIndex = i;
      loading.threadId = LoadingThread;
      const bool loadingNow = (i >= 240 && i <= 262) || (i >= 618 && i <= 640);
      if (loadingNow)
      {
        const bool first = i == 240 || i == 618;
        const std::uint8_t straddle = first ? pprf::ScopeFlags::None : pprf::ScopeFlags::Straddle;
        loading.scopes.push_back({strings.Id("Asset.LoadLevelChunk"), Us(first ? 2.0 : 0.0), Us(spanMs - (first ? 2.0 : 0.0)), 0, straddle, 0});
        loading.scopes.push_back({strings.Id("Asset.Decompress"), Us(first ? 2.2 : 0.0), Us(spanMs * 0.6), 1, straddle, 0});
      }

      // --- GPU ---
      pprf::GpuPacket gpu;
      gpu.frameIndex = i;
      struct Pass
      {
        const char* name;
        double ms;
        std::uint32_t draws;
        pprf::GpuQueue queue;
      };
      const Pass passes[] = {
        {"Shadow Maps", 1.4, 340, pprf::GpuQueue::Graphics},
        {"Depth Prepass", 0.6, 510, pprf::GpuQueue::Graphics},
        {"Light Culling", 0.5, 0, pprf::GpuQueue::Compute},
        {"GBuffer", 2.2, 620, pprf::GpuQueue::Graphics},
        {"Lighting", 2.6 * (busyStretch ? 1.25 : 1.0), 4, pprf::GpuQueue::Graphics},
        {"Transparents", 0.9, 85, pprf::GpuQueue::Graphics},
        {"Post FX", 1.3, 9, pprf::GpuQueue::Graphics},
        {"UI", 0.3, 46, pprf::GpuQueue::Graphics},
      };
      double gpuCursor = 1.5;
      double computeCursor = 2.4;
      double gpuMs = 0;
      std::uint32_t drawCalls = 0;
      for (const Pass& pass : passes)
      {
        pprf::GpuPass g;
        g.nameId = strings.Id(pass.name);
        g.queue = pass.queue;
        const double ms = pass.ms * load * rng.Jitter(0.1);
        double& cursor = pass.queue == pprf::GpuQueue::Compute ? computeCursor : gpuCursor;
        g.beginDeltaUs = Us(cursor);
        g.durationUs = Us(ms);
        g.cpuRecordUs = Us(ms * 0.18);
        g.draws = static_cast<std::uint32_t>(pass.draws * load);
        g.dispatches = pass.queue == pprf::GpuQueue::Compute ? 6 : 0;
        g.barriers = 2 + rng.Next() % 5;
        cursor += ms + 0.03;
        gpuMs += ms;
        drawCalls += g.draws;
        gpu.passes.push_back(g);
      }

      // --- frame ---
      pprf::Frame f;
      f.frameIndex = i;
      f.beginUs = timeUs;
      f.cpuUs = Us(cpuMs);
      f.gpuUs = Us(gpuMs);
      f.waitUs = Us(waitMs);
      const bool hitch = cpuMs > kBudgetMs * 2.0;
      f.flags = static_cast<std::uint16_t>((hitch ? pprf::FrameFlags::Hitch : 0) | (loadingNow ? pprf::FrameFlags::Straddle : 0));

      cap.OnFrame(f);
      cap.OnScopes(main);
      cap.OnScopes(render);
      for (const pprf::ScopesPacket& p : workers)
        cap.OnScopes(p);
      if (loadingNow)
        cap.OnScopes(loading);
      cap.OnGpu(gpu);

      // --- counters ---
      heapMb += busyStretch ? 0.35 : 0.02;
      if (gcPause)
        heapMb -= 28.0;
      pprf::CountersPacket counters;
      counters.frameIndex = i;
      counters.values = {
        {counterDraws, static_cast<double>(drawCalls)},
        {counterVisible, std::floor(1850 * load + rng.Unit() * 40)},
        {counterTriangles, std::floor(2400 * load)},
        {counterJobs, std::floor(12 + rng.Unit() * 20 + (busyStretch ? 30 : 0))},
        {counterHeap, heapMb},
        {counterParticles, std::floor(3200 * load + 900 * std::sin(i * 0.031) + rng.Unit() * 120)},
        {counterLights, std::floor(4 + 3 * load + (i % 200 < 60 ? 2 : 0))},
        {counterBodies, std::floor(380 + 140 * std::sin(i * 0.012) + (busyStretch ? 220 : 0))},
        {counterContacts, std::floor(900 * load + rng.Unit() * 300 + (busyStretch ? 1400 : 0))},
        {counterVoices, std::floor(18 + 10 * std::sin(i * 0.05) + rng.Unit() * 4)},
        {counterStreaming, std::max(0.0, 24.0 * std::sin(i * 0.008) + rng.Unit() * 6.0)},
        {counterScripts, std::floor(5200 + i * 1.5 - (gcPause ? 800 : 0))},
        {counterPaths, std::floor(rng.Unit() * 6 + (i % 90 < 10 ? 14 : 0))},
        {counterUploads, std::floor(rng.Unit() * 400 + (i % 120 < 6 ? 6000 : 0))},
        {counterNetwork, std::floor(30 + rng.Unit() * 12)},
      };
      // some applications only report a counter on frames where it has something to say
      if (i % 7 < 3 || busyStretch)
        counters.values.push_back({counterTasks, std::floor(rng.Unit() * 12 + (busyStretch ? 10 : 0))});
      cap.OnCounters(counters);

      // --- samples: where the main thread was, a few times per frame ---
      if (i % 2 == 0)
      {
        pprf::SamplesPacket samples;
        samples.frameIndex = i;
        samples.threadId = MainThread;
        for (int k = 0; k < 6; ++k)
        {
          double pick = rng.Unit();
          std::uint32_t stack = 1;
          for (std::size_t sIdx = 0; sIdx < stackFunctions.size(); ++sIdx)
          {
            if (pick < stackWeights[sIdx])
            {
              stack = static_cast<std::uint32_t>(sIdx) + 1;
              break;
            }
            pick -= stackWeights[sIdx];
          }
          if (k == 5 && i % 14 == 0)
            stack = static_cast<std::uint32_t>(stackFunctions.size()) + 1;
          samples.samples.push_back({Us(cpuMs * (k + 0.5) / 6.0), strings.Id(stack <= 3 ? "Physics.Solve" : stack <= 5 ? "Scripts.Tick" : "Render.Prepare"), stack});
        }
        cap.OnSamples(samples);
      }

      // --- markers and hitches ---
      const auto marker = [&](pprf::MarkerCategory category, const char* text)
      {
        cap.OnMarker({i, timeUs, category, strings.Id(text)});
      };
      if (i == 0)
        marker(pprf::MarkerCategory::Scene, "Level loaded: Harbour");
      if (i == 150)
        marker(pprf::MarkerCategory::Play, "Wave 1 started");
      if (i == 240 || i == 618)
        marker(pprf::MarkerCategory::Stream, "Streaming in a level chunk");
      if (i == 420)
        marker(pprf::MarkerCategory::HotReload, "Shader reloaded: Water");
      if (i == 520)
        marker(pprf::MarkerCategory::Play, "Wave 2 started");
      if (gcPause)
        marker(pprf::MarkerCategory::GC, "Script garbage collection");
      if (i == 700)
        marker(pprf::MarkerCategory::User, "Stutter felt here");

      if (hitch)
      {
        pprf::Hitch h;
        h.frameIndex = i;
        h.frameMs = static_cast<float>(cpuMs);
        if (physicsSpike)
        {
          h.culprits[0] = {strings.Id("Physics.SolveIsland"), 28.3f, 1.3f};
          h.culprits[1] = {strings.Id("Physics.Broadphase"), 0.9f, 0.7f};
        }
        else if (loadStall)
        {
          h.culprits[0] = {strings.Id("Asset.Finalize"), 24.0f, 0.0f};
          h.culprits[1] = {strings.Id("Render.BuildDrawLists"), 1.6f, 1.3f};
        }
        else
        {
          h.culprits[0] = {strings.Id("Script.CollectGarbage"), 26.5f, 0.0f};
          h.culprits[1] = {strings.Id("Script.Call"), 1.9f, 1.4f};
        }
        h.stallStackId = physicsSpike ? 1 : 4;
        cap.OnHitch(h);
      }

      // --- memory ---
      if (i % 15 == 0)
      {
        pprf::MemoryPacket memory;
        memory.timeUs = timeUs;
        memory.frameIndex = i;
        memory.generation = ++generation;
        const std::uint64_t mb = 1024ull * 1024ull;
        const auto allocator = [&](const char* name, const char* parent, double megabytes, std::uint32_t id, std::uint32_t parentId)
        {
          pprf::AllocatorSample a;
          a.nameId = strings.Id(name);
          a.parentNameId = parent != nullptr ? strings.Id(parent) : 0;
          a.liveBytes = static_cast<std::uint64_t>(megabytes * static_cast<double>(mb));
          a.peakBytes = static_cast<std::uint64_t>(megabytes * 1.15 * static_cast<double>(mb));
          a.liveAllocations = static_cast<std::uint64_t>(megabytes * 310);
          a.allocs = a.liveAllocations * 9 + i * 40ull;
          a.frees = a.allocs - a.liveAllocations;
          a.allocatorId = id;
          a.parentAllocatorId = parentId;
          memory.allocators.push_back(a);
        };
        const double scripts = heapMb - 412.0 + 38.0;
        allocator("Heap", nullptr, heapMb, 1, 0);
        allocator("Rendering", "Heap", 142.0 + 6.0 * std::sin(phase * 9.0), 2, 1);
        allocator("Meshes", "Rendering", 88.0, 3, 2);
        allocator("Draw lists", "Rendering", 31.0 + 6.0 * std::sin(phase * 9.0), 4, 2);
        allocator("Physics", "Heap", 64.0, 5, 1);
        allocator("Audio", "Heap", 48.0, 6, 1);
        allocator("Scripts", "Heap", scripts, 7, 1);
        allocator("Assets", "Heap", 120.0 + (i > 262 ? 22.0 : 0.0) + (i > 640 ? 18.0 : 0.0), 8, 1);
        memory.gpu = {
          {strings.Id("Textures"), static_cast<std::uint64_t>((1180.0 + (i > 262 ? 140.0 : 0.0)) * static_cast<double>(mb))},
          {strings.Id("Render targets"), 420 * mb},
          {strings.Id("Buffers"), static_cast<std::uint64_t>((260.0 + 12.0 * std::sin(phase * 5.0)) * static_cast<double>(mb))},
          {strings.Id("Shaders"), 64 * mb},
        };
        cap.OnMemory(memory);
      }

      timeUs += Us(spanMs);
    }

    // --- one leak hunt: four play/stop cycles ---
    pprf::LeakReport report;
    report.sessionId = 1;
    report.firstGeneration = 12;
    report.lastGeneration = 48;
    report.cycles = 4;
    const auto leak = [&](pprf::LeakKind kind, const char* name, const char* allocator, std::uint32_t stack, std::vector<std::uint32_t> counts, std::uint64_t bytesEach, pprf::LeakVerdict verdict)
    {
      pprf::LeakRow row;
      row.kind = kind;
      row.nameId = strings.Id(name);
      row.allocatorNameId = strings.Id(allocator);
      row.stackId = stack;
      for (const std::uint32_t c : counts)
        row.bytes.push_back(c * bytesEach);
      row.counts = std::move(counts);
      row.verdict = verdict;
      report.rows.push_back(row);
    };
    leak(pprf::LeakKind::Heap, "Particle emitter state", "Rendering", 8, {120, 240, 360, 480}, 1536, pprf::LeakVerdict::Leak);
    leak(pprf::LeakKind::Managed, "Script closure", "Scripts", 4, {64, 131, 190, 262}, 208, pprf::LeakVerdict::Leak);
    leak(pprf::LeakKind::GpuObject, "Trail vertex buffer", "Buffers", 6, {2, 4, 6, 8}, 262144, pprf::LeakVerdict::Leak);
    leak(pprf::LeakKind::Resource, "Decoded audio clip", "Audio", 9, {18, 31, 33, 33}, 96000, pprf::LeakVerdict::Cache);
    leak(pprf::LeakKind::Heap, "Path cache node", "Heap", 5, {900, 1400, 1410, 1412}, 96, pprf::LeakVerdict::Cache);
    leak(pprf::LeakKind::Heap, "Type registry table", "Heap", 1, {410, 410, 410, 410}, 320, pprf::LeakVerdict::Init);
    leak(pprf::LeakKind::WorldObject, "Debris piece", "Physics", 2, {14, 0, 22, 3}, 4096, pprf::LeakVerdict::Transient);
    leak(pprf::LeakKind::Heap, "Log line buffer", "Heap", 7, {6, 6, 7, 6}, 512, pprf::LeakVerdict::Suppressed);
    cap.OnLeakReport(report);

    cap.OnStrings(strings.entries);
    cap.OnGoodbye();

    session->title = "Demo capture";
    session->follow = false;
    session->detail = pprf::Detail::Full;
    session->m_keptBytes = 0;
    if (session->FrameCount() > 0)
      session->SelectSlowest();
    return session;
  }
} // namespace ppv
