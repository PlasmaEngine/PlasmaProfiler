#include <Viewer/ViewerApp.h>
#include <UiPlatformWin32/UiPlatformShell.h>
#include <sampling/Sampling.h>
#include <sampling/Recorder.h>
#include <algorithm>
#include <cmath>
#include <format>
#include <future>

namespace ppv
{
  using namespace sampling;
  using sampling::Unknown;
  namespace
  {
    bool Inside(const plUiRect& r, const plUiVec2& v)
    {
      return v.x >= r.x && v.x < r.x + r.width && v.y >= r.y && v.y < r.y + r.height;
    }

    struct Row
    {
      Id node, depth;
      double start;
    };

    // Time order belongs to the ribbon. Flame geometry is inclusive sample mass.
    void Flatten(const Tree& tree, Id parent, Id depth, double x, std::vector<Row>& rows)
    {
      for (Id id : tree.nodes[parent].children)
      {
        rows.push_back({id, depth, x});
        Flatten(tree, id, depth + 1, x, rows);
        x += tree.nodes[id].inclusive;
      }
    }

    void Scroll(int& first, int size, int visible, const plUiRect& r, const plUiInputState& input)
    {
      if (Inside(r, input.m_vMousePos) && input.m_vWheel.y != 0)
        first += input.m_vWheel.y > 0 ? -3 : 3;
      first = std::clamp(first, 0, std::max(0, size - visible));
    }
  }

  struct ViewerApp::NativeSamples
  {
    Trace trace;
    bool recorder = false, recorded = false;
    std::shared_ptr<Control> control;
    std::vector<Target> candidates;
    Target target;
    std::string blocked;
    ~NativeSamples() { if (control) control->cancel = true; }
    std::future<Trace> pending;
    Id process = Unknown, selected = 0, mode = 0, fileIndex = 0;
    Tick begin = 0, end = 0, anchor = 0;
    int listScroll = 0, codeScroll = 0, processScroll = 0;
    bool center = true;
    std::string notice;
    Tree tree;
    std::vector<Row> rows;
    std::array<Id, 160> bins{};
    std::vector<Id> path;
    bool leafOnly = false;
    std::vector<Id> parents;

    void Select(Id node)
    {
      selected = node;
      leafOnly = tree.nodes[node].leafOnly;
      center = true;
      fileIndex = 0;
      path.clear();
      for (; node; node = parents[node]) path.push_back(tree.nodes[node].point);
      std::reverse(path.begin(), path.end());
      notice.clear();
    }

    void Range(Tick left, Tick right)
    {
      auto& p = trace.processes[process];
      begin = left;
      end = right;
      tree = Query(p, begin, end);
      rows.clear();
      Flatten(tree, 0, 0, 0, rows);
      parents.resize(tree.nodes.size());
      for (Id i = 0; i < tree.nodes.size(); ++i)
        for (Id child : tree.nodes[i].children) parents[child] = i;

      selected = 0;
      for (Id old : path)
      {
        auto& children = tree.nodes[selected].children;
        const auto& a = p.points[old];
        auto match = std::find_if(children.begin(), children.end(), [&](Id id) {
          const auto& b = p.points[tree.nodes[id].point];
          return tree.nodes[id].leafOnly == leafOnly && a.image == b.image &&
            (a.function.empty() ? a.rva == b.rva : !b.function.empty() && a.entry == b.entry);
        });
        if (match == children.end()) { selected = 0; break; }
        selected = *match;
      }
      // Keep the same lines under the cursor while scrubbing across phases.
      // A new function or file explicitly requests centering.
      fileIndex = 0;
      notice.clear();
    }

    void Choose(Id index)
    {
      process = index;
      path.clear();
      bins.fill(0);
      listScroll = 0;
      const auto& p = trace.processes[index];
      for (const auto& hit : p.hits)
        ++bins[std::min(bins.size() - 1, size_t(double(hit.time - trace.begin) / (trace.end - trace.begin) * bins.size()))];
      Range(trace.begin, trace.end);
      if (!rows.empty())
      {
        Id initial = rows[trace.demo ? 1 : 0].node;
        if (recorded)
        {
          Id best = 0;
          for (const auto& row : rows)
          {
            const auto& item = tree.nodes[row.node];
            if (p.points[item.point].image != Unknown && (!best || item.self > tree.nodes[best].self))
              best = row.node;
          }
          if (best) initial = best;
        }
        Select(initial);
      }
    }
  };

