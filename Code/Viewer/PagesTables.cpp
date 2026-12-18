// The pages that are mostly a table: Scopes, GPU passes, Samples, Markers, Hitches and Leaks.
#include <Viewer/ViewerApp.h>

#include <algorithm>
#include <unordered_map>

namespace ppv
{
  namespace
  {
    constexpr float kPad = 12.0f;
    constexpr float kToolbar = 48.0f;

    plUiStringView SV(std::string_view s)
    {
      return plUiStringView(s.data(), static_cast<std::uint32_t>(s.size()));
    }

    std::uint32_t FirstSelected(const plUiTableState& table)
    {
      plUiArray<std::uint32_t> rows;
      table.GetSelectedRows(rows);
      return rows.empty() ? plUiInvalidIndex : rows[0];
    }

    /// Makes the table show 'row' as its selection (or none), so the highlight follows what is selected elsewhere.
    void SyncSelection(plUiTableState& table, std::uint32_t row)
    {
      if (row == plUiInvalidIndex)
      {
        if (table.GetSelectionCount() != 0)
          table.ClearSelection();
      }
      else if (!(table.GetSelectionCount() == 1 && table.IsSelected(row)))
        table.SelectOnly(row);
    }

    std::uint64_t HashId(std::uint64_t parent, std::uint64_t value)
    {
      std::uint64_t h = parent * 0x9E3779B97F4A7C15ull + value + 0x632BE59BD9B4E019ull;
      h ^= h >> 31;
      h *= 0xBF58476D1CE4E5B9ull;
      h ^= h >> 29;
      return h == plUiTreeRoot ? 1 : h;
    }

    plUiTableStyle PageTableStyle()
    {
      plUiTableStyle style;
      style.m_fRowHeight = 25.0f;
      style.m_fCellPadding = 10.0f;
      return style;
    }

    /// A horizontal bar with a percentage after it, for share columns.
    void ShareCell(plUiTableCellContext& ctx, double fraction, const Color& color)
    {
      const plUiRect content = ctx.GetContentRect();
      const float barMax = plUiMath::Max(content.width - 46.0f, 10.0f);
      const float w = barMax * static_cast<float>(std::clamp(fraction, 0.0, 1.0));
      ctx.GetBuilder().AddRect(plUiRect(content.x, content.y + content.height * 0.5f - 3.0f, barMax, 6.0f), ctx.GetTheme().m_Line, 3.0f);
      if (w > 0.5f)
        ctx.GetBuilder().AddRect(plUiRect(content.x, content.y + content.height * 0.5f - 3.0f, plUiMath::Max(w, 2.0f), 6.0f), color, 3.0f);
      ctx.GetUi().Label(plUiFontSlot::Body, plUiRect(content.x + barMax + 6.0f, content.y, 40.0f, content.height), SV(FmtPct(fraction)), 12.0f, ctx.GetTheme().m_TextDim);
    }

    const char* KindName(pprf::LeakKind kind)
    {
      switch (kind)
      {
        case pprf::LeakKind::Heap: return "Heap memory";
        case pprf::LeakKind::Resource: return "Resource";
        case pprf::LeakKind::GpuObject: return "GPU object";
        case pprf::LeakKind::WorldObject: return "World object";
        case pprf::LeakKind::Managed: return "Managed object";
        default: return "Left at exit";
      }
    }

    const char* VerdictName(pprf::LeakVerdict verdict)
    {
      switch (verdict)
      {
        case pprf::LeakVerdict::Leak: return "Leak";
        case pprf::LeakVerdict::Cache: return "Cache";
        case pprf::LeakVerdict::Init: return "One-time setup";
        case pprf::LeakVerdict::Transient: return "Comes and goes";
        default: return "Suppressed";
      }
    }
  } // namespace

  // ------------------------------------------------------------------------------------------------ Scopes

