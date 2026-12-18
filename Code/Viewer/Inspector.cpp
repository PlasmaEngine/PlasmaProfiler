// The inspector on the right: details of whatever is selected. A scope or GPU pass shows its numbers for the selected
// frames, what it calls, who calls it and its single calls. Without one, it describes the selected frames.
#include <Viewer/ViewerApp.h>

#include <algorithm>

namespace ppv
{
  namespace
  {
    constexpr float kPad = 14.0f;
    constexpr std::size_t kMaxCalls = 300;
    constexpr std::size_t kMaxFramesForCalls = 4000;

    plUiStringView SV(std::string_view s)
    {
      return plUiStringView(s.data(), static_cast<std::uint32_t>(s.size()));
    }

    struct NameTime
    {
      std::uint32_t nameId = 0;
      double ms = 0;
      std::uint64_t calls = 0;
    };

    struct Call
    {
      std::size_t slot = 0;
      std::uint64_t threadId = 0;
      std::uint32_t index = 0;
      std::uint32_t durationUs = 0;
    };

    void AddTime(std::vector<NameTime>& list, std::uint32_t nameId, double ms, std::uint64_t calls)
    {
      for (NameTime& n : list)
      {
        if (n.nameId == nameId)
        {
          n.ms += ms;
          n.calls += calls;
          return;
        }
      }
      list.push_back({nameId, ms, calls});
    }
  } // namespace