  void ViewerApp::OpenNative(const std::string& path)
  {
    m_Native = std::make_shared<NativeSamples>();
    auto& n = *m_Native;
    if (path.empty())
    {
      n.trace = Demo();
      n.Choose(0);
    }
    else
    {
      n.pending = std::async(std::launch::async, [path] {
        return Import(std::filesystem::path(std::u8string(path.begin(), path.end())));
      });
    }
  }

  void ViewerApp::OpenRecorder()
  {
    if (m_Session) return;
    m_Native = std::make_shared<NativeSamples>();
    auto& n = *m_Native;
    n.recorder = true;
    n.blocked = Availability();
    if (!m_bHeadless) n.candidates = Candidates();
    else n.notice = "Process list hidden in headless snapshots. Recording disabled.";
    m_Ui.RequestRedraw();
  }

  bool ViewerApp::RecordingCpu() const
  {
    return m_Native && m_Native->recorder && m_Native->pending.valid();
  }

  void ViewerApp::DrawRecorder(const plUiRect& client)
  {
    auto& n = *m_Native;
    const auto& T = m_Theme;
    auto& b = m_Ui.GetBuilder();
    const float w = client.width - 40;
    b.AddRect(client, T.m_Field);
    b.AddRect({0,0,client.width,48}, T.m_Surface);
    Text({20,0,w-150,48}, "Samples   /   Local CPU recording", 16, T.m_Accent, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    float right = client.width - 16;
    if (n.pending.valid())
    {
      auto& c = *n.control;
      m_Ui.RequestRedraw(0.1f);
      if (n.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
      {
        try { n.trace = n.pending.get(); }
        catch (...) { n.trace.error = "Recorder failed. Check Windows tracing resources."; }
        if (c.cancel && n.trace.error.empty()) n.trace = {.error = "Recording discarded."};
        if (!n.trace.error.empty())
        {
          n.notice = n.trace.error;
          n.target = {};
          n.blocked = Availability();
          return;
        }
        n.recorder = false;
        n.recorded = true;
        n.Choose(0);
        return;
      }
      const auto phase = c.phase.load();
      const auto elapsed = c.elapsedMs.load();
      const char* state = c.cancel ? "Cancelling and discarding" : phase == Phase::Processing ? "Processing target stacks" :
        c.stop ? "Stopping" : phase == Phase::Starting ? "Starting ETW" : "Recording CPU samples";
      Text({20,78,w,36}, state, 22, T.m_Text);
      Text({20,120,w,28}, std::format("{}    PID {}    /    {:.1f} of {} seconds", n.target.name, n.target.pid, elapsed / 1000., MaxSeconds), 15, T.m_Text);
      b.AddRect({20,162,w,5}, T.m_Line);
      b.AddRect({20,162,w * std::min(1.f, float(elapsed) / (1000 * MaxSeconds)),5}, T.m_Accent);
      Text({20,184,w,30}, "System-wide ETW in memory. Only verified target samples will open. Exiting the target discards the run.", 13, T.m_Warning);
      float x = 20;
      if (ToolButton(x,235,"Stop and open samples",plUiButtonStyle::Primary, c.stop || c.cancel || phase != Phase::Recording)) c.stop = true;
      if (ToolButton(x,235,"Cancel and discard",plUiButtonStyle::Secondary,c.cancel)) c.cancel = true;
      return;
    }
    if (ToolButtonRight(right,10,"Close")) { m_Native.reset(); m_Ui.RequestRedraw(); return; }
    if (ToolButtonRight(right,10,"Refresh")) { OpenRecorder(); return; }
    Text({20,56,w,26}, "Windows x64   /   Local process   /   No SDK connection required", 15,T.m_Text);
    Text({20,84,w,24}, n.blocked.empty() ? "Profiling privilege assigned. Windows checks ETW session access on Start. No elevation." : n.blocked,
         13,n.blocked.empty() ? T.m_TextDim : T.m_Warning);
    Text({20,110,w,24}, "Microsoft Learn: learn.microsoft.com/windows/win32/etw/configuring-and-starting-a-systemtraceprovider-session", 12,T.m_TextDim);
    Text({20,140,w,24}, "Start enables system-wide CPU sampling and stack collection in memory for up to 15 seconds.", 14,T.m_Warning);
    Text({20,165,w,24}, "Uses the assigned profiling privilege and reads the selected EXE's loaded debug headers. No ETL or upload.", 13,T.m_Text);
    Text({20,190,w,24}, "Only stack-confirmed target samples are kept. Other samples are discarded. CPU shares are estimates.", 13,T.m_Text);
    const bool selected = n.target.created != 0;
    float x = 20;
    if (ToolButton(x,228,"Start CPU sampling",plUiButtonStyle::Primary,m_bHeadless || !selected || !n.blocked.empty()))
    {
      try
      {
        n.control = std::make_shared<Control>();
        n.pending = std::async(std::launch::async, [t=n.target,c=n.control]{ return Record(t,*c); });
      }
      catch (...) { n.notice = "Unable to start recorder worker."; }
      m_Ui.RequestRedraw();
      return;
    }
    Text({x+6,228,client.width-x-24,28}, selected ?
      std::format("{}    PID {}    /    Started {:%F %T} UTC", n.target.name,n.target.pid,
        std::chrono::sys_seconds{std::chrono::seconds{static_cast<long long>(n.target.created / 10000000) - 11644473600LL}}) :
      "Select an authorized running Editor, Player or game below.", 13,T.m_Text);
    Text({20,264,w,26}, n.notice.empty() ? (n.candidates.empty() ? "No local processes found. Refresh to retry." :
      "PROCESS                                            PID       /       Scroll to browse. Selecting checks access and start time.") : n.notice,
      13,n.notice.empty() ? T.m_TextDim : T.m_Warning);
    const plUiRect list(20,296,w,std::max(0.f,client.height-310));
    const int visible = int(list.height / 30);
    Scroll(n.processScroll,int(n.candidates.size()),visible,list,m_Ui.GetInput());
    for (int i=0; i<visible && n.processScroll+i<int(n.candidates.size()); ++i)
    {
      auto t = n.candidates[n.processScroll+i];
      plUiRect row(list.x,list.y+30*i,w,29);
      bool hover = false;
      if (m_Ui.ButtonBehavior(m_Ui.GetId(0xCF000000ull+t.pid),row,&hover))
      {
        const bool ok = Identify(t);
        n.target = ok ? t : Target{};
        n.notice = ok ? "" : "Cannot attach. Check native x64, access and process lifetime, then refresh.";
        m_Ui.RequestRedraw();
      }
      const bool chosen = t.pid == n.target.pid;
      b.AddRect(row,hover || chosen ? T.m_Line : T.m_Surface);
      Text({28,row.y,250,29},t.name,13,chosen ? T.m_Accent : T.m_Text);
      Text({285,row.y,w-275,29},std::format("{}   {}",t.pid,chosen ? "Selected" : ""),13,T.m_TextDim);
    }
  }

  bool ViewerApp::NativeOpened() const
  {
    return m_Native && !m_Native->pending.valid() && m_Native->trace.error.empty();
  }

  void ViewerApp::DrawNative(const plUiRect& client)
  {
    auto& n = *m_Native;
    if (n.recorder) { DrawRecorder(client); return; }
    auto& trace = n.trace;
    const auto& T = m_Theme;
    auto& b = m_Ui.GetBuilder();
    const auto& input = m_Ui.GetInput();
    const float width = client.width, height = client.height;
    b.AddRect(client, T.m_Field);
    b.AddRect({0, 0, width, 46}, T.m_Surface);
    Text({16, 0, 224, 46}, "Plasma Profiler   /   Samples", 15, T.m_Accent, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    Text({240, 0, width - 350, 46}, n.recorded ? std::format("Local CPU   /   {}   PID {}   /   Verified stacks only",n.target.name,n.target.pid) :
      trace.demo ? "Synthetic CPU sample demo" : "Offline Windows ETL   /   Local files only", 13, T.m_TextDim);
    if (n.pending.valid())
    {
      if (!m_bHeadless && n.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
      {
        EmptyState(client, "Reading local CPU samples", "Indexing process lifetimes, sampled instructions and call stacks.");
        m_Ui.RequestRedraw(0.1f);
        return;
      }
      try { trace = n.pending.get(); }
      catch (...) { trace.error = "Unable to index this trace. Try a shorter, valid x64 ETL."; }
    }
    float right = width - 12;
    if (ToolButtonRight(right, 9, "Close"))
    {
      m_Native.reset();
      m_Ui.RequestRedraw();
      return;
    }
    if (!trace.error.empty())
    {
      EmptyState(client, "Cannot import CPU samples", trace.error);
      return;
    }
    auto time = [&](Tick tick) { return 1000.0 * (tick - trace.begin) / trace.frequency; };
    const float bottom = height - 30;
    b.AddRect({0, bottom, width, 30}, T.m_Surface);
    const bool doubtful = trace.lost || trace.malformed;
    const std::string diagnostics = std::format("User CPU samples only    /    {} lost events or buffers    /    {} skipped hits    /    {} malformed    /    {} unsupported records",
      trace.lost, trace.skipped, trace.malformed, trace.unsupported);
    Text({14, bottom, width - 28, 30}, n.notice.empty() ? diagnostics : n.notice, 12.5f,
      doubtful || !n.notice.empty() ? T.m_Warning : T.m_TextDim);

    if (n.process == Unknown)
    {
      Text({18, 56, width - 36, 34}, "Choose a process lifetime", 19, T.m_Text);
      Text({18, 90, width - 36, 24}, "Only processes with user CPU hits are listed. Scroll to see more.", 13, T.m_TextDim);
      const plUiRect list(16, 124, width - 32, bottom - 128);
      const int visible = int(list.height / 32);
      Scroll(n.processScroll, int(trace.processes.size()), visible, list, input);
      for (int i = 0; i < visible && n.processScroll + i < int(trace.processes.size()); ++i)
      {
        const Id index = n.processScroll + i;
        const auto& p = trace.processes[index];
        plUiRect row(list.x, list.y + 32 * i, list.width, 31);
        bool hover = false;
        if (m_Ui.ButtonBehavior(m_Ui.GetId(0xAB000000ull + index), row, &hover))
        {
          n.Choose(index);
          m_Ui.RequestRedraw();
          return;
        }
        b.AddRect(row, hover ? T.m_Line : T.m_Surface);
        Text({26,row.y,row.width * .43f,31}, std::format("{}   PID {}", p.name.empty() ? "Unknown image" : p.name, p.pid), 13, T.m_Text);
        Text({row.width * .46f,row.y,row.width * .32f,31}, std::format("First hit  {:.3f} ms", time(p.hits.front().time)), 13, T.m_TextDim);
        Text({row.width * .8f,row.y,row.width * .2f,31}, FmtCount(p.hits.size()) + " hits", 13, T.m_Accent, plUiTextHAlign::Right);
      }
      return;
    }

    auto& p = trace.processes[n.process];
    float x = 12;
    if (!trace.demo && ToolButton(x, 54, "Processes"))
    {
      n.process = Unknown;
      m_Ui.RequestRedraw();
      return;
    }
    right = width - 12;
    if (ToolButtonRight(right, 54, "All")) n.Range(trace.begin, trace.end);
    const Tick mid = trace.begin + (trace.end - trace.begin) / 2;
    if (trace.demo)
    {
      if (ToolButtonRight(right, 54, "Idle")) n.Range(600, 700);
      if (ToolButtonRight(right, 54, "Second half")) n.Range(300, 600);
      if (ToolButtonRight(right, 54, "First half")) n.Range(0, 300);
    }
    else if (mid > trace.begin)
    {
      if (ToolButtonRight(right, 54, "Second half")) n.Range(mid, trace.end);
      if (ToolButtonRight(right, 54, "First half")) n.Range(trace.begin, mid);
    }
    Text({x, 54, right - x, 28}, std::format("{}   /   [{:.3f}, {:.3f}) ms   /   Drag to select", p.name.empty() ? "PID " + std::to_string(p.pid) : p.name,
      time(n.begin), time(n.end)), 13, T.m_Text);
    const plUiRect plot(14, 90, width - 28, 55);
    const Tick duration = trace.end - trace.begin;
    const auto pos = [&](Tick t) { return plot.x + plot.width * float(double(t - trace.begin) / duration); };
    bool held = false, hovered = false;
    m_Ui.ButtonBehavior(m_Ui.GetId("NativeRange"), plot, &hovered, &held);
    if (held)
    {
      const double f = std::clamp(double(input.m_vMousePos.x - plot.x) / plot.width, 0., 1.);
      const Tick cursor = trace.begin + std::min(duration - 1, Tick(f * duration));
      if (input.m_bMousePressed) n.anchor = cursor;
      const Tick left = std::min(n.anchor, cursor);
      const Tick end = std::max(n.anchor, cursor) + 1;
      if (left != n.begin || end != n.end) n.Range(left, end);
    }
    const float step = plot.width / n.bins.size();
    const float peak = float(*std::max_element(n.bins.begin(), n.bins.end()));
    for (size_t i = 0; i < n.bins.size(); ++i)
    {
      const float h = plot.height * n.bins[i] / peak;
      if (h > 0) b.AddRect({plot.x + step * i, plot.y + plot.height - h, step - 1, h}, T.m_Line);
    }
    plUiRect band(pos(n.begin), plot.y, std::max(1.f, pos(n.end) - pos(n.begin)), plot.height);
    b.PushClip(band);
    for (size_t i = 0; i < n.bins.size(); ++i)
    {
      const float h = plot.height * n.bins[i] / peak;
      if (h > 0) b.AddRect({plot.x + step * i, plot.y + plot.height - h, step - 1, h}, T.m_Accent);
    }
    b.PopClip();
    b.AddRectOutline(band, T.m_Accent, 1);
    const Id total = n.tree.nodes.front().inclusive;
    b.AddRect({0,154,width,37}, T.m_Surface);
    if (n.tree.tooLarge)
    {
      EmptyState({0,191,width,bottom-191}, "Too many distinct call paths", "Drag a shorter range in the CPU ribbon.");
      return;
    }
    const auto summary = std::format("{} CPU hits    /    {} with callers    /    {} leaf only    /    Physical frames    /    Counts are statistical estimates",
      total, total - n.tree.leafOnly, n.tree.leafOnly);
    Text({14,154,width-28,37}, summary, 13, n.tree.leafOnly ? T.m_Warning : T.m_Text);
    if (!total)
    {
      EmptyState({0,191,width,bottom-191}, "No CPU samples in range", "Drag a wider range or choose All. Idle time is not CPU cost.");
      return;
    }

    const float split = std::max(336.f, std::floor(width * .37f));
    const plUiRect list(12, 269, split - 24, bottom - 275);
    b.AddRect({split,191,1,bottom - 191}, T.m_Line);
    static const char* const modes[] = {"Call tree","Flame graph"};
    if (n.tree.leafOnly == total)
    {
      n.mode = 0;
      Text({18,202,list.width,26},"Leaf hits only. No usable caller stacks.",12.5f,T.m_Warning);
    }
    else if (m_Ui.Segmented(m_Ui.GetId("NativeMode"), {12,201,list.width,29}, std::span(modes), n.mode))
      n.listScroll = 0;
    auto text = [&](float left, float y, float w, std::string_view label, Color col, bool align = false) {
      Text({left,y,w,26}, label, 12.5f, col, align ? plUiTextHAlign::Right : plUiTextHAlign::Left);
    };
    const auto button = [&](Id id, const plUiRect& r) {
      bool over = false;
      if (m_Ui.ButtonBehavior(m_Ui.GetId(0xAC000000ull + id), r, &over))
      {
        n.Select(id);
        m_Ui.RequestRedraw();
      }
      if (over)
      {
        const auto& item = n.tree.nodes[id];
        const auto detail = std::format("{}   /   {} self   /   {} inclusive", Label(p, item.point), item.self, item.inclusive);
        m_Ui.SetTooltip(plUiStringView(detail.data(), static_cast<Id>(detail.size())));
      }
      return over;
    };
    if (!n.mode)
    {
      text(18,237,list.width-155,"FUNCTION",T.m_TextFaint);
      text(split-172,237,69,"SELF",T.m_TextDim,true);
      text(split-96,237,77,"INCL.",T.m_TextDim,true);
      const int visible = int(list.height / 30);
      Scroll(n.listScroll, int(n.rows.size()), visible, list, input);
      auto metric = [&](Id count) {
        return std::format("{}  {:.0f}%",count,100.0 * count / total);
      };
      for (int i = 0; i < visible && n.listScroll + i < int(n.rows.size()); ++i)
      {
        auto [id,depth,unused] = n.rows[n.listScroll + i];
        const Node& node = n.tree.nodes[id];
        plUiRect r(list.x,list.y + i * 30,list.width,29);
        const bool over = button(id,r);
        if (id == n.selected || over) b.AddRect(r,id == n.selected ? Color(26,65,78,255) : T.m_Line);
        const float tab = std::min(depth * 13.f, list.width * .25f);
        if (depth) b.AddRect({r.x+tab,r.y+14,6,1}, T.m_TextDim);
        text(20+tab,r.y,split-198-tab,(node.leafOnly ? "[leaf] " : "") + Label(p,node.point),id == n.selected ? T.m_Accent : T.m_Text);
        text(split-177,r.y,74,metric(node.self),T.m_Accent,true);
        text(split-100,r.y,81,node.leafOnly ? "-" : metric(node.inclusive),T.m_Text,true);
      }
    }
    else
    {
      text(14,237,list.width,"Width = observed inclusive hits",T.m_TextDim);
      const auto deepest = std::max_element(n.rows.begin(), n.rows.end(), [](Row a, Row b){ return a.depth < b.depth; });
      const int visible = int(list.height / 33);
      Scroll(n.listScroll, int(deepest->depth) + 1, visible, list, input);
      for (const Row& row : n.rows)
      {
        const int level = int(row.depth) - n.listScroll;
        if (level < 0 || level >= visible) continue;
        const Node& item = n.tree.nodes[row.node];
        const float w = list.width * item.inclusive / total;
        if (w < 2) continue;
        plUiRect r(list.x + float(list.width * row.start / total), list.y + list.height - 33 * (level + 1), w - 1, 31);
        const bool over = button(row.node,r);
        b.AddRect(r, row.node == n.selected ? Color(23,83,101,255) : row.depth % 2 ? Color(70,57,82,255) : Color(45,66,92,255));
        if (row.node == n.selected || over) b.AddRectOutline(r,T.m_Accent,1);
        if (w > 25) text(r.x+5,r.y+2,r.width-10,Label(p,item.point)+"   "+FmtCount(item.inclusive), T.m_Text);
      }
    }

    const float sx = split + 16, sw = width - sx - 14;
    if (!n.selected)
    {
      EmptyState({sx,200,sw,bottom-200}, "Path outside this selection", "Select a function or widen the time range.");
      return;
    }
    const Node& node = n.tree.nodes[n.selected];
    const Point& point = p.points[node.point];
    auto chooseFile = [&](bool symbol) -> std::filesystem::path {
      if (m_bHeadless) return {};
      static const plUiFileFilter pdb[] = {{"Local linker PDB", "*.pdb"}};
      static const plUiFileFilter source[] = {{"Local C/C++ source", "*.cpp;*.c;*.cc;*.h;*.hpp;*.inl"}, {"All files","*.*"}};
      plUiFileDialogDesc desc;
      desc.m_sTitle = symbol ? "Select the matching local PDB" : "Select the original source file";
      desc.m_Filters = symbol ? std::span<const plUiFileFilter>(pdb) : std::span<const plUiFileFilter>(source);
      plUiArray<plUiString> paths;
      if (!plUiPlatformShell::OpenFileDialog(m_App.GetWindow().GetNativeHandle(),desc,paths) || paths.empty()) return {};
      std::string path(paths[0].c_str());
      return std::filesystem::path(std::u8string(path.begin(),path.end()));
    };
    right = width - 14;
    const bool canResolve = point.image != Unknown && p.images[point.image].build.Valid();
    if (!trace.demo && ToolButtonRight(right,201,"Local PDB...",plUiButtonStyle::Secondary,!canResolve))
    {
      const auto path = chooseFile(true);
      if (!path.empty())
      {
        auto error = Resolve(p,point.image,path);
        if (error.empty())
        {
          n.Range(n.begin,n.end);
          n.center = true;
          n.notice = "Verified PDB GUID and age. Select a local source file to verify its checksum.";
        }
        else n.notice = error;
        m_Ui.RequestRedraw();
        return;
      }
    }
    std::vector<Id> files;
    for (const auto& [key, counts] : node.lines)
      if (key.first != Unknown && (files.empty() || files.back() != key.first)) files.push_back(key.first);
    if (files.size() > 1 && ToolButtonRight(right,201,"Next file"))
    {
      n.fileIndex = (n.fileIndex + 1) % files.size();
      n.center = true;
    }
    File* file = files.empty() ? nullptr : &p.files[files[n.fileIndex]];
    if (file && !trace.demo && ToolButtonRight(right,201,"Source..."))
    {
      const auto path = chooseFile(false);
      if (!path.empty())
      {
        n.notice = OpenSource(*file,path);
        n.center = true;
        m_Ui.RequestRedraw();
      }
    }
    Text({sx,199,right-sx,30}, Label(p,node.point), 16,T.m_Text,plUiTextHAlign::Left,plUiFontSlot::SemiBold);
    const bool complete = !doubtful && !n.tree.leafOnly && !node.ambiguous && !trace.unsupported;
    const auto summaryLine = node.leafOnly ? std::format("{} self ({:.1f}%)    /    No stack. Inclusive unavailable.",node.self,100.0*node.self/total) :
      std::format("{} self ({:.1f}%)    /    {} observed inclusive ({:.1f}%)    /    {} ambiguous",
      node.self,100.0*node.self/total,node.inclusive,100.0*node.inclusive/total,node.ambiguous);
    text(sx,232,sw,summaryLine,node.ambiguous ? T.m_Warning : T.m_TextDim);

    if (!file)
    {
      std::string why = point.image == Unknown ? "No image covers this address at the sample time." :
        !canResolve ? "No unique trace PDB identity. Source attribution is disabled." :
        node.ambiguous ? "Inline or overlapping line records. Showing the physical function only." :
        !point.function.empty() ? "No line records in this PDB." :
        "Select the matching local linker PDB. Only the exact GUID and age are accepted.";
      EmptyState({sx,265,sw,bottom-265}, "Source unavailable", why);
      return;
    }
    const bool verified = !file->lines.empty();
    const auto status = trace.demo ? "synthetic listing" : verified ? "checksum verified" : "choose source to verify";
    text(sx,260,sw,file->name + "   /   " + status + "   /   Optimized code may move instructions.",verified ? T.m_TextDim : T.m_Warning);
    const float firstY = 322;
    const float limit = bottom - 86;
    const int visible = std::max(1,int((limit - firstY) / 29));
    const plUiRect code(sx,firstY,sw,visible * 29.f);
    const float end = width - 18;
    const float column = end - 237;
    text(sx,290,sw - 240,"LINE     SOURCE",T.m_TextDim);
    text(column,290,93,"SELF SHARE",T.m_TextDim,true);
    text(end-138,290,58,"SELF",T.m_TextDim,true);
    text(end-72,290,72,"INCL.",T.m_TextDim,true);
    std::vector<Id> sampled;
    Id focus = 0, best = 0, unmapped = 0;
    for (const auto& [key, counts] : node.lines)
    {
      if (key.first != files[n.fileIndex] || (verified && key.second > file->lines.size()))
      {
        unmapped += counts.inclusive;
        continue;
      }
      sampled.push_back(key.second);
      if (!focus || counts.self > best) { best = counts.self; focus = key.second; }
    }
    if (n.center)
    {
      n.codeScroll = verified && focus ? int(focus) - 1 - visible / 2 : 0;
      n.center = false;
    }
    const int count = int(verified ? file->lines.size() : sampled.size());
    Scroll(n.codeScroll,count,visible,code,input);
    const Color ink[] = {T.m_Text, {227,171,255,255}, {117,226,207,255}, {255,205,134,255},
      {184,228,150,255}, {169,187,181,255}, {153,206,255,255}, {193,184,255,255}};
    bool comment = false;
    if (verified)
      for (int j = 0; j < n.codeScroll; ++j)
        if (file->lines[j].find("/*") != std::string::npos || file->lines[j].find("*/") != std::string::npos)
          Highlight(file->lines[j], comment);

    for (int i = 0; i < visible && n.codeScroll + i < count; ++i)
    {
      const int index = n.codeScroll + i;
      const Id line = verified ? index + 1 : sampled[index];
      const auto it = node.lines.find({files[n.fileIndex],line});
      const Counts c = it != node.lines.end() ? it->second : Counts{};
      const float y = firstY + i * 29.f;
      const bool hot = Hot(node,c,verified && complete);
      if (hot)
      {
        b.AddRect({sx-6,y,sw+10,28}, Color(63,32,38,255));
        b.AddRect({sx-6,y,4,28}, Color(255,96,93,255));
      }
      text(sx,y,43,std::to_string(line),hot ? Color(255,186,180,255) : T.m_TextDim);
      const plUiRect sourceRect(sx+46,y,std::max(1.f,column-sx-48),27);
      if (verified)
      {
        float pen = sourceRect.x;
        b.PushClip(sourceRect);
        const auto& value = file->lines[index];
        for (const auto& token : Highlight(std::string_view(value).substr(0,4096),comment))
        {
          if (pen >= column) break;
          const float w = TextWidth(token.text,13,plUiFontSlot::Mono);
          Mono({pen,y,w+3,27},token.text,13,ink[static_cast<int>(token.ink)]);
          pen += w;
        }
        b.PopClip();
        if (Inside(sourceRect,input.m_vMousePos) && pen > column-4)
          m_Ui.SetTooltip(plUiStringView(value.data(),Id(std::min<size_t>(value.size(),512))));
      }
      else text(sourceRect.x,y,sourceRect.width,"Text unverified",T.m_TextFaint);
      const auto share = node.self ? std::format("{}{:.1f}%",hot ? "HOT  " : "",100.0*c.self/node.self) : "-";
      text(column,y,93,share,hot ? Color(255,185,178,255) : c.self ? T.m_Text : T.m_TextFaint,true);
      text(end-138,y,58,std::to_string(c.self),T.m_Accent,true);
      text(end-72,y,72,node.leafOnly ? "-" : std::to_string(c.inclusive),T.m_Text,true);
    }
    b.AddRect({sx-4,limit,sw+4,1}, T.m_Line);
    text(sx,limit+2,sw,std::format("Self share = line self / {} function self hits in this range.   {} inclusive hits outside listing.",node.self,unmapped),T.m_TextDim);
    text(sx,limit+27,sw,"HOT   >= 60% share with >= 50 function self hits, verified source and resolved stacks.",T.m_TextDim);
    const bool sparse = node.self < MinHits;
    text(sx,limit+52,sw,sparse ? "Low sample count. Widen the selection. HOT labels are off." :
      !complete || !verified ? "Incomplete or ambiguous evidence. HOT labels are off." :
      "CPU samples estimate cost. They do not measure exact line timings or waits.", sparse || !complete || !verified ? T.m_Warning : T.m_TextDim);
  }
}
