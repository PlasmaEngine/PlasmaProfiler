// The two strips every page shares: the frame ribbon (one bar per frame against the budget, where frames are picked) and
// the budget ledger (what the main thread spent the selected frames on).
#include <Viewer/ViewerApp.h>

#include <algorithm>

namespace ppv
{
  namespace
  {
    constexpr float kStatsWidth = 330.0f;
    constexpr std::size_t kLiveWindowFrames = 600;
    constexpr std::size_t kMinRibbonFrames = 30;
    const double kBudgetFps[] = {30.0, 60.0, 90.0, 120.0, 144.0};

    plStringView SV(std::string_view s)
    {
      return plStringView(s.data(), static_cast<plUInt32>(s.size()));
    }
  } // namespace

  void ViewerApp::RibbonWindow(std::size_t& out_first, std::size_t& out_count) const
  {
    const Session& s = *m_Session;
    const std::size_t n = s.FrameCount();
    const bool following = s.IsLive() && s.capturing && s.follow;

    if (m_uiRibbonCount == 0 || m_uiRibbonCount >= n)
    {
      out_count = following ? std::min(n, kLiveWindowFrames) : n;
      out_first = n - out_count;
    }
    else
    {
      out_count = m_uiRibbonCount;
      out_first = following ? n - out_count : std::min(m_uiRibbonFirst, n - out_count);
    }
  }