  void ViewerApp::DrawInspector(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;

    b.AddRect(rect, T.m_Surface);
    if (s.FrameCount() == 0)
      return;

    const RangeStats& stats = s.Selection();
    const double frameCount = static_cast<double>(std::max<std::size_t>(stats.frames, 1));
    const float x = rect.x + kPad;
    const float w = rect.width - kPad * 2.0f;
    float y = rect.y + 12.0f;

    const auto caption = [&](std::string_view text)
    {
      Text(plUiRect(x, y, w, 14.0f), text, 10.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      y += 18.0f;
    };
    const auto title = [&](std::string_view text)
    {
      plUiString elided;
      m_Ui.ElideText(plUiFontSlot::SemiBold, SV(text), 15.5f, w, elided);
      m_Ui.Label(plUiFontSlot::SemiBold, plUiRect(x, y, w, 22.0f), elided, 15.5f, T.m_Text);
      y += 28.0f;
    };
    // two facts per row
    int factColumn = 0;
    const auto fact = [&](std::string_view label, const std::string& value)
    {
      const float cw = (w - 12.0f) * 0.5f;
      m_Ui.Fact(plUiRect(x + static_cast<float>(factColumn) * (cw + 12.0f), y, cw, 38.0f), SV(label), SV(value));
      if (++factColumn == 2)
      {
        factColumn = 0;
        y += 42.0f;
      }
    };
    const auto endFacts = [&]()
    {
      if (factColumn != 0)
      {
        factColumn = 0;
        y += 42.0f;
      }
      y += 4.0f;
    };

    const std::string rangeText = s.selFirst == s.selLast ? "frame " + FmtCount(s.Frames()[s.selFirst].frame.frameIndex) : FmtCount(s.SelectedFrames()) + " frames";
    const ScopeRow* row = s.selName != 0 && !s.selQueue ? stats.Find(s.selName) : nullptr;
    const GpuRow* gpuRow = nullptr;
    if (s.selName != 0 && row == nullptr)
    {
      for (const GpuRow& g : stats.gpu)
      {
        if (s.MatchesGpu(g.nameId, g.queue))
          gpuRow = &g;
      }
    }

    // ---------------- a GPU pass ----------------
    if (gpuRow != nullptr)
    {
      caption("GPU PASS");
      title(s.Name(gpuRow->nameId));
      fact("GPU time per frame", FmtMs(gpuRow->totalMs / frameCount));
      fact("95% of frames below", FmtMs(gpuRow->p95Ms));
      fact("Longest", FmtMs(gpuRow->maxMs));
      fact("Queue", pprf::ToString(gpuRow->queue));
      fact("Draws per frame", FmtCount(static_cast<std::uint64_t>(static_cast<double>(gpuRow->draws) / frameCount + 0.5)));
      fact("Dispatches per frame", FmtCount(static_cast<std::uint64_t>(static_cast<double>(gpuRow->dispatches) / frameCount + 0.5)));
      fact("Barriers per frame", FmtCount(static_cast<std::uint64_t>(static_cast<double>(gpuRow->barriers) / frameCount + 0.5)));
      fact("CPU time to record it", FmtMs(gpuRow->cpuRecordMs / frameCount));
      endFacts();
      if (stats.gpuMs > 0)
      {
        const float share = static_cast<float>(gpuRow->totalMs / frameCount / stats.gpuMs);
        Text(plUiRect(x, y, w, 16.0f), FmtPct(share) + " of the GPU frame, in " + rangeText, 12.0f, T.m_TextDim);
        y += 20.0f;
        const float fractions[] = {std::clamp(share, 0.0f, 1.0f)};
        const Color colors[] = {T.m_Accent};
        m_Ui.Meter(plUiRect(x, y, w, 8.0f), std::span(fractions), std::span(colors));
      }
      return;
    }

    // ---------------- nothing selected: the frames ----------------
    if (row == nullptr)
    {
      caption(s.selFirst == s.selLast ? "FRAME" : "FRAMES");
      if (s.selFirst == s.selLast)
        title("Frame " + FmtCount(s.Frames()[s.selFirst].frame.frameIndex));
      else
        title(FmtCount(s.Frames()[s.selFirst].frame.frameIndex) + " to " + FmtCount(s.Frames()[s.selLast].frame.frameIndex));

      const double budget = s.BudgetMs();
      fact(s.selFirst == s.selLast ? "CPU time" : "CPU time, average", FmtMs(stats.cpuMs));
      fact("Of the budget", FmtPct(stats.cpuMs / budget));
      fact(s.selFirst == s.selLast ? "GPU time" : "GPU time, average", stats.gpuMs > 0 ? FmtMs(stats.gpuMs) : std::string("not measured"));
      if (s.selFirst == s.selLast)
        fact("Waited", FmtMs(s.Frames()[s.selFirst].frame.waitUs / 1000.0));
      else
      {
        std::size_t over = 0;
        for (std::size_t slot = s.selFirst; slot <= s.selLast; ++slot)
          over += s.FrameMs(slot) > budget ? 1 : 0;
        fact("Over the budget", FmtCount(over) + " of " + FmtCount(s.SelectedFrames()));
      }
      endFacts();

      // what the application flagged about a single frame
      if (s.selFirst == s.selLast)
      {
        const std::uint16_t flags = s.Frames()[s.selFirst].frame.flags;
        float bx = x;
        const auto badge = [&](bool on, const char* label, const Color& color)
        {
          if (on)
            bx += m_Ui.Badge(bx, y, label, color) + 6.0f;
        };
        badge((flags & pprf::FrameFlags::Hitch) != 0, "Hitch", T.m_Error);
        badge((flags & pprf::FrameFlags::GpuPending) != 0, "GPU timing still arriving", T.m_Warning);
        badge((flags & pprf::FrameFlags::LostScopes) != 0, "Some scopes were lost", T.m_Warning);
        badge((flags & pprf::FrameFlags::Truncated) != 0, "Cut to fit the size limit", T.m_Warning);
        badge((flags & pprf::FrameFlags::Straddle) != 0, "Has scopes from earlier frames", T.m_TextDim);
        badge((flags & pprf::FrameFlags::DeepData) != 0, "Deep data", T.m_Accent);
        if (bx > x)
          y += 30.0f;
      }

      caption("THREADS");
      static const plUiTableColumn kColumns[] = {
        {"THREAD", 140.0f, 60.0f, plUiTextHAlign::Left, false, true},
        {"BUSY", 76.0f, 50.0f, plUiTextHAlign::Right, false, false},
        {"SCOPES", 70.0f, 50.0f, plUiTextHAlign::Right, false, false},
      };
      const std::vector<std::uint32_t>& threads = stats.tree[0].children;
      plUiTableStyle style;
      style.m_fRowHeight = 24.0f;
      plUiTable::Draw(m_Ui, m_Ui.GetId("InspectorThreads"), plUiRect(x, y, w, rect.y + rect.height - y - 46.0f), std::span(kColumns), static_cast<std::uint32_t>(threads.size()), m_InspectorTable,
        [&](std::uint32_t r, std::uint32_t column, const plUiRect&, plUiTableCellContext& ctx)
        {
          const TreeNode& node = stats.tree[threads[r]];
          if (column == 0)
            ctx.Text(SV(ThreadLabel(node.threadId)));
          else if (column == 1)
            ctx.Text(SV(FmtMs(node.totalMs / frameCount)));
          else
          {
            std::uint64_t scopes = 0;
            std::vector<std::uint32_t> open = {threads[r]};
            while (!open.empty())
            {
              const TreeNode& n = stats.tree[open.back()];
              open.pop_back();
              if (!n.isThread)
                scopes += n.calls;
              open.insert(open.end(), n.children.begin(), n.children.end());
            }
            ctx.TextDim(SV(FmtCount(static_cast<std::uint64_t>(static_cast<double>(scopes) / frameCount + 0.5))));
          }
        },
        style);
      m_Ui.Label(plUiFontSlot::Body, plUiRect(x, rect.y + rect.height - 40.0f, w, 34.0f), "Click a scope in the timeline, the ledger or a table to inspect it.", 12.0f, T.m_TextFaint, plUiTextHAlign::Left, plUiTextVAlign::Top, true);
      return;
    }

    // ---------------- a scope ----------------
    caption("SCOPE");
    title(s.Name(row->nameId));

    const float median = s.MedianSelfMs(row->nameId);
    fact("Time per frame", FmtMs(row->totalMs / frameCount));
    fact("Own time per frame", FmtMs(row->selfMs / frameCount));
    fact("Calls per frame", FmtMsPlain(static_cast<double>(row->calls) / frameCount));
    fact("Longest call", FmtMs(row->maxMs));
    fact("Own time of a usual call", median > 0 ? FmtMs(median) : std::string("unknown"));
    fact("In frames", FmtCount(row->frames) + " of " + FmtCount(stats.frames));
    endFacts();

    // the selected call, when one was picked in the timeline
    if (m_SelInstance.IsValid() && !m_SelInstance.gpu && m_SelInstance.slot < s.FrameCount())
    {
      for (const pprf::ScopesPacket& p : s.Frames()[m_SelInstance.slot].threadScopes)
      {
        if (p.threadId != m_SelInstance.threadId || m_SelInstance.index >= p.scopes.size() || p.scopes[m_SelInstance.index].nameId != row->nameId)
          continue;
        const pprf::Scope& sc = p.scopes[m_SelInstance.index];
        std::vector<std::uint32_t> selfUs;
        ComputeSelfUs(p, selfUs);
        caption("THIS CALL");
        fact("Took", FmtMs(sc.durationUs / 1000.0));
        fact("Own time", FmtMs(selfUs[m_SelInstance.index] / 1000.0));
        fact("Thread", ThreadLabel(p.threadId));
        fact("Started", FmtMs(sc.beginDeltaUs / 1000.0) + " into frame " + FmtCount(s.Frames()[m_SelInstance.slot].frame.frameIndex));
        if ((sc.flags & pprf::ScopeFlags::Deep) != 0 && sc.objectId != 0)
        {
          const pprf::Object* object = s.cap.FindObject(sc.objectId);
          fact("Object", object != nullptr ? std::string(s.cap.GetString(object->nameId)) : "#" + std::to_string(sc.objectId));
        }
        endFacts();
        break;
      }
    }

    static const plUiTabItem kTabs[] = {{"Calls into"}, {"Called from"}, {"Single calls"}};
    m_uiInspectorTab = std::min<std::uint32_t>(m_uiInspectorTab, 2);
    std::uint32_t closed = plUiInvalidIndex;
    if (m_Ui.TabBar(m_Ui.GetId("InspectorTabs"), plUiRect(x, y, w, 30.0f), std::span(kTabs), m_uiInspectorTab, closed))
      m_InspectorTable.ClearSelection();
    y += 36.0f;
    const plUiRect tableRect(x, y, w, rect.y + rect.height - y - 12.0f);
    if (tableRect.height < 60.0f)
      return;

    plUiTableStyle style;
    style.m_fRowHeight = 24.0f;

    if (m_uiInspectorTab < 2)
    {
      // merge every place in the call tree where this scope appears
      std::vector<NameTime> list;
      double ownMs = 0;
      for (const TreeNode& node : stats.tree)
      {
        if (node.isThread || node.nameId != row->nameId || node.parent < 0)
          continue;
        if (m_uiInspectorTab == 0)
        {
          ownMs += node.selfMs;
          for (const std::uint32_t child : node.children)
            AddTime(list, stats.tree[child].nameId, stats.tree[child].totalMs, stats.tree[child].calls);
        }
        else
        {
          const TreeNode& parent = stats.tree[static_cast<std::size_t>(node.parent)];
          AddTime(list, parent.isThread ? 0x80000000u | static_cast<std::uint32_t>(node.parent) : parent.nameId, node.totalMs, node.calls);
        }
      }
      std::sort(list.begin(), list.end(), [](const NameTime& a, const NameTime& c) { return a.ms > c.ms; });
      if (m_uiInspectorTab == 0 && ownMs > 0)
        list.push_back({0, ownMs, 0}); // the scope's own time closes the list

      static const plUiTableColumn kColumns[] = {
        {"SCOPE", 150.0f, 60.0f, plUiTextHAlign::Left, false, true},
        {"PER FRAME", 80.0f, 56.0f, plUiTextHAlign::Right, false, false},
        {"SHARE", 60.0f, 44.0f, plUiTextHAlign::Right, false, false},
      };
      const double total = std::max(row->totalMs, 1e-9);
      const plUiTableResult result = plUiTable::Draw(m_Ui, m_Ui.GetId("InspectorRelations"), tableRect, std::span(kColumns), static_cast<std::uint32_t>(list.size()), m_InspectorTable,
        [&](std::uint32_t r, std::uint32_t column, const plUiRect&, plUiTableCellContext& ctx)
        {
          const NameTime& n = list[r];
          if (column == 0)
          {
            if (n.nameId == 0)
              ctx.TextDim("its own code");
            else if ((n.nameId & 0x80000000u) != 0)
              ctx.TextDim(SV("top of " + ThreadLabel(stats.tree[n.nameId & 0x7FFFFFFFu].threadId)));
            else
              ctx.Text(SV(s.Name(n.nameId)));
          }
          else if (column == 1)
            ctx.Text(SV(FmtMs(n.ms / frameCount)));
          else
            ctx.TextDim(SV(FmtPct(n.ms / total)));
        },
        style);
      if (result.m_uiActivatedRow != plUiInvalidIndex || result.m_bSelectionChanged)
      {
        plUiArray<std::uint32_t> rows;
        m_InspectorTable.GetSelectedRows(rows);
        const std::uint32_t picked = result.m_uiActivatedRow != plUiInvalidIndex ? result.m_uiActivatedRow : (rows.empty() ? plUiInvalidIndex : rows[0]);
        if (result.m_uiActivatedRow != plUiInvalidIndex && picked < list.size() && list[picked].nameId != 0 && (list[picked].nameId & 0x80000000u) == 0)
        {
          SelectScope(list[picked].nameId);
          m_InspectorTable.ClearSelection();
        }
      }
      if (list.empty())
        Text(plUiRect(tableRect.x, tableRect.y + 44.0f, tableRect.width, 20.0f), m_uiInspectorTab == 0 ? "It calls no other scopes." : "Nothing calls it.", 12.5f, T.m_TextDim, plUiTextHAlign::Center);
      else
        Text(plUiRect(x, rect.y + rect.height - 14.0f, w, 12.0f), "", 10.0f, T.m_TextFaint);
      return;
    }

    // single calls, longest first
    if (s.SelectedFrames() > kMaxFramesForCalls)
    {
      m_Ui.Label(plUiFontSlot::Body, plUiRect(tableRect.x, tableRect.y + 12.0f, tableRect.width, 60.0f), "Select fewer frames to list single calls.", 12.5f, T.m_TextDim, plUiTextHAlign::Center, plUiTextVAlign::Top, true);
      return;
    }
    std::vector<Call> calls;
    for (std::size_t slot = s.selFirst; slot <= s.selLast; ++slot)
    {
      for (const pprf::ScopesPacket& p : s.Frames()[slot].threadScopes)
      {
        for (std::size_t i = 0; i < p.scopes.size(); ++i)
        {
          if (p.scopes[i].nameId == row->nameId)
            calls.push_back({slot, p.threadId, static_cast<std::uint32_t>(i), p.scopes[i].durationUs});
        }
      }
    }
    std::sort(calls.begin(), calls.end(), [](const Call& a, const Call& c) { return a.durationUs > c.durationUs; });
    if (calls.size() > kMaxCalls)
      calls.resize(kMaxCalls);

    static const plUiTableColumn kCallColumns[] = {
      {"FRAME", 70.0f, 50.0f, plUiTextHAlign::Left, false, false},
      {"THREAD", 120.0f, 60.0f, plUiTextHAlign::Left, false, true},
      {"TOOK", 80.0f, 56.0f, plUiTextHAlign::Right, false, false},
    };
    const double longest = calls.empty() ? 1.0 : std::max<double>(calls[0].durationUs, 1.0);
    const plUiTableResult result = plUiTable::Draw(m_Ui, m_Ui.GetId("InspectorCalls"), tableRect, std::span(kCallColumns), static_cast<std::uint32_t>(calls.size()), m_InspectorTable,
      [&](std::uint32_t r, std::uint32_t column, const plUiRect& cell, plUiTableCellContext& ctx)
      {
        const Call& c = calls[r];
        if (column == 0)
          ctx.Text(SV(FmtCount(s.Frames()[c.slot].frame.frameIndex)));
        else if (column == 1)
          ctx.TextDim(SV(ThreadLabel(c.threadId)));
        else
        {
          // a faint bar behind the number compares the calls at a glance
          const float bw = (cell.width - 8.0f) * static_cast<float>(c.durationUs / longest);
          ctx.GetBuilder().AddRect(plUiRect(cell.x + cell.width - 4.0f - bw, cell.y + 4.0f, bw, cell.height - 8.0f), plUiTheme::Mix(T.m_Surface, T.m_Accent, 0.25f), 2.0f);
          ctx.Text(SV(FmtMs(c.durationUs / 1000.0)));
        }
      },
      style);
    if (result.m_bSelectionChanged || result.m_uiActivatedRow != plUiInvalidIndex)
    {
      plUiArray<std::uint32_t> rows;
      m_InspectorTable.GetSelectedRows(rows);
      if (!rows.empty() && rows[0] < calls.size())
      {
        // show the call: select its frame and mark it in the timeline
        const Call c = calls[rows[0]];
        const std::uint32_t nameId = row->nameId;
        if (c.slot < s.selFirst || c.slot > s.selLast || result.m_uiActivatedRow != plUiInvalidIndex)
          s.Select(c.slot, c.slot);
        s.follow = false;
        SelectScope(nameId);
        m_SelInstance.slot = c.slot;
        m_SelInstance.threadId = c.threadId;
        m_SelInstance.index = c.index;
        m_SelInstance.gpu = false;
        if (result.m_uiActivatedRow != plUiInvalidIndex)
          m_Page = Page::Timeline;
      }
    }
  }
} // namespace ppv