  void ViewerApp::DrawScopesPage(const plUiRect& rect)
  {
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;

    static const char* const kModes[] = {"List", "Call tree"};
    static const char* const kRanges[] = {"Selected frames", "Whole capture"};
    float x = rect.x + kPad;
    const float y = rect.y + 10.0f;
    m_Ui.Segmented(m_Ui.GetId("ScopesMode"), plUiRect(x, y, 180.0f, 28.0f), std::span(kModes), m_uiScopesMode);
    x += 188.0f;
    m_Ui.Segmented(m_Ui.GetId("ScopesRange"), plUiRect(x, y, 270.0f, 28.0f), std::span(kRanges), m_uiScopesRange);

    plUiTextEditOptions search;
    search.m_bSearch = true;
    search.m_sPlaceholder = "Filter scopes";
    const float filterW = plUiMath::Min(240.0f, rect.width - 500.0f);
    if (m_uiScopesMode == 0 && filterW > 100.0f)
      plUiTextEdit::Draw(m_Ui, m_Ui.GetId("ScopesFilter"), plUiRect(rect.x + rect.width - kPad - filterW, y, filterW, 28.0f), m_ScopesFilter, search);

    const RangeStats& stats = m_uiScopesRange == 0 ? s.Selection() : s.Whole();
    const double frameCount = static_cast<double>(std::max<std::size_t>(stats.frames, 1));
    const double frameMs = std::max(stats.cpuMs, 1e-6);
    const plUiRect body(rect.x + kPad, rect.y + kToolbar, rect.width - kPad * 2.0f, rect.height - kToolbar - kPad);
    const plUiTableStyle style = PageTableStyle();

    if (m_uiScopesMode == 0)
    {
      static const plUiTableColumn kColumns[] = {
        {"SCOPE", 260.0f, 120.0f, plUiTextHAlign::Left, true, true},
        {"CALLS / FRAME", 108.0f, 70.0f, plUiTextHAlign::Right, true, false},
        {"TIME / FRAME", 104.0f, 70.0f, plUiTextHAlign::Right, true, false},
        {"OWN TIME", 96.0f, 70.0f, plUiTextHAlign::Right, true, false},
        {"LONGEST CALL", 108.0f, 70.0f, plUiTextHAlign::Right, true, false},
        {"OWN SHARE OF THE FRAME", 190.0f, 110.0f, plUiTextHAlign::Left, true, false},
      };

      const std::string_view filter(m_ScopesFilter.m_sText.c_str(), m_ScopesFilter.m_sText.size());
      m_ScopesOrder.clear();
      for (std::uint32_t i = 0; i < stats.rows.size(); ++i)
      {
        if (ContainsNoCase(s.Name(stats.rows[i].nameId), filter))
          m_ScopesOrder.push_back(i);
      }
      const std::int32_t column = m_ScopesTable.m_Header.m_iSortColumn;
      const bool ascending = m_ScopesTable.m_Header.m_bSortAscending;
      if (column >= 0)
      {
        std::stable_sort(m_ScopesOrder.begin(), m_ScopesOrder.end(), [&](std::uint32_t ia, std::uint32_t ib)
          {
            const ScopeRow& a = stats.rows[ascending ? ia : ib];
            const ScopeRow& c = stats.rows[ascending ? ib : ia];
            switch (column)
            {
              case 0: return s.Name(a.nameId) < s.Name(c.nameId);
              case 1: return a.calls < c.calls;
              case 2: return a.totalMs < c.totalMs;
              case 4: return a.maxMs < c.maxMs;
              default: return a.selfMs < c.selfMs;
            } });
      }

      std::uint32_t selectedRow = plUiInvalidIndex;
      for (std::uint32_t r = 0; r < m_ScopesOrder.size(); ++r)
      {
        if (stats.rows[m_ScopesOrder[r]].nameId == s.selName)
          selectedRow = r;
      }
      SyncSelection(m_ScopesTable, selectedRow);

      const plUiTableResult result = plUiTable::Draw(m_Ui, m_Ui.GetId("ScopesTable"), body, std::span(kColumns), static_cast<std::uint32_t>(m_ScopesOrder.size()), m_ScopesTable,
        [&](std::uint32_t r, std::uint32_t col, const plUiRect&, plUiTableCellContext& ctx)
        {
          const ScopeRow& row = stats.rows[m_ScopesOrder[r]];
          switch (col)
          {
            case 0: ctx.Text(SV(s.Name(row.nameId))); break;
            case 1: ctx.TextDim(SV(FmtMsPlain(static_cast<double>(row.calls) / frameCount))); break;
            case 2: ctx.Text(SV(FmtMs(row.totalMs / frameCount))); break;
            case 3: ctx.Text(SV(FmtMs(row.selfMs / frameCount))); break;
            case 4: ctx.TextDim(SV(FmtMs(row.maxMs))); break;
            default: ShareCell(ctx, row.selfMs / frameCount / frameMs, T.m_Accent); break;
          }
        },
        style);

      if (result.m_bSelectionChanged)
      {
        const std::uint32_t picked = FirstSelected(m_ScopesTable);
        SelectScope(picked < m_ScopesOrder.size() ? stats.rows[m_ScopesOrder[picked]].nameId : 0);
      }
      if (result.m_uiActivatedRow < m_ScopesOrder.size())
      {
        SelectScope(stats.rows[m_ScopesOrder[result.m_uiActivatedRow]].nameId);
        m_Page = Page::Timeline;
      }
      if (m_ScopesOrder.empty())
        Text(plUiRect(body.x, body.y + 48.0f, body.width, 20.0f), stats.rows.empty() ? "These frames carry no scopes." : "No scope matches the filter.", 12.5f, T.m_TextDim, plUiTextHAlign::Center);
      return;
    }

    // --- call tree: threads at the top, then who calls whom ---
    static const plUiTableColumn kTreeColumns[] = {
      {"SCOPE", 320.0f, 140.0f, plUiTextHAlign::Left, false, true},
      {"TIME / FRAME", 104.0f, 70.0f, plUiTextHAlign::Right, false, false},
      {"OWN TIME", 96.0f, 70.0f, plUiTextHAlign::Right, false, false},
      {"CALLS / FRAME", 108.0f, 70.0f, plUiTextHAlign::Right, false, false},
      {"SHARE OF THE FRAME", 180.0f, 110.0f, plUiTextHAlign::Left, false, false},
    };

    // Ids come from the path, so nodes stay expanded when other frames are selected.
    std::vector<std::uint64_t> ids(stats.tree.size(), plUiTreeRoot);
    std::unordered_map<std::uint64_t, std::uint32_t> indexOf;
    indexOf.emplace(plUiTreeRoot, 0);
    for (std::uint32_t i = 1; i < stats.tree.size(); ++i)
    {
      const TreeNode& node = stats.tree[i];
      ids[i] = HashId(ids[static_cast<std::size_t>(node.parent)], node.isThread ? node.threadId + 0x100000000ull : node.nameId);
      indexOf.emplace(ids[i], i);
    }
    const auto nodeOf = [&](std::uint64_t id) -> const TreeNode*
    {
      const auto it = indexOf.find(id);
      return it == indexOf.end() ? nullptr : &stats.tree[it->second];
    };

    if (m_ScopesTree.m_Expanded.empty())
    {
      for (const std::uint32_t thread : stats.tree[0].children)
      {
        m_ScopesTree.SetExpanded(ids[thread], true);
        if (stats.tree[thread].threadId == s.MainThread())
        {
          for (const std::uint32_t child : stats.tree[thread].children)
            m_ScopesTree.SetExpanded(ids[child], true);
        }
      }
    }

    plUiTreeModel model;
    model.m_GetChildCount = [&](std::uint64_t parent) -> std::uint32_t
    {
      const TreeNode* node = nodeOf(parent);
      return node != nullptr ? static_cast<std::uint32_t>(node->children.size()) : 0;
    };
    model.m_GetChild = [&](std::uint64_t parent, std::uint32_t index) -> std::uint64_t
    {
      const TreeNode* node = nodeOf(parent);
      return node != nullptr && index < node->children.size() ? ids[node->children[index]] : 0;
    };
    model.m_GetLabel = [&](std::uint64_t item, plUiString& out_label)
    {
      const TreeNode* node = nodeOf(item);
      if (node == nullptr)
        return;
      out_label = node->isThread ? SV(ThreadLabel(node->threadId)) : SV(s.Name(node->nameId));
    };
    model.m_DrawCell = [&](std::uint64_t item, std::uint32_t col, const plUiRect&, plUiTableCellContext& ctx)
    {
      const TreeNode* node = nodeOf(item);
      if (node == nullptr)
        return;
      switch (col)
      {
        case 1: ctx.Text(SV(FmtMs(node->totalMs / frameCount))); break;
        case 2:
          if (!node->isThread)
            ctx.Text(SV(FmtMs(node->selfMs / frameCount)));
          break;
        case 3: ctx.TextDim(SV(FmtMsPlain(static_cast<double>(node->calls) / frameCount))); break;
        case 4: ShareCell(ctx, node->totalMs / frameCount / frameMs, node->isThread ? T.m_TextDim : T.m_Accent); break;
        default: break;
      }
    };

    const plUiTreeResult result = plUiTree::Draw(m_Ui, m_Ui.GetId("ScopesTree"), body, std::span(kTreeColumns), model, m_ScopesTree, style);
    if (result.m_bSelectionChanged)
    {
      for (const std::uint64_t selected : m_ScopesTree.m_Selected)
      {
        const TreeNode* node = nodeOf(selected);
        if (node != nullptr && !node->isThread)
          SelectScope(node->nameId);
        break;
      }
    }
    if (result.m_uiActivated != plUiTreeRoot)
    {
      const TreeNode* node = nodeOf(result.m_uiActivated);
      if (node != nullptr && !node->isThread && node->children.empty())
        m_Page = Page::Timeline;
    }
  }