  void ViewerApp::DrawRibbon(const plRectFloat& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const plUiInputState& input = m_Ui.GetInput();

    b.AddRect(rect, T.m_Field);
    m_Ui.HLine(rect.x, rect.y + rect.height - 1.0f, rect.width, T.m_Line);

    const double budget = s.BudgetMs();
    const plRectFloat chart(12.0f, rect.y + 30.0f, rect.width - kStatsWidth - 24.0f, rect.height - 30.0f - 20.0f);
    std::size_t first = 0, count = 0;
    RibbonWindow(first, count);
    const std::size_t n = s.FrameCount();

    // --- header: title, budget control, hover read-out ---
    float hx = chart.x;
    const float hy = rect.y + 5.0f;
    Text(plRectFloat(hx, hy, 60.0f, 22.0f), "FRAMES", 11.0f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    hx += 62.0f;
    Text(plRectFloat(hx, hy, 50.0f, 22.0f), "Budget", 12.5f, T.m_TextDim);
    hx += TextWidth("Budget", 12.5f) + 8.0f;
    {
      std::string labels[7];
      labels[0] = "the app's " + FmtMs(s.AppBudgetMs());
      for (int i = 0; i < 5; ++i)
        labels[i + 1] = FmtMsPlain(1000.0 / kBudgetFps[i]) + " ms (" + std::to_string(static_cast<int>(kBudgetFps[i])) + " fps)";
      const bool custom = m_uiBudgetChoice == plInvalidIndex;
      labels[6] = custom ? FmtMs(s.budgetOverrideMs) + " (custom)" : std::string("Custom\xE2\x80\xA6");
      const char* items[7];
      for (int i = 0; i < 7; ++i)
        items[i] = labels[i].c_str();

      plUInt32 selected = custom ? 6 : m_uiBudgetChoice;
      const float w = m_Ui.MeasureTokenButton(items[selected]);
      if (m_Ui.TokenDropdown(m_Ui.GetId("Budget"), plRectFloat(hx, hy, w, 22.0f), plMakeArrayPtr(items), selected))
      {
        if (selected == 6)
          m_Actions.Trigger("view.budget");
        else
        {
          m_uiBudgetChoice = selected;
          s.budgetOverrideMs = selected == 0 ? 0.0 : 1000.0 / kBudgetFps[selected - 1];
        }
      }
      m_Ui.Tooltip(m_Ui.GetId("Budget"), "The frame time to measure against. Changing it only affects this viewer.");
      hx += w + 16.0f;
    }

    // --- bars ---
    b.AddRect(chart, T.m_Surface, 3.0f);
    // Twice the budget is the usual top. A capture that never gets near its budget is scaled to its own slowest frame
    // instead, or every bar would be a flat line along the bottom.
    const double slowest = s.Summary().maxMs;
    const bool budgetInView = slowest * 1.25 >= budget;
    const double scaleMax = budgetInView ? budget * 2.0 : std::max(slowest * 1.25, 0.001);
    const float plotH = chart.height - 3.0f;
    const auto yOf = [&](double ms) { return chart.y + chart.height - static_cast<float>(std::min(ms, scaleMax) / scaleMax) * plotH; };

    const std::size_t columns = std::max<std::size_t>(1, static_cast<std::size_t>(chart.width));
    const bool bucketed = count > columns;
    const float barW = bucketed ? 1.0f : std::min(chart.width / static_cast<float>(count), 14.0f);
    const float usedW = bucketed ? static_cast<float>(columns) : barW * static_cast<float>(count);
    const auto xOfSlot = [&](double slot) { return chart.x + static_cast<float>((slot - static_cast<double>(first)) / static_cast<double>(count)) * usedW; };
    const std::size_t drawn = bucketed ? columns : count;
    const float gap = barW >= 4.0f ? 1.0f : 0.0f;
    const Color barColor(104, 104, 112, 255);

    b.PushClip(chart);

    // selection band behind the bars
    const float selX0 = xOfSlot(static_cast<double>(s.selFirst));
    const float selX1 = std::max(xOfSlot(static_cast<double>(s.selLast + 1)), selX0 + 2.0f);
    if (s.selLast >= first && s.selFirst < first + count)
      b.AddRect(plRectFloat(selX0, chart.y, selX1 - selX0, chart.height), plUiTheme::Mix(T.m_Surface, T.m_Accent, 0.22f));

    std::vector<plVec2> gpuLine;
    for (std::size_t c = 0; c < drawn; ++c)
    {
      const std::size_t f0 = first + (bucketed ? c * count / columns : c);
      const std::size_t f1 = std::max(f0 + 1, first + (bucketed ? (c + 1) * count / columns : c + 1));
      double ms = 0, gpuMs = 0;
      for (std::size_t f = f0; f < f1 && f < n; ++f)
      {
        ms = std::max(ms, s.FrameMs(f));
        gpuMs = std::max(gpuMs, s.GpuMs(f));
      }
      const float x = chart.x + static_cast<float>(c) * barW;
      const float y = yOf(ms);
      const bool over = ms > budget;
      const bool selected = f0 <= s.selLast && f1 > s.selFirst;
      const Color color = over ? T.m_Error : selected ? Color(214, 214, 220, 255) : barColor;
      b.AddRect(plRectFloat(x, y, std::max(barW - gap, 1.0f), chart.y + chart.height - y), color);
      if (ms > scaleMax)
        b.AddRect(plRectFloat(x, chart.y, std::max(barW - gap, 1.0f), 2.0f), T.m_Text);
      if (gpuMs > 0)
        gpuLine.push_back(plVec2(x + barW * 0.5f, yOf(gpuMs)));
    }

    if (gpuLine.size() > 1)
      b.AddPolyline(plArrayPtr<const plVec2>(gpuLine.data(), static_cast<plUInt32>(gpuLine.size())), Color(226, 226, 232, 150), 1.0f);

    // budget line
    if (budgetInView)
    {
      const float y = plMath::Round(yOf(budget)) + 0.5f;
      const plVec2 line[] = {plVec2(chart.x, y), plVec2(chart.x + chart.width, y)};
      b.AddDashedPolyline(plMakeArrayPtr(line), T.m_Text, 1.0f, 5.0f, 4.0f);
    }

    // selection edges on top of the bars
    if (s.selLast >= first && s.selFirst < first + count)
    {
      b.AddRect(plRectFloat(selX0 - 1.0f, chart.y, 1.0f, chart.height), T.m_Accent);
      b.AddRect(plRectFloat(selX1, chart.y, 1.0f, chart.height), T.m_Accent);
    }
    b.PopClip();

    // markers under the bars
    for (const pprf::Marker& m : s.cap.GetMarkers())
    {
      const std::size_t slot = s.SlotOfFrame(m.frameIndex);
      if (slot == static_cast<std::size_t>(-1) || slot < first || slot >= first + count)
        continue;
      const float x = xOfSlot(static_cast<double>(slot) + 0.5);
      const plVec2 tri[] = {plVec2(x, chart.y + chart.height + 2.0f), plVec2(x + 3.5f, chart.y + chart.height + 8.0f), plVec2(x - 3.5f, chart.y + chart.height + 8.0f)};
      b.AddTriangles(plMakeArrayPtr(tri), m.category == pprf::MarkerCategory::User ? T.m_Accent : T.m_TextDim);
    }

    // --- interaction ---
    const plUiId id = m_Ui.GetId("Ribbon");
    bool hovered = false, held = false;
    m_Ui.ButtonBehavior(id, chart, &hovered, &held);
    const double frac = std::clamp((input.m_vMousePos.x - chart.x) / usedW, 0.0f, 1.0f);
    const std::size_t mouseSlot = std::min(first + static_cast<std::size_t>(frac * static_cast<double>(count)), n - 1);

    if (held)
    {
      if (input.m_bMousePressed)
        m_uiRibbonAnchor = input.m_Modifiers.m_bShift ? s.selFirst : mouseSlot;
      SelectFrames(std::min(m_uiRibbonAnchor, mouseSlot), std::max(m_uiRibbonAnchor, mouseSlot));
      if (input.m_bMousePressed && input.m_uiClickCount == 2)
        m_uiRibbonCount = 0; // a double-click shows the whole capture again
    }

    std::string readout;
    if (hovered || held)
    {
      const float x = xOfSlot(static_cast<double>(mouseSlot) + 0.5);
      b.AddRect(plRectFloat(x, chart.y, 1.0f, chart.height), Color(255, 255, 255, 70));
      const pprf::Frame& f = s.Frames()[mouseSlot].frame;
      readout = "Frame " + FmtCount(f.frameIndex) + " \xC2\xB7 " + FmtMs(f.cpuUs / 1000.0);
      if (f.gpuUs > 0)
        readout += " \xC2\xB7 GPU " + FmtMs(f.gpuUs / 1000.0);
      if ((f.flags & pprf::FrameFlags::Hitch) != 0)
        readout += " \xC2\xB7 hitch";

      // the wheel zooms the ribbon around the frame under the mouse
      if (input.m_vWheel.y != 0.0f && n > kMinRibbonFrames)
      {
        const double zoom = input.m_vWheel.y > 0.0f ? 0.75 : 1.0 / 0.75;
        const std::size_t newCount = std::clamp<std::size_t>(static_cast<std::size_t>(static_cast<double>(count) * zoom), kMinRibbonFrames, n);
        if (newCount >= n)
          m_uiRibbonCount = 0;
        else
        {
          const double anchor = static_cast<double>(first) + frac * static_cast<double>(count);
          const double newFirst = std::clamp(anchor - frac * static_cast<double>(newCount), 0.0, static_cast<double>(n - newCount));
          m_uiRibbonCount = newCount;
          m_uiRibbonFirst = static_cast<std::size_t>(newFirst);
        }
      }
    }
    else if (s.selFirst == s.selLast)
    {
      const pprf::Frame& f = s.Frames()[s.selFirst].frame;
      readout = "Selected: frame " + FmtCount(f.frameIndex) + " \xC2\xB7 " + FmtMs(f.cpuUs / 1000.0);
    }
    else
      readout = "Selected: " + FmtCount(s.SelectedFrames()) + " frames";
    Text(plRectFloat(hx, hy, chart.x + chart.width - hx, 22.0f), readout, 12.0f, T.m_TextDim, plUiTextHAlign::Right);

    // --- axis strip ---
    const float ay = chart.y + chart.height + 5.0f;
    Mono(plRectFloat(chart.x, ay, 120.0f, 14.0f), FmtCount(s.Frames()[first].frame.frameIndex), 10.5f, T.m_TextFaint);
    Mono(plRectFloat(chart.x + usedW - 120.0f, ay, 120.0f, 14.0f), FmtCount(s.Frames()[first + count - 1].frame.frameIndex), 10.5f, T.m_TextFaint, plUiTextHAlign::Right);
    if (count < n)
      Text(plRectFloat(chart.x + 130.0f, ay, usedW - 260.0f, 14.0f), "showing " + FmtCount(count) + " of " + FmtCount(n) + " frames \xC2\xB7 double-click for all", 10.5f, T.m_TextFaint, plUiTextHAlign::Center);
    // the budget's value, at the right end of its line
    if (budgetInView)
      Mono(plRectFloat(chart.x + chart.width - 90.0f, yOf(budget) - 15.0f, 86.0f, 14.0f), FmtMs(budget), 10.5f, T.m_Text, plUiTextHAlign::Right);
    else
      Mono(plRectFloat(chart.x + chart.width - 304.0f, chart.y + 3.0f, 300.0f, 14.0f), "top is " + FmtMs(scaleMax) + ", budget " + FmtMs(budget) + " is above", 10.5f, T.m_TextDim, plUiTextHAlign::Right);

    // --- statistics of the whole capture ---
    const FrameSummary& sum = s.Summary();
    const float sx = rect.x + rect.width - kStatsWidth;
    m_Ui.VLine(sx, rect.y + 10.0f, rect.height - 20.0f, T.m_Line);
    const float colW = (kStatsWidth - 28.0f) / 3.0f;
    const std::string over = sum.frames > 0 ? FmtPct(static_cast<double>(sum.overBudget) / static_cast<double>(sum.frames)) : std::string("0%");
    const std::string values[6] = {
      FmtMs(sum.medianMs),
      FmtMs(sum.p95Ms),
      FmtMs(sum.p99Ms),
      sum.avgMs > 0 ? std::to_string(static_cast<int>(1000.0 / sum.avgMs + 0.5)) + " fps" : std::string("-"),
      over + (sum.overBudget > 0 ? " (" + FmtCount(sum.overBudget) + ")" : std::string()),
      FmtCount(sum.hitches),
    };
    const char* const labels[6] = {"MEDIAN", "95% BELOW", "99% BELOW", "AVERAGE", "OVER BUDGET", "HITCHES"};
    for (int i = 0; i < 6; ++i)
    {
      const plRectFloat cell(sx + 16.0f + static_cast<float>(i % 3) * colW, rect.y + 14.0f + static_cast<float>(i / 3) * 46.0f, colW - 8.0f, 40.0f);
      Text(plRectFloat(cell.x, cell.y, cell.width, 14.0f), labels[i], 10.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      const bool bad = (i == 4 && sum.overBudget > 0) || (i == 5 && sum.hitches > 0) || (i < 3 && (i == 0 ? sum.medianMs : i == 1 ? sum.p95Ms : sum.p99Ms) > budget);
      Text(plRectFloat(cell.x, cell.y + 15.0f, cell.width, 22.0f), values[i], 15.0f, bad ? T.m_Error : T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    }
  }

  void ViewerApp::DrawLedger(const plRectFloat& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;

    b.AddRect(rect, T.m_Surface);
    m_Ui.HLine(rect.x, rect.y + rect.height - 1.0f, rect.width, T.m_Line);

    const RangeStats& stats = s.Selection();
    const double budget = s.BudgetMs();

    // what the bar is about
    const std::string title = s.selFirst == s.selLast ? "Frame " + FmtCount(s.Frames()[s.selFirst].frame.frameIndex) : FmtCount(s.SelectedFrames()) + " frames, average";
    Text(plRectFloat(12.0f, rect.y + 7.0f, 190.0f, 17.0f), title, 12.5f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    Text(plRectFloat(12.0f, rect.y + 24.0f, 190.0f, 16.0f), "Where the main thread's time went", 11.5f, T.m_TextFaint);

    double total = 0;
    for (const LedgerBlock& block : stats.ledger)
      total += block.ms;
    const double frameMs = std::max(total, stats.cpuMs);

    const float rightW = 196.0f;
    const plRectFloat bar(214.0f, rect.y + 10.0f, rect.width - 214.0f - rightW - 12.0f, 28.0f);
    const double full = std::max(budget * 1.3, frameMs * 1.04);
    const float px = bar.width / static_cast<float>(full);

    b.AddRect(bar, T.m_Field, 3.0f);
    b.PushClip(bar);
    float x = bar.x;
    for (const LedgerBlock& block : stats.ledger)
    {
      const float w = static_cast<float>(block.ms) * px;
      const plRectFloat r(x, bar.y, std::max(w - 1.0f, 1.0f), bar.height);
      x += w;
      const bool selected = block.nameId == s.selName;

      bool hovered = false;
      if (m_Ui.ButtonBehavior(m_Ui.GetId(0x4C000000ull + block.nameId), r, &hovered))
        SelectScope(block.nameId);
      const Color fill = selected ? T.m_Accent : hovered ? Color(118, 118, 126, 255) : NameShade(block.nameId);
      b.AddRect(r, fill);

      const std::string_view name = s.Name(block.nameId);
      if (r.width > 40.0f)
      {
        b.PushClip(plRectFloat(r.x + 5.0f, r.y, r.width - 9.0f, r.height));
        Text(plRectFloat(r.x + 6.0f, r.y, 400.0f, r.height), name, 12.0f, selected ? T.m_OnAccent : T.m_Text, plUiTextHAlign::Left, selected ? plUiFontSlot::SemiBold : plUiFontSlot::Body);
        b.PopClip();
      }
      if (hovered)
        HoverCard(name, FmtMs(block.ms) + " per frame \xC2\xB7 " + FmtPct(block.ms / budget) + " of the budget", "Click to inspect this scope");
    }

    // time over the budget
    const float budgetX = bar.x + static_cast<float>(budget) * px;
    if (frameMs > budget)
      b.AddRect(plRectFloat(budgetX, bar.y + bar.height - 3.0f, static_cast<float>(frameMs - budget) * px, 3.0f), T.m_Error);
    b.PopClip();

    b.AddRect(plRectFloat(budgetX - 0.5f, bar.y - 4.0f, 1.0f, bar.height + 8.0f), T.m_Text);

    const float tx = rect.width - rightW;
    const bool over = frameMs > budget;
    Text(plRectFloat(tx, rect.y + 7.0f, rightW - 12.0f, 17.0f), FmtMs(frameMs) + " of " + FmtMs(budget), 12.5f, over ? T.m_Error : T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    Text(plRectFloat(tx, rect.y + 24.0f, rightW - 12.0f, 16.0f), over ? FmtMs(frameMs - budget) + " over the budget" : FmtMs(budget - frameMs) + " to spare", 11.5f, over ? T.m_Error : T.m_TextFaint);
  }
} // namespace ppv