  // ------------------------------------------------------------------------------------------------ GPU passes

  void ViewerApp::DrawGpuPage(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const RangeStats& stats = s.Selection();
    const double frameCount = static_cast<double>(std::max<std::size_t>(stats.frames, 1));

    if (stats.gpu.empty())
    {
      if ((s.selFirst != 0 || s.selLast + 1 < s.FrameCount()) && !s.Whole().gpu.empty())
      {
        EmptyState(rect, "No GPU passes in this selection", "Other frames have GPU timings. Select a different range in the ribbon or show all frames.");
        float bx = rect.x + rect.width * 0.5f - 65.0f;
        if (ToolButton(bx, rect.y + rect.height * 0.42f + 68.0f, "Show all frames", plUiButtonStyle::Primary))
          SelectFrames(0, s.FrameCount() - 1);
      }
      else
        EmptyState(rect, "No GPU timing in these frames", "GPU results may arrive a few frames late. To record them, use the D3D12 or Vulkan helper, or report timestamp queries with plp_gpu_pass.");
      return;
    }

    double total = 0;
    for (const GpuRow& row : stats.gpu)
      total += row.totalMs;
    total /= frameCount;

    // --- where the GPU frame goes: one block per pass, in time order of the first frame ---
    const float x = rect.x + kPad;
    const float w = rect.width - kPad * 2.0f;
    float y = rect.y + 12.0f;
    Text(plUiRect(x, y, w, 18.0f), "GPU busy " + FmtMs(stats.gpuMs) + "   \xC2\xB7   Pass sum " + FmtMs(total) + " per frame", 13.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    Text(plUiRect(x, y, w, 18.0f), "Budget " + FmtMs(s.BudgetMs()), 12.0f, T.m_TextFaint, plUiTextHAlign::Right);
    y += 26.0f;
    const plUiRect bar(x, y, w, 26.0f);
    b.AddRect(bar, T.m_Surface, 3.0f);
    b.PushClip(bar);
    {
      const double full = std::max(s.BudgetMs(), total * 1.02);
      float bx = bar.x;
      for (const GpuRow& row : stats.gpu)
      {
        const float bw = static_cast<float>(row.totalMs / frameCount / full) * bar.width;
        const plUiRect r(bx, bar.y, std::max(bw - 1.0f, 1.0f), bar.height);
        bx += bw;
        bool hovered = false;
        const auto id = (static_cast<std::uint64_t>(row.queue) << 32) | row.nameId;
        if (m_Ui.ButtonBehavior(m_Ui.GetId(0x6B000000ull + id), r, &hovered))
          SelectScope(row.nameId, row.queue);
        const bool selected = s.MatchesGpu(row.nameId, row.queue);
        b.AddRect(r, selected ? T.m_Accent : hovered ? Color(118, 118, 126, 255) : NameShade(row.nameId));
        if (r.width > 44.0f)
        {
          const plUiFontSlot font = selected ? plUiFontSlot::SemiBold : plUiFontSlot::Body;
          const std::string_view name = s.Name(row.nameId);
          plUiString label;
          m_Ui.ElideText(font, plUiStringView(name.data(), static_cast<std::uint32_t>(name.size())), 12.0f, r.width - 12.0f, label);
          m_Ui.Label(font, plUiRect(r.x + 6.0f, r.y, r.width - 8.0f, r.height), label, 12.0f, selected ? T.m_OnAccent : T.m_Text);
        }
        if (hovered)
          HoverCard(s.Name(row.nameId), std::string(pprf::ToString(row.queue)) + "  \xC2\xB7  " + FmtMs(row.totalMs / frameCount) + " per frame", "Pass times can overlap across queues.");
      }
      const float budgetX = bar.x + static_cast<float>(s.BudgetMs() / full) * bar.width;
      b.AddRect(plUiRect(budgetX - 1.0f, bar.y, 1.0f, bar.height), T.m_Text);
    }
    b.PopClip();
    y += 40.0f;

    static const plUiTableColumn kColumns[] = {
      {"PASS", 150.0f, 110.0f, plUiTextHAlign::Left, true, true},
      {"QUEUE", 92.0f, 76.0f, plUiTextHAlign::Left, true, false},
      {"GPU TIME / FRAME", 120.0f, 80.0f, plUiTextHAlign::Right, true, false},
      {"95% BELOW", 92.0f, 70.0f, plUiTextHAlign::Right, true, false},
      {"LONGEST", 84.0f, 60.0f, plUiTextHAlign::Right, true, false},
      {"DRAWS", 72.0f, 50.0f, plUiTextHAlign::Right, true, false},
      {"DISPATCHES", 90.0f, 60.0f, plUiTextHAlign::Right, true, false},
      {"BARRIERS", 80.0f, 56.0f, plUiTextHAlign::Right, true, false},
      {"CPU TO RECORD", 112.0f, 70.0f, plUiTextHAlign::Right, true, false},
    };

    m_GpuOrder.resize(stats.gpu.size());
    for (std::uint32_t i = 0; i < m_GpuOrder.size(); ++i)
      m_GpuOrder[i] = i;
    const std::int32_t column = m_GpuTable.m_Header.m_iSortColumn;
    const bool ascending = m_GpuTable.m_Header.m_bSortAscending;
    if (column >= 0)
    {
      std::stable_sort(m_GpuOrder.begin(), m_GpuOrder.end(), [&](std::uint32_t ia, std::uint32_t ib)
        {
          const GpuRow& a = stats.gpu[ascending ? ia : ib];
          const GpuRow& c = stats.gpu[ascending ? ib : ia];
          switch (column)
          {
            case 0: return s.Name(a.nameId) < s.Name(c.nameId);
            case 1: return a.queue < c.queue;
            case 3: return a.p95Ms < c.p95Ms;
            case 4: return a.maxMs < c.maxMs;
            case 5: return a.draws < c.draws;
            case 6: return a.dispatches < c.dispatches;
            case 7: return a.barriers < c.barriers;
            case 8: return a.cpuRecordMs < c.cpuRecordMs;
            default: return a.totalMs < c.totalMs;
          } });
    }

    std::uint32_t selectedRow = plUiInvalidIndex;
    for (std::uint32_t r = 0; r < m_GpuOrder.size(); ++r)
    {
      const auto& row = stats.gpu[m_GpuOrder[r]];
      if (s.MatchesGpu(row.nameId, row.queue))
        selectedRow = r;
    }
    SyncSelection(m_GpuTable, selectedRow);

    const auto perFrame = [&](std::uint64_t n) { return FmtCount(static_cast<std::uint64_t>(static_cast<double>(n) / frameCount + 0.5)); };
    const plUiTableResult result = plUiTable::Draw(m_Ui, m_Ui.GetId("GpuTable"), plUiRect(x, y, w, rect.y + rect.height - y - kPad), std::span(kColumns), static_cast<std::uint32_t>(m_GpuOrder.size()), m_GpuTable,
      [&](std::uint32_t r, std::uint32_t col, const plUiRect&, plUiTableCellContext& ctx)
      {
        const GpuRow& row = stats.gpu[m_GpuOrder[r]];
        switch (col)
        {
          case 0: ctx.Text(SV(s.Name(row.nameId))); break;
          case 1: ctx.Text(pprf::ToString(row.queue)); break;
          case 2: ctx.Text(SV(FmtMs(row.totalMs / frameCount))); break;
          case 3: ctx.Text(SV(FmtMs(row.p95Ms))); break;
          case 4: ctx.TextDim(SV(FmtMs(row.maxMs))); break;
          case 5: ctx.TextDim(SV(perFrame(row.draws))); break;
          case 6: ctx.TextDim(SV(perFrame(row.dispatches))); break;
          case 7: ctx.TextDim(SV(perFrame(row.barriers))); break;
          default: ctx.TextDim(SV(FmtMs(row.cpuRecordMs / frameCount))); break;
        }
      },
      PageTableStyle());
    if (result.m_bSelectionChanged)
    {
      const std::uint32_t picked = FirstSelected(m_GpuTable);
      if (picked < m_GpuOrder.size())
      {
        const auto& row = stats.gpu[m_GpuOrder[picked]];
        SelectScope(row.nameId, row.queue);
      }
      else
        SelectScope(0);
    }
  }

  // ------------------------------------------------------------------------------------------------ Samples

  void ViewerApp::DrawSamplesPage(const plUiRect& rect)
  {
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const pprf::Capture& cap = s.cap;

    static const char* const kModes[] = {"Hot functions", "Hot objects"};
    const float x = rect.x + kPad;
    m_Ui.Segmented(m_Ui.GetId("SamplesMode"), plUiRect(x, rect.y + 10.0f, 250.0f, 28.0f), std::span(kModes), m_uiSamplesMode);

    // One frame holds too few samples to mean anything, so a single selected frame shows the whole capture.
    const bool whole = s.SelectedFrames() < 2;
    const std::size_t first = whole ? 0 : s.selFirst;
    const std::size_t last = whole ? s.FrameCount() - 1 : s.selLast;
    Text(plUiRect(x + 262.0f, rect.y + 10.0f, rect.width - 280.0f, 28.0f), whole ? "Showing the whole capture. Select a range of frames in the ribbon to narrow it." : "Showing the " + FmtCount(last - first + 1) + " selected frames.", 12.0f, T.m_TextFaint);

    struct Row
    {
      std::string label;
      std::string detail;
      std::uint64_t a = 0; ///< own samples, or calls
      std::uint64_t b = 0; ///< samples anywhere on the stack
      double ms = 0;
      double maxMs = 0;
    };
    // rebuilt only when the data, the frames or the mode change
    static struct
    {
      const Session* session = nullptr;
      std::uint64_t version = 0;
      std::size_t first = 0, last = 0;
      std::uint32_t mode = 99;
      std::vector<Row> rows;
      std::uint64_t total = 0;
    } cache;

    if (cache.session != &s || cache.version != s.version || cache.first != first || cache.last != last || cache.mode != m_uiSamplesMode)
    {
      cache.session = &s;
      cache.version = s.version;
      cache.first = first;
      cache.last = last;
      cache.mode = m_uiSamplesMode;
      cache.rows.clear();
      cache.total = 0;

      if (m_uiSamplesMode == 0)
      {
        // a function is keyed by its name when the address has one, so every address inside it counts together
        struct Counts
        {
          std::uint64_t address = 0;
          std::uint64_t self = 0;
          std::uint64_t total = 0;
          std::uint64_t seenSample = 0;
        };
        std::unordered_map<std::uint64_t, Counts> functions;
        const auto keyOf = [&](std::uint64_t address)
        {
          const pprf::Symbol* symbol = cap.FindSymbol(address);
          return symbol != nullptr && symbol->functionId != 0 ? 0x8000000000000000ull | symbol->functionId : address;
        };
        for (std::size_t slot = first; slot <= last; ++slot)
        {
          for (const pprf::SamplesPacket& p : s.Frames()[slot].samples)
          {
            for (const pprf::Sample& sample : p.samples)
            {
              const pprf::StackEntry* stack = cap.FindStack(sample.stackId);
              if (stack == nullptr || stack->addresses.empty())
                continue;
              ++cache.total;
              for (std::size_t i = 0; i < stack->addresses.size(); ++i)
              {
                Counts& c = functions[keyOf(stack->addresses[i])];
                c.address = stack->addresses[i];
                c.self += i == 0 ? 1 : 0;
                if (c.seenSample != cache.total) // recursion counts once per sample
                {
                  c.seenSample = cache.total;
                  ++c.total;
                }
              }
            }
          }
        }
        for (const auto& [key, c] : functions)
        {
          Row row;
          row.label = SymbolLabel(c.address, false);
          if (const pprf::Symbol* symbol = cap.FindSymbol(c.address); symbol != nullptr && symbol->fileId != 0)
            row.detail = std::string(cap.GetString(symbol->fileId)) + (symbol->line != 0 ? ":" + std::to_string(symbol->line) : std::string());
          else
            row.detail = "no symbols";
          row.a = c.self;
          row.b = c.total;
          cache.rows.push_back(std::move(row));
        }
        std::sort(cache.rows.begin(), cache.rows.end(), [](const Row& a, const Row& c) { return a.a != c.a ? a.a > c.a : a.b > c.b; });
      }
      else
      {
        struct ObjectTime
        {
          std::uint64_t calls = 0;
          double ms = 0;
          double maxMs = 0;
          std::uint32_t nameId = 0;
        };
        std::unordered_map<std::uint64_t, ObjectTime> objects; // object id and scope name
        for (std::size_t slot = first; slot <= last; ++slot)
        {
          for (const pprf::ScopesPacket& p : s.Frames()[slot].threadScopes)
          {
            for (const pprf::Scope& sc : p.scopes)
            {
              if ((sc.flags & pprf::ScopeFlags::Deep) == 0 || sc.objectId == 0)
                continue;
              ObjectTime& o = objects[(static_cast<std::uint64_t>(sc.objectId) << 32) | sc.nameId];
              ++o.calls;
              o.ms += sc.durationUs / 1000.0;
              o.maxMs = std::max(o.maxMs, sc.durationUs / 1000.0);
              o.nameId = sc.nameId;
            }
          }
        }
        for (const auto& [key, o] : objects)
        {
          const std::uint32_t objectId = static_cast<std::uint32_t>(key >> 32);
          const pprf::Object* object = cap.FindObject(objectId);
          Row row;
          row.label = object != nullptr ? std::string(cap.GetString(object->nameId)) : "Object #" + std::to_string(objectId);
          row.detail = std::string(cap.GetString(o.nameId));
          row.a = o.calls;
          row.ms = o.ms;
          row.maxMs = o.maxMs;
          cache.rows.push_back(std::move(row));
        }
        std::sort(cache.rows.begin(), cache.rows.end(), [](const Row& a, const Row& c) { return a.ms > c.ms; });
      }
    }

    const plUiRect body(x, rect.y + kToolbar, rect.width - kPad * 2.0f, rect.height - kToolbar - kPad);
    if (cache.rows.empty())
    {
      if (m_uiSamplesMode == 0)
        EmptyState(body, "No samples in these frames", "Samples show where the CPU was, down to single functions, without adding scopes. To fill this page, the application needs a sampler that sends call stacks at the Deep detail level.");
      else
        EmptyState(body, "No per-object timing in these frames", "At the Deep detail level, scopes can say which object they worked on, such as one physics body or one script. To fill this page, the application needs to tag its scopes with object ids.");
      return;
    }

    if (m_uiSamplesMode == 0)
    {
      static const plUiTableColumn kColumns[] = {
        {"FUNCTION", 240.0f, 140.0f, plUiTextHAlign::Left, false, true},
        {"SOURCE", 170.0f, 90.0f, plUiTextHAlign::Left, false, false},
        {"IN ITS OWN CODE", 170.0f, 110.0f, plUiTextHAlign::Left, false, false},
        {"WITH WHAT IT CALLS", 170.0f, 110.0f, plUiTextHAlign::Left, false, false},
        {"SAMPLES", 80.0f, 56.0f, plUiTextHAlign::Right, false, false},
      };
      const double total = static_cast<double>(std::max<std::uint64_t>(cache.total, 1));
      plUiTable::Draw(m_Ui, m_Ui.GetId("SamplesTable"), body, std::span(kColumns), static_cast<std::uint32_t>(cache.rows.size()), m_SamplesTable,
        [&](std::uint32_t r, std::uint32_t col, const plUiRect&, plUiTableCellContext& ctx)
        {
          const Row& row = cache.rows[r];
          switch (col)
          {
            case 0: ctx.Text(SV(row.label)); break;
            case 1: ctx.Text(SV(row.detail), row.detail == "no symbols" ? T.m_Warning : T.m_TextDim); break;
            case 2: ShareCell(ctx, static_cast<double>(row.a) / total, T.m_Accent); break;
            case 3: ShareCell(ctx, static_cast<double>(row.b) / total, T.m_TextDim); break;
            default: ctx.TextDim(SV(FmtCount(row.a))); break;
          }
        },
        PageTableStyle());
    }
    else
    {
      static const plUiTableColumn kColumns[] = {
        {"OBJECT", 220.0f, 120.0f, plUiTextHAlign::Left, false, true},
        {"SCOPE", 180.0f, 100.0f, plUiTextHAlign::Left, false, false},
        {"CALLS", 70.0f, 56.0f, plUiTextHAlign::Right, false, false},
        {"TOTAL TIME", 96.0f, 70.0f, plUiTextHAlign::Right, false, false},
        {"LONGEST CALL", 104.0f, 70.0f, plUiTextHAlign::Right, false, false},
        {"SHARE", 160.0f, 110.0f, plUiTextHAlign::Left, false, false},
      };
      double sum = 0;
      for (const Row& row : cache.rows)
        sum += row.ms;
      plUiTable::Draw(m_Ui, m_Ui.GetId("ObjectsTable"), body, std::span(kColumns), static_cast<std::uint32_t>(cache.rows.size()), m_SamplesTable,
        [&](std::uint32_t r, std::uint32_t col, const plUiRect&, plUiTableCellContext& ctx)
        {
          const Row& row = cache.rows[r];
          switch (col)
          {
            case 0: ctx.Text(SV(row.label)); break;
            case 1: ctx.TextDim(SV(row.detail)); break;
            case 2: ctx.TextDim(SV(FmtCount(row.a))); break;
            case 3: ctx.Text(SV(FmtMs(row.ms))); break;
            case 4: ctx.TextDim(SV(FmtMs(row.maxMs))); break;
            default: ShareCell(ctx, row.ms / std::max(sum, 1e-9), T.m_Accent); break;
          }
        },
        PageTableStyle());
    }
  }

  // ------------------------------------------------------------------------------------------------ Markers

  void ViewerApp::DrawMarkersPage(const plUiRect& rect)
  {
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const auto& markers = s.cap.GetMarkers();

    if (markers.empty())
    {
      EmptyState(rect, "No markers", "Markers are notes the application leaves in the capture, such as a level load or a garbage collection. Bookmarks you add while connected appear here too.");
      return;
    }

    // filter chips: every category that occurs, with its count
    constexpr int kCategories = 9;
    std::uint32_t counts[kCategories] = {};
    for (const pprf::Marker& m : markers)
      ++counts[static_cast<int>(m.category) % kCategories];

    std::string countText[kCategories + 1];
    plUiSmallArray<plUiChip, 10> chips;
    plUiSmallArray<std::uint32_t, 10> chipFilter;
    countText[0] = FmtCount(markers.size());
    plUiChip all;
    all.m_sLabel = "All";
    all.m_sCount = SV(countText[0]);
    all.m_bSelected = m_uiMarkerFilter == 0;
    chips.push_back(all);
    chipFilter.push_back(0);
    for (int c = 0; c < kCategories; ++c)
    {
      if (counts[c] == 0)
        continue;
      countText[c + 1] = FmtCount(counts[c]);
      plUiChip chip;
      chip.m_sLabel = pprf::ToString(static_cast<pprf::MarkerCategory>(c));
      chip.m_sCount = SV(countText[c + 1]);
      chip.m_bSelected = m_uiMarkerFilter == static_cast<std::uint32_t>(c) + 1;
      chips.push_back(chip);
      chipFilter.push_back(static_cast<std::uint32_t>(c) + 1);
    }
    std::uint32_t clicked = plUiInvalidIndex;
    const float chipsH = m_Ui.ChipList(m_Ui.GetId("MarkerChips"), plUiRect(rect.x + kPad, rect.y + 12.0f, rect.width - kPad * 2.0f, 28.0f), plUiSpan<const plUiChip>(chips.data(), chips.size()), &clicked);
    if (clicked != plUiInvalidIndex)
      m_uiMarkerFilter = chipFilter[clicked];

    std::vector<std::uint32_t> order;
    for (std::uint32_t i = 0; i < markers.size(); ++i)
    {
      if (m_uiMarkerFilter == 0 || static_cast<std::uint32_t>(markers[i].category) + 1 == m_uiMarkerFilter)
        order.push_back(i);
    }

    static const plUiTableColumn kColumns[] = {
      {"FRAME", 80.0f, 56.0f, plUiTextHAlign::Left, false, false},
      {"AT", 90.0f, 60.0f, plUiTextHAlign::Right, false, false},
      {"KIND", 120.0f, 80.0f, plUiTextHAlign::Left, false, false},
      {"MARKER", 360.0f, 140.0f, plUiTextHAlign::Left, false, true},
      {"FRAME TIME", 100.0f, 70.0f, plUiTextHAlign::Right, false, false},
    };
    const double startUs = static_cast<double>(s.FrameBeginUs(0));
    const double budget = s.BudgetMs();
    const float top = rect.y + 12.0f + chipsH + 10.0f;
    const plUiTableResult result = plUiTable::Draw(m_Ui, m_Ui.GetId("MarkersTable"), plUiRect(rect.x + kPad, top, rect.width - kPad * 2.0f, rect.y + rect.height - top - kPad), std::span(kColumns), static_cast<std::uint32_t>(order.size()), m_MarkersTable,
      [&](std::uint32_t r, std::uint32_t col, const plUiRect&, plUiTableCellContext& ctx)
      {
        const pprf::Marker& m = markers[order[r]];
        const std::size_t slot = s.SlotOfFrame(m.frameIndex);
        switch (col)
        {
          case 0: ctx.Text(SV(FmtCount(m.frameIndex))); break;
          case 1: ctx.TextDim(SV(FmtSeconds((static_cast<double>(m.timeUs) - startUs) / 1'000'000.0))); break;
          case 2: ctx.Badge(pprf::ToString(m.category), m.category == pprf::MarkerCategory::User ? T.m_Accent : T.m_TextDim); break;
          case 3: ctx.Text(SV(s.Name(m.textId))); break;
          default:
            if (slot != static_cast<std::size_t>(-1))
              ctx.Text(SV(FmtMs(s.FrameMs(slot))), s.FrameMs(slot) > budget ? T.m_Error : T.m_TextDim);
            break;
        }
      },
      PageTableStyle());
    if (result.m_bSelectionChanged || result.m_uiActivatedRow != plUiInvalidIndex)
    {
      const std::uint32_t picked = result.m_uiActivatedRow != plUiInvalidIndex ? result.m_uiActivatedRow : FirstSelected(m_MarkersTable);
      if (picked < order.size())
      {
        const std::size_t slot = s.SlotOfFrame(markers[order[picked]].frameIndex);
        if (slot != static_cast<std::size_t>(-1))
          SelectFrames(slot, slot);
        if (result.m_uiActivatedRow != plUiInvalidIndex)
          m_Page = Page::Timeline;
      }
    }
  }

  // ------------------------------------------------------------------------------------------------ Hitches

  void ViewerApp::DrawHitchesPage(const plUiRect& rect)
  {
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const std::vector<HitchRow>& hitches = s.Hitches();
    const double budget = s.BudgetMs();

    if (hitches.empty())
    {
      EmptyState(rect, "No hitches", "No frame took more than twice the budget of " + FmtMs(budget) + ". Lower the budget in the ribbon to be stricter.");
      return;
    }

    const float x = rect.x + kPad;
    const float w = rect.width - kPad * 2.0f;
    Text(plUiRect(x, rect.y + 12.0f, w, 18.0f), FmtCount(hitches.size()) + (hitches.size() == 1 ? " frame" : " frames") + " stalled", 13.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    Text(plUiRect(x, rect.y + 12.0f, w, 18.0f), "The culprits are the main thread's scopes that ran longest beyond their usual time. Double-click a row to open its frame.", 12.0f, T.m_TextFaint, plUiTextHAlign::Right);

    // the stall stack of the selected hitch sits under the table
    const HitchRow* selected = nullptr;
    std::uint32_t selectedRow = plUiInvalidIndex;
    for (std::uint32_t r = 0; r < hitches.size(); ++r)
    {
      if (hitches[r].slot == s.selFirst && s.selFirst == s.selLast)
      {
        selected = &hitches[r];
        selectedRow = r;
      }
    }
    SyncSelection(m_HitchesTable, selectedRow);
    const pprf::StackEntry* stack = selected != nullptr && selected->stallStackId != 0 ? s.cap.FindStack(selected->stallStackId) : nullptr;
    const float stackH = stack != nullptr ? plUiMath::Min(34.0f + 20.0f * static_cast<float>(stack->addresses.size()), rect.height * 0.4f) : 0.0f;

    static const plUiTableColumn kColumns[] = {
      {"FRAME", 70.0f, 56.0f, plUiTextHAlign::Left, false, false},
      {"TOOK", 140.0f, 100.0f, plUiTextHAlign::Left, false, false},
      {"BIGGEST CULPRIT", 240.0f, 130.0f, plUiTextHAlign::Left, false, true},
      {"SECOND", 210.0f, 110.0f, plUiTextHAlign::Left, false, true},
      {"THIRD", 190.0f, 100.0f, plUiTextHAlign::Left, false, true},
    };
    float longest = 1.0f;
    for (const HitchRow& h : hitches)
      longest = std::max(longest, h.frameMs);

    const float top = rect.y + 42.0f;
    plUiTableStyle style = PageTableStyle();
    style.m_fRowHeight = 30.0f;
    const plUiTableResult result = plUiTable::Draw(m_Ui, m_Ui.GetId("HitchesTable"), plUiRect(x, top, w, rect.y + rect.height - top - kPad - stackH), std::span(kColumns), static_cast<std::uint32_t>(hitches.size()), m_HitchesTable,
      [&](std::uint32_t r, std::uint32_t col, const plUiRect& cell, plUiTableCellContext& ctx)
      {
        const HitchRow& h = hitches[r];
        if (col == 0)
          ctx.Text(SV(FmtCount(h.frameIndex)));
        else if (col == 1)
        {
          // the bar shows the frame against the longest hitch; the tick is the budget
          const plUiRect content = ctx.GetContentRect();
          const float barW = content.width - 64.0f;
          const float cy = content.y + content.height * 0.5f;
          ctx.GetBuilder().AddRect(plUiRect(content.x, cy - 3.0f, barW * h.frameMs / longest, 6.0f), T.m_Error, 3.0f);
          ctx.GetBuilder().AddRect(plUiRect(content.x + barW * static_cast<float>(budget) / longest, cy - 6.0f, 1.0f, 12.0f), T.m_Text);
          m_Ui.Label(plUiFontSlot::Body, plUiRect(content.x + barW + 6.0f, content.y, 58.0f, content.height), SV(FmtMs(h.frameMs)), 12.5f, T.m_Text);
          PLUI_IGNORE_UNUSED(cell);
        }
        else
        {
          const HitchCulprit& c = h.culprits[col - 2];
          if (c.nameId == 0)
            return;
          const std::string text = std::string(s.Name(c.nameId)) + "  " + FmtMs(c.ms) + (c.medianMs > 0.0f ? " (usually " + FmtMs(c.medianMs) + ")" : std::string(" (not in other frames)"));
          ctx.Text(SV(text), col == 2 ? T.m_Text : T.m_TextDim);
        }
      },
      style);
    if (result.m_bSelectionChanged || result.m_uiActivatedRow != plUiInvalidIndex)
    {
      const std::uint32_t picked = result.m_uiActivatedRow != plUiInvalidIndex ? result.m_uiActivatedRow : FirstSelected(m_HitchesTable);
      if (picked < hitches.size())
      {
        SelectFrames(hitches[picked].slot, hitches[picked].slot);
        if (hitches[picked].culprits[0].nameId != 0)
          SelectScope(hitches[picked].culprits[0].nameId);
        if (result.m_uiActivatedRow != plUiInvalidIndex)
          m_Page = Page::Timeline;
      }
    }

    if (stack != nullptr)
    {
      const plUiRect panel(x, rect.y + rect.height - kPad - stackH + 8.0f, w, stackH - 8.0f);
      Panel(panel);
      Text(plUiRect(panel.x + 12.0f, panel.y + 6.0f, panel.width, 18.0f), "WHERE THE MAIN THREAD WAS STUCK IN FRAME " + FmtCount(selected->frameIndex), 10.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      m_Ui.GetBuilder().PushClip(panel);
      float ly = panel.y + 28.0f;
      for (std::size_t i = 0; i < stack->addresses.size(); ++i)
      {
        Mono(plUiRect(panel.x + 12.0f, ly, panel.width - 24.0f, 20.0f), SymbolLabel(stack->addresses[i], true), 12.0f, i == 0 ? T.m_Text : T.m_TextDim);
        ly += 20.0f;
      }
      m_Ui.GetBuilder().PopClip();
    }
  }

  // ------------------------------------------------------------------------------------------------ Leaks

  void ViewerApp::DrawLeaksPage(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const bool connected = s.State() == LiveState::Connected;
    const float x = rect.x + kPad;
    const float w = rect.width - kPad * 2.0f;

    // while connected, the application can be asked to hunt
    float right = rect.x + rect.width - kPad;
    const std::string whyLeaks = connected ? s.WhyUnsupported(LiveControl::LeakCycle) : std::string();
    if (connected)
    {
      const float top = rect.y + 10.0f;
      const float before = right;
      if (ToolButtonRight(right, top, "Run 4 cycles", plUiButtonStyle::Primary, !whyLeaks.empty()))
      {
        s.LeakCycle(4);
        Toast("Asked the application to play and stop four times. The report arrives when it is done.");
      }
      m_Ui.SetTooltip("The application repeats play and stop and reports what grew every time.");
      ExplainDisabled(LastToolButtonRight(before, right, top), "LeakCycleWhy", whyLeaks);
      const float beforeMark = right;
      const std::string whyMark = s.WhyUnsupported(LiveControl::LeakMark);
      if (ToolButtonRight(right, top, "Mark", plUiButtonStyle::Secondary, !whyMark.empty()))
      {
        s.LeakMark("Mark");
        Toast("Marked. What is allocated now is the baseline for the next report.");
      }
      ExplainDisabled(LastToolButtonRight(beforeMark, right, top), "LeakMarkWhy", whyMark);
    }

    if (s.cap.GetLeakReports().empty())
    {
      const char* body = !connected ? "A leak report lists what kept growing while the application repeated the same thing, such as play and stop. Connect to a running application to make one."
        : whyLeaks.empty() ? "Press Run 4 cycles: the application repeats play and stop and reports what kept growing."
        : "To make a leak report, the application needs to track its allocations, honour leak marks and cycles, and send a LeakReport packet.";
      EmptyState(plUiRect(rect.x, rect.y + 40.0f, rect.width, rect.height - 40.0f), "No leak report", body);
      return;
    }

    const pprf::LeakReport& report = s.cap.GetLeakReports().back();
    constexpr int kVerdicts = 5;
    std::uint32_t counts[kVerdicts] = {};
    for (const pprf::LeakRow& row : report.rows)
      ++counts[static_cast<int>(row.verdict) % kVerdicts];

    std::string countText[kVerdicts + 1];
    plUiChip chips[kVerdicts + 1];
    countText[0] = FmtCount(report.rows.size());
    chips[0].m_sLabel = "All";
    chips[0].m_sCount = SV(countText[0]);
    chips[0].m_bSelected = m_uiLeakFilter == 0;
    for (int v = 0; v < kVerdicts; ++v)
    {
      countText[v + 1] = FmtCount(counts[v]);
      chips[v + 1].m_sLabel = VerdictName(static_cast<pprf::LeakVerdict>(v));
      chips[v + 1].m_sCount = SV(countText[v + 1]);
      chips[v + 1].m_bSelected = m_uiLeakFilter == static_cast<std::uint32_t>(v) + 1;
    }
    std::uint32_t clicked = plUiInvalidIndex;
    const float chipsH = m_Ui.ChipList(m_Ui.GetId("LeakChips"), plUiRect(x, rect.y + 12.0f, right - x, 28.0f), std::span(chips), &clicked);
    if (clicked != plUiInvalidIndex)
    {
      m_uiLeakFilter = clicked;
      m_uiLeakSelected = plUiInvalidIndex;
    }

    std::vector<std::uint32_t> order;
    for (std::uint32_t i = 0; i < report.rows.size(); ++i)
    {
      if (m_uiLeakFilter == 0 || static_cast<std::uint32_t>(report.rows[i].verdict) + 1 == m_uiLeakFilter)
        order.push_back(i);
    }
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t c) { return static_cast<int>(report.rows[a].verdict) < static_cast<int>(report.rows[c].verdict); });

    const pprf::LeakRow* selected = m_uiLeakSelected < report.rows.size() ? &report.rows[m_uiLeakSelected] : nullptr;
    const pprf::StackEntry* stack = selected != nullptr && selected->stackId != 0 ? s.cap.FindStack(selected->stackId) : nullptr;
    const float stackH = selected != nullptr ? plUiMath::Min(58.0f + 20.0f * static_cast<float>(stack != nullptr ? stack->addresses.size() : 1), rect.height * 0.42f) : 0.0f;
    std::uint32_t selectedRow = plUiInvalidIndex;
    for (std::uint32_t r = 0; r < order.size(); ++r)
    {
      if (order[r] == m_uiLeakSelected)
        selectedRow = r;
    }
    SyncSelection(m_LeaksTable, selectedRow);

    static const plUiTableColumn kColumns[] = {
      {"VERDICT", 120.0f, 100.0f, plUiTextHAlign::Left, false, false},
      {"WHAT", 180.0f, 120.0f, plUiTextHAlign::Left, false, true},
      {"KIND", 112.0f, 80.0f, plUiTextHAlign::Left, false, false},
      {"ALLOCATOR", 96.0f, 70.0f, plUiTextHAlign::Left, false, false},
      {"ALIVE AFTER EACH CYCLE", 206.0f, 140.0f, plUiTextHAlign::Left, false, false},
      {"GROWTH", 70.0f, 56.0f, plUiTextHAlign::Right, false, false},
      {"MEMORY", 100.0f, 70.0f, plUiTextHAlign::Right, false, false},
    };
    const float top = rect.y + 12.0f + chipsH + 8.0f;
    Text(plUiRect(x, top, w, 16.0f), "After " + FmtCount(report.cycles) + " cycles: a leak grows every cycle, a cache grows and then levels off.", 12.0f, T.m_TextFaint);
    const plUiTableResult result = plUiTable::Draw(m_Ui, m_Ui.GetId("LeaksTable"), plUiRect(x, top + 24.0f, w, rect.y + rect.height - top - 24.0f - kPad - stackH), std::span(kColumns), static_cast<std::uint32_t>(order.size()), m_LeaksTable,
      [&](std::uint32_t r, std::uint32_t col, const plUiRect&, plUiTableCellContext& ctx)
      {
        const pprf::LeakRow& row = report.rows[order[r]];
        const bool leak = row.verdict == pprf::LeakVerdict::Leak;
        switch (col)
        {
          case 0: ctx.Badge(VerdictName(row.verdict), leak ? T.m_Error : row.verdict == pprf::LeakVerdict::Cache ? T.m_Warning : T.m_TextDim); break;
          case 1: ctx.Text(SV(s.Name(row.nameId))); break;
          case 2: ctx.TextDim(KindName(row.kind)); break;
          case 3: ctx.TextDim(SV(s.Name(row.allocatorNameId))); break;
          case 4:
          {
            // one bar per cycle, so growth reads as a staircase
            const plUiRect content = ctx.GetContentRect();
            std::uint32_t most = 1;
            for (const std::uint32_t c : row.counts)
              most = std::max(most, c);
            float bx = content.x;
            for (const std::uint32_t c : row.counts)
            {
              const float h = plUiMath::Max(2.0f, (content.height - 8.0f) * static_cast<float>(c) / static_cast<float>(most));
              ctx.GetBuilder().AddRect(plUiRect(bx, content.y + content.height - 4.0f - h, 12.0f, h), leak ? T.m_Error : Color(120, 120, 128, 255), 1.0f);
              bx += 15.0f;
            }
            std::string text;
            for (std::size_t i = 0; i < row.counts.size(); ++i)
              text += (i == 0 ? "" : ", ") + FmtCount(row.counts[i]);
            m_Ui.Label(plUiFontSlot::Mono, plUiRect(bx + 6.0f, content.y, content.x + content.width - bx - 6.0f, content.height), SV(text), 11.0f, T.m_TextDim);
            break;
          }
          case 5:
          {
            const std::int64_t growth = row.counts.empty() ? 0 : static_cast<std::int64_t>(row.counts.back()) - static_cast<std::int64_t>(row.counts.front());
            ctx.Text(SV((growth > 0 ? "+" : "") + std::to_string(growth)), growth > 0 && leak ? T.m_Error : T.m_TextDim);
            break;
          }
          default: ctx.TextDim(SV(FmtBytes(row.bytes.empty() ? 0 : row.bytes.back()))); break;
        }
      },
      PageTableStyle());
    if (result.m_bSelectionChanged)
    {
      const std::uint32_t picked = FirstSelected(m_LeaksTable);
      m_uiLeakSelected = picked < order.size() ? order[picked] : plUiInvalidIndex;
    }

    if (selected != nullptr)
    {
      const plUiRect panel(x, rect.y + rect.height - kPad - stackH + 8.0f, w, stackH - 8.0f);
      Panel(panel);
      Text(plUiRect(panel.x + 12.0f, panel.y + 6.0f, panel.width - 24.0f, 18.0f), "WHERE IT IS ALLOCATED", 10.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      Text(plUiRect(panel.x + 12.0f, panel.y + 6.0f, panel.width - 24.0f, 18.0f), std::string(s.Name(selected->nameId)) + " \xC2\xB7 " + VerdictName(selected->verdict), 12.0f, T.m_TextDim, plUiTextHAlign::Right);
      b.PushClip(panel);
      float ly = panel.y + 30.0f;
      if (stack == nullptr)
        Text(plUiRect(panel.x + 12.0f, ly, panel.width - 24.0f, 20.0f), "The report has no call stack for this row.", 12.5f, T.m_TextDim);
      else
      {
        for (std::size_t i = 0; i < stack->addresses.size(); ++i)
        {
          Mono(plUiRect(panel.x + 12.0f, ly, panel.width - 24.0f, 20.0f), SymbolLabel(stack->addresses[i], true), 12.0f, i == 0 ? T.m_Text : T.m_TextDim);
          ly += 20.0f;
        }
      }
      b.PopClip();
    }
  }
} // namespace ppv
