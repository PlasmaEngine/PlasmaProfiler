// The pages built around charts: Counters, Memory and Compare, and the plot they share.
#include <Viewer/ViewerApp.h>
#include <pprf/MemoryAnalysis.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace ppv
{
  namespace
  {
    constexpr float kPad = 12.0f;
    // where DrawPlot puts its value axis: the counters page needs the same numbers to zoom around the mouse
    constexpr float kPlotLeft = 66.0f;
    constexpr float kPlotRight = 12.0f;
    constexpr float kPlotTop = 34.0f;
    const float kNaN = std::numeric_limits<float>::quiet_NaN();

    plUiStringView SV(std::string_view s)
    {
      return plUiStringView(s.data(), static_cast<std::uint32_t>(s.size()));
    }

    double NiceStep(double minimum)
    {
      const double power = std::pow(10.0, std::floor(std::log10(std::max(minimum, 1e-12))));
      const double f = minimum / power;
      return (f <= 1.0 ? 1.0 : f <= 2.0 ? 2.0 : f <= 5.0 ? 5.0 : 10.0) * power;
    }

    std::string FmtValue(double value, std::string_view unit)
    {
      if (value < 0)
      {
        return "-" + FmtValue(-value, unit);
      }
      if (unit == "bytes")
        return FmtBytes(static_cast<std::uint64_t>(std::max(value, 0.0)));
      if (unit == "ms")
        return FmtMs(value);
      char text[48];
      const double a = std::abs(value);
      if (a >= 1000.0 || value == std::floor(value))
        return FmtCount(static_cast<std::uint64_t>(std::max(value, 0.0) + 0.5));
      snprintf(text, sizeof(text), a >= 10.0 ? "%.1f" : "%.2f", value);
      return text;
    }

    struct DiffRow
    {
      std::string name;
      double baseMs = 0;
      double thisMs = 0;
      bool inBase = false;
      bool inThis = false;
      double Delta() const { return thisMs - baseMs; }
    };
  } // namespace

  // ------------------------------------------------------------------------------------------------ plot

  std::int64_t ViewerApp::DrawPlot(plUiId id, const plUiRect& rect, std::string_view title, const std::vector<PlotSeries>& series, std::size_t first, std::size_t count, std::string_view unit, bool bFromZero)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const plUiInputState& input = m_Ui.GetInput();

    b.AddRect(rect, T.m_Surface, plUiTheme::Slant(6.0f));
    Text(plUiRect(rect.x + 12.0f, rect.y + 6.0f, rect.width * 0.5f, 18.0f), title, 12.5f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);

    const plUiRect plot(rect.x + kPlotLeft, rect.y + kPlotTop, rect.width - kPlotLeft - kPlotRight, rect.height - kPlotTop - 10.0f);
    if (count == 0 || plot.height < 12.0f || plot.width < 20.0f)
      return -1;

    double lo = std::numeric_limits<double>::max();
    double hi = std::numeric_limits<double>::lowest();
    for (const PlotSeries& ps : series)
    {
      for (const float v : ps.values)
      {
        if (!std::isnan(v))
        {
          lo = std::min<double>(lo, v);
          hi = std::max<double>(hi, v);
        }
      }
    }
    if (lo > hi)
    {
      Text(plot, "No values in these frames", 12.0f, T.m_TextFaint, plUiTextHAlign::Center);
      return -1;
    }
    if (bFromZero)
    {
      lo = std::min(lo, 0.0);
      hi = std::max(hi, 0.0);
    }
    if (hi - lo < 1e-9)
      hi = lo + std::max(std::abs(lo) * 0.1, 1.0);
    // byte axes step in whole KB, MB or GB so the labels stay round
    double scale = 1.0;
    if (unit == "bytes")
    {
      while (scale < 1024.0 * 1024.0 * 1024.0 && (hi - lo) / 3.0 >= scale * 1024.0)
        scale *= 1024.0;
    }
    const double step = NiceStep((hi - lo) / 3.0 / scale) * scale;
    lo = std::floor(lo / step) * step;
    hi = std::ceil(hi / step) * step;
    const auto yOf = [&](double v) { return plot.y + plot.height - static_cast<float>((v - lo) / (hi - lo)) * plot.height; };
    const auto xOf = [&](double slot) { return plot.x + static_cast<float>((slot - static_cast<double>(first)) / static_cast<double>(count)) * plot.width; };

    for (double v = lo; v <= hi + step * 0.01; v += step)
    {
      const float y = plUiMath::Round(yOf(v));
      b.AddRect(plUiRect(plot.x, y, plot.width, 1.0f), T.m_Line);
      // A sequence of fractional steps can land just below zero.
      const double tick = std::abs(v) < step * 1e-6 ? 0.0 : v;
      Mono(plUiRect(rect.x + 4.0f, y - 8.0f, 56.0f, 16.0f), FmtValue(tick, unit), 10.5f, T.m_TextFaint, plUiTextHAlign::Right);
    }

    b.PushClip(plot);
    if (s.selLast >= first && s.selFirst < first + count)
    {
      const float x0 = xOf(static_cast<double>(s.selFirst));
      const float x1 = std::max(xOf(static_cast<double>(s.selLast + 1)), x0 + 2.0f);
      b.AddRect(plUiRect(x0, plot.y, x1 - x0, plot.height), plUiTheme::Mix(T.m_Surface, T.m_Accent, 0.2f));
      b.AddRect(plUiRect(x0 - 1.0f, plot.y, 1.0f, plot.height), T.m_Accent);
    }

    const std::size_t columns = std::max<std::size_t>(2, static_cast<std::size_t>(plot.width));
    // Applications may report a value on some frames only. Runs of frames with a value are solid; across frames
    // without one the line carries on dashed and dimmer, so it neither breaks up nor pretends to have data there.
    std::vector<plUiVec2> points;
    for (const PlotSeries& ps : series)
    {
      points.clear();
      const Color bridgeColor = plUiTheme::Mix(T.m_Surface, ps.color, 0.55f);
      const auto flush = [&]()
      {
        if (points.size() > 1)
          b.AddPolyline(plUiSpan<const plUiVec2>(points.data(), static_cast<std::uint32_t>(points.size())), ps.color, 1.5f);
        else if (points.size() == 1)
          b.AddRect(plUiRect(points[0].x - 1.5f, points[0].y - 1.5f, 3.0f, 3.0f), ps.color, 1.5f); // a lone value
        points.clear();
      };
      const std::size_t n = std::min(ps.values.size(), count);
      const std::size_t drawn = std::min(n, columns);
      bool gap = false;
      bool haveLast = false;
      plUiVec2 last;
      for (std::size_t c = 0; c < drawn; ++c)
      {
        const std::size_t i0 = c * n / drawn;
        const std::size_t i1 = std::max(i0 + 1, (c + 1) * n / drawn);
        float v = kNaN;
        for (std::size_t i = i0; i < i1 && i < n; ++i)
        {
          if (m_Page == Page::Producer && (std::isnan(ps.values[i]) ||
              (i && s.Frames()[first + i].frame.frameIndex - s.Frames()[first + i - 1].frame.frameIndex > 1)))
            gap = true;
          if (!std::isnan(ps.values[i]) && (std::isnan(v) || ps.values[i] > v))
            v = ps.values[i];
        }
        if (std::isnan(v))
        {
          gap = true;
          continue;
        }
        const double center = (static_cast<double>(c) + 0.5) * static_cast<double>(n) / static_cast<double>(drawn);
        const plUiVec2 point(xOf(static_cast<double>(first) + center), yOf(v));
        if (gap && haveLast)
        {
          flush();
          const plUiVec2 bridge[] = {last, point};
          if (m_Page != Page::Producer)
            b.AddDashedPolyline(std::span(bridge), bridgeColor, 1.0f, 3.0f, 3.0f);
        }
        gap = false;
        points.push_back(point);
        last = point;
        haveLast = true;
      }
      flush();
    }
    b.PopClip();

    // legend and the value at the selected frame; with the selection out of view a lone series shows none
    float lx = rect.x + rect.width - 12.0f;
    const bool selectionInView = s.selLast >= first && s.selLast < first + count;
    for (std::size_t i = series.size(); i-- > 0 && (selectionInView || series.size() > 1);)
    {
      const PlotSeries& ps = series[i];
      const float v = selectionInView && s.selLast - first < ps.values.size() ? ps.values[s.selLast - first] : kNaN;
      const std::string text = (series.size() > 1 ? ps.label + " " : std::string()) + (std::isnan(v) ? std::string("-") : FmtValue(v, unit));
      const float tw = TextWidth(text, 12.0f);
      lx -= tw;
      Text(plUiRect(lx, rect.y + 6.0f, tw + 2.0f, 18.0f), text, 12.0f, T.m_TextDim);
      lx -= 12.0f;
      b.AddRect(plUiRect(lx, rect.y + 12.0f, 7.0f, 7.0f), ps.color, 2.0f);
      lx -= 14.0f;
    }

    // picking frames works here as it does in the ribbon
    bool hovered = false, held = false;
    m_Ui.ButtonBehavior(id, plot, &hovered, &held);
    const double frac = std::clamp((input.m_vMousePos.x - plot.x) / plot.width, 0.0f, 1.0f);
    std::size_t mouseSlot = std::min(first + static_cast<std::size_t>(frac * static_cast<double>(count)), first + count - 1);
    if (series.size() == 1 && columns < count && series.front().values.size() == count)
    {
      const auto c = std::min(columns - 1, static_cast<std::size_t>(frac * static_cast<double>(columns)));
      mouseSlot = first + pprf::memory::Peak(series.front().values, c * count / columns, (c + 1) * count / columns);
    }
    if (held)
    {
      if (input.m_bMousePressed)
        m_uiRibbonAnchor = input.m_Modifiers.m_bShift ? s.selFirst : mouseSlot;
      SelectFrames(std::min(m_uiRibbonAnchor, mouseSlot), std::max(m_uiRibbonAnchor, mouseSlot));
    }
    if (!hovered && !held)
      return -1;

    b.AddRect(plUiRect(xOf(static_cast<double>(mouseSlot) + 0.5), plot.y, 1.0f, plot.height), Color(255, 255, 255, 70));
    std::string values;
    for (const PlotSeries& ps : series)
    {
      const std::size_t at = mouseSlot - first;
      if (at >= ps.values.size() || std::isnan(ps.values[at]))
        continue;
      if (!values.empty())
        values += " \xC2\xB7 ";
      values += (series.size() > 1 ? ps.label + " " : std::string()) + FmtValue(ps.values[at], unit);
    }
    HoverCard(title, values.empty() ? std::string("no value") : values, "Frame " + FmtCount(s.Frames()[mouseSlot].frame.frameIndex));
    return static_cast<std::int64_t>(mouseSlot);
  }

  // ------------------------------------------------------------------------------------------------ Counters

  void ViewerApp::DrawCountersPage(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const plUiInputState& input = m_Ui.GetInput();
    const std::size_t n = s.FrameCount();

    // every counter in the capture, in order of appearance (sampled, so long captures stay cheap)
    std::vector<std::uint32_t> ids;
    const std::size_t stride = std::max<std::size_t>(1, n / 2048);
    for (std::size_t slot = 0; slot < n; slot += stride)
    {
      for (const pprf::CounterValue& v : s.Frames()[slot].counters)
      {
        if (std::find(ids.begin(), ids.end(), v.counterId) == ids.end())
          ids.push_back(v.counterId);
      }
    }
    for (const pprf::CounterValue& v : s.Frames()[n - 1].counters)
    {
      if (std::find(ids.begin(), ids.end(), v.counterId) == ids.end())
        ids.push_back(v.counterId);
    }
    if (ids.empty())
    {
      EmptyState(rect, "No counters", "Counters are numbers the application reports every frame, such as draw calls or visible objects. Add one with PLP_COUNTER(\"Draw calls\", n).");
      return;
    }

    // ================================ the list: search, all or none, one row per counter
    const float listW = 260.0f;
    const float lx = rect.x + kPad;
    const float lw = listW - kPad * 2.0f;
    float y = rect.y + 10.0f;

    plUiTextEditOptions search;
    search.m_bSearch = true;
    search.m_sPlaceholder = "Filter counters";
    plUiTextEdit::Draw(m_Ui, m_Ui.GetId("CountersFilter"), plUiRect(lx, y, lw, 28.0f), m_CountersFilter, search);
    const std::string_view filter(m_CountersFilter.m_sText.c_str(), m_CountersFilter.m_sText.size());
    y += 38.0f;

    std::vector<std::uint32_t> listed;
    for (const std::uint32_t id : ids)
    {
      if (ContainsNoCase(s.Name(id), filter))
        listed.push_back(id);
    }

    std::size_t shownCount = 0;
    for (const std::uint32_t id : listed)
      shownCount += m_CountersHidden.count(id) == 0 ? 1 : 0;
    Text(plUiRect(lx, y, lw, 20.0f), FmtCount(shownCount) + " of " + FmtCount(listed.size()) + (filter.empty() ? " shown" : " matching shown"), 11.5f, T.m_TextFaint);
    {
      float right = lx + lw;
      const auto link = [&](const char* label, bool bShow)
      {
        const float w = TextWidth(label, 12.0f) + 4.0f;
        right -= w;
        const plUiRect r(right, y, w, 20.0f);
        bool hovered = false;
        const bool clicked = m_Ui.ButtonBehavior(m_Ui.GetId(label), r, &hovered);
        Text(r, label, 12.0f, hovered ? T.m_Accent : T.m_TextDim, plUiTextHAlign::Center, plUiFontSlot::SemiBold);
        right -= 12.0f;
        if (clicked)
        {
          for (const std::uint32_t id : listed)
          {
            if (bShow)
              m_CountersHidden.erase(id);
            else
              m_CountersHidden.insert(id);
          }
        }
      };
      link("None", false);
      link("All", true);
    }
    y += 26.0f;

    const plUiRect listRect(rect.x, y, listW - 1.0f, rect.y + rect.height - y - 6.0f);
    constexpr float kRowH = 28.0f;
    const float listContentH = static_cast<float>(listed.size()) * kRowH;
    const float listY = m_Ui.BeginScrollArea(m_Ui.GetId("CountersList"), listRect, listContentH, m_fCountersListScroll, false);
    const pprf::FrameRecord& at = s.Frames()[s.selLast];
    for (std::size_t i = 0; i < listed.size(); ++i)
    {
      const std::uint32_t id = listed[i];
      const plUiRect row(rect.x + 4.0f, listY + static_cast<float>(i) * kRowH, listW - 9.0f, kRowH);
      if (row.y + row.height < listRect.y || row.y > listRect.y + listRect.height)
        continue;

      std::string value = "-";
      for (const pprf::CounterValue& v : at.counters)
      {
        if (v.counterId == id)
          value = FmtValue(v.value, "");
      }

      // the whole row toggles; the value of the selected frame sits on the same line
      bool hovered = false;
      bool shown = m_CountersHidden.count(id) == 0;
      if (m_Ui.ButtonBehavior(m_Ui.GetId(0x3C000000ull + id), row, &hovered))
      {
        shown = !shown;
        if (shown)
          m_CountersHidden.erase(id);
        else
          m_CountersHidden.insert(id);
      }
      if (hovered)
        b.AddRect(row, T.m_Raised, 4.0f);

      const plUiRect box(row.x + 8.0f, row.y + 5.0f, 18.0f, 18.0f);
      if (shown)
      {
        b.AddRect(box, T.m_Accent, 4.0f);
        b.AddPath(plUiIcons::kCheck, plUiRect(box.x + 3.0f, box.y + 3.0f, 12.0f, 12.0f), T.m_OnAccent);
      }
      else
        b.AddRectOutline(box, T.m_LineStrong, 1.0f, 4.0f);

      const float valueW = std::min(TextWidth(value, 11.5f, plUiFontSlot::Mono) + 4.0f, 96.0f);
      const float nameX = box.x + 28.0f;
      const float nameW = row.x + row.width - 8.0f - valueW - 8.0f - nameX;
      plUiString name;
      const std::string_view full = s.Name(id);
      m_Ui.ElideText(plUiFontSlot::Body, SV(full), 13.0f, nameW, name);
      m_Ui.Label(plUiFontSlot::Body, plUiRect(nameX, row.y, nameW, row.height), name, 13.0f, shown ? T.m_Text : T.m_TextDim);
      Mono(plUiRect(row.x + row.width - 8.0f - valueW, row.y, valueW, row.height), value, 11.5f, shown ? T.m_TextDim : T.m_TextFaint, plUiTextHAlign::Right);
      if (hovered && name.size() != full.size())
        m_Ui.Tooltip(m_Ui.GetId(0x3C800000ull + id), SV(full));
    }
    m_Ui.EndScrollArea(listRect, listContentH, m_fCountersListScroll);
    if (listed.empty())
      Text(plUiRect(lx, listRect.y + 8.0f, lw, 20.0f), "No counter matches.", 12.5f, T.m_TextDim);
    m_Ui.VLine(rect.x + listW, rect.y + 10.0f, rect.height - 20.0f, T.m_Line);

    // ================================ the charts' own frame window: zoom and scroll without touching the ribbon
    const float cx = rect.x + listW + kPad;
    const float cw = rect.x + rect.width - kPad - cx;
    const double total = static_cast<double>(n);
    const double minSpan = std::min(total, 8.0);
    if (m_dCountersSpan <= 0.0)
    {
      // until the user zooms here, the charts show what the ribbon shows
      std::size_t ribbonFirst = 0, ribbonCount = 0;
      RibbonWindow(ribbonFirst, ribbonCount);
      m_dCountersStart = static_cast<double>(ribbonFirst);
      m_dCountersView = static_cast<double>(ribbonCount);
    }
    else
    {
      m_dCountersView = std::clamp(m_dCountersSpan, minSpan, total);
      if (s.IsLive() && s.capturing && s.follow)
        m_dCountersStart = total - m_dCountersView;
    }
    m_dCountersStart = std::clamp(m_dCountersStart, 0.0, total - m_dCountersView);
    const auto setWindow = [&](double start, double span)
    {
      span = std::clamp(span, minSpan, total);
      m_dCountersSpan = span;
      m_dCountersView = span;
      m_dCountersStart = std::clamp(start, 0.0, total - span);
    };
    const auto zoomAround = [&](double anchor, double factor)
    {
      const double span = std::clamp(m_dCountersView * factor, minSpan, total);
      setWindow(anchor - (anchor - m_dCountersStart) * (span / m_dCountersView), span);
    };

    // --- toolbar ---
    y = rect.y + 10.0f;
    {
      const std::size_t f0 = static_cast<std::size_t>(m_dCountersStart);
      const std::size_t f1 = std::min(n - 1, static_cast<std::size_t>(m_dCountersStart + m_dCountersView) - 1);
      const std::string range = "Frames " + FmtCount(s.Frames()[f0].frame.frameIndex) + " to " + FmtCount(s.Frames()[f1].frame.frameIndex);
      const float rangeW = TextWidth(range, 13.0f, plUiFontSlot::SemiBold);

      // the buttons in order of importance; the ones that do not fit next to the range are left out
      enum Command { ZoomIn, ZoomOut, Fit, Whole, Match };
      const char* const labels[] = {"+", "-", "Fit selection", "Whole capture", "Match ribbon"};
      bool fits[5] = {};
      float room = cw - rangeW - 16.0f;
      for (int i = 0; i < 5; ++i)
      {
        const float w = plUiMath::Ceil(TextWidth(labels[i], 13.0f)) + 24.0f + 8.0f;
        fits[i] = w <= room;
        if (fits[i])
          room -= w;
      }

      float right = cx + cw;
      if (fits[Match] && ToolButtonRight(right, y, labels[Match], plUiButtonStyle::Quiet, m_dCountersSpan <= 0.0))
        m_dCountersSpan = 0.0;
      if (fits[Whole] && ToolButtonRight(right, y, labels[Whole], plUiButtonStyle::Quiet))
        setWindow(0.0, total);
      if (fits[Fit] && ToolButtonRight(right, y, labels[Fit], plUiButtonStyle::Quiet))
      {
        const double sel = static_cast<double>(s.selLast - s.selFirst + 1);
        const double span = std::max(sel * 1.5, std::min(total, 60.0));
        setWindow(static_cast<double>(s.selFirst) + sel * 0.5 - span * 0.5, span);
      }
      if (fits[ZoomOut] && ToolButtonRight(right, y, labels[ZoomOut], plUiButtonStyle::Secondary, m_dCountersView >= total))
        zoomAround(m_dCountersStart + m_dCountersView * 0.5, 1.6);
      m_Ui.Tooltip(m_Ui.GetId("-"), "Zoom out. Ctrl+wheel over a chart zooms around the mouse.");
      if (fits[ZoomIn] && ToolButtonRight(right, y, labels[ZoomIn], plUiButtonStyle::Secondary, m_dCountersView <= minSpan))
        zoomAround(m_dCountersStart + m_dCountersView * 0.5, 1.0 / 1.6);
      m_Ui.Tooltip(m_Ui.GetId("+"), "Zoom in. Ctrl+wheel over a chart zooms around the mouse.");

      Text(plUiRect(cx, y, rangeW + 4.0f, 28.0f), range, 13.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      // the share of frames and the hint give way first when the toolbar is narrow
      const float noteX = cx + rangeW + 10.0f;
      const float noteRoom = right - noteX - 8.0f;
      const std::string share = FmtCount(f1 - f0 + 1) + " of " + FmtCount(n) + " frames";
      const std::string withHint = share + " \xC2\xB7 Ctrl+wheel zooms, Shift+wheel scrolls";
      const std::string& note = TextWidth(withHint, 12.0f) <= noteRoom ? withHint : share;
      if (TextWidth(note, 12.0f) <= noteRoom)
        Text(plUiRect(noteX, y, noteRoom, 28.0f), note, 12.0f, T.m_TextFaint);
    }
    y += 36.0f;

    // --- navigator: the whole capture, the window as a handle to drag ---
    {
      const plUiRect nav(cx + kPlotLeft, y, cw - kPlotLeft - kPlotRight, 22.0f);
      b.AddRect(nav, T.m_Surface, 3.0f);
      const auto xOf = [&](double slot) { return nav.x + static_cast<float>(slot / total) * nav.width; };

      // frame times, so the user can see where the slow parts are
      const double budget = s.BudgetMs();
      const std::size_t columns = std::max<std::size_t>(1, static_cast<std::size_t>(nav.width / 2.0f));
      for (std::size_t c = 0; c < columns; ++c)
      {
        const std::size_t a = c * n / columns;
        const std::size_t e = std::max(a + 1, (c + 1) * n / columns);
        double ms = 0.0;
        for (std::size_t f = a; f < e && f < n; ++f)
          ms = std::max(ms, s.FrameMs(f));
        const float h = std::min(1.0f, static_cast<float>(ms / (budget * 2.0))) * (nav.height - 4.0f);
        b.AddRect(plUiRect(nav.x + static_cast<float>(c) * 2.0f, nav.y + nav.height - 2.0f - h, 1.5f, h), ms > budget ? plUiTheme::Mix(T.m_Surface, T.m_Error, 0.7f) : Color(82, 82, 90, 255));
      }
      if (s.selLast >= s.selFirst)
      {
        const float sx = xOf(static_cast<double>(s.selFirst));
        b.AddRect(plUiRect(sx, nav.y, std::max(xOf(static_cast<double>(s.selLast + 1)) - sx, 2.0f), nav.height), plUiTheme::Mix(T.m_Surface, T.m_Accent, 0.45f));
      }

      const float wx0 = xOf(m_dCountersStart);
      const float wx1 = std::max(xOf(m_dCountersStart + m_dCountersView), wx0 + 6.0f);
      const plUiRect window(wx0, nav.y, wx1 - wx0, nav.height);
      b.AddRect(window, Color(255, 255, 255, 26), 3.0f);
      b.AddRectOutline(window, T.m_Accent, 1.0f, 3.0f);

      // drag the window to scroll, its edges to resize, or press elsewhere to centre it there
      bool hovered = false, held = false;
      m_Ui.ButtonBehavior(m_Ui.GetId("CountersNav"), plUiRect(nav.x - 4.0f, nav.y, nav.width + 8.0f, nav.height), &hovered, &held);
      const double mouseSlot = static_cast<double>((input.m_vMousePos.x - nav.x) / nav.width) * total;
      if (held && input.m_bMousePressed)
      {
        const float mx = input.m_vMousePos.x;
        m_uiCountersNavMode = std::abs(mx - wx0) <= 5.0f ? 1 : std::abs(mx - wx1) <= 5.0f ? 2 : (mx > wx0 && mx < wx1) ? 3 : 3;
        if (!(mx > wx0 && mx < wx1) && m_uiCountersNavMode == 3)
          setWindow(mouseSlot - m_dCountersView * 0.5, m_dCountersView);
        m_dCountersGrab = mouseSlot - m_dCountersStart;
      }
      else if (held)
      {
        const double end = m_dCountersStart + m_dCountersView;
        if (m_uiCountersNavMode == 1)
          setWindow(std::min(mouseSlot, end - minSpan), end - std::min(mouseSlot, end - minSpan));
        else if (m_uiCountersNavMode == 2)
          setWindow(m_dCountersStart, std::max(mouseSlot - m_dCountersStart, minSpan));
        else
          setWindow(mouseSlot - m_dCountersGrab, m_dCountersView);
      }
      if (hovered || held)
      {
        const float mx = input.m_vMousePos.x;
        if (std::abs(mx - wx0) <= 5.0f || std::abs(mx - wx1) <= 5.0f)
          m_Ui.SetCursor(plUiCursor::ResizeEW);
        if (hovered && !held && input.m_vWheel.y != 0.0f)
          zoomAround(std::clamp(mouseSlot, 0.0, total), input.m_vWheel.y > 0.0f ? 0.8 : 1.25);
      }
    }
    y += 30.0f;

    // ================================ one chart per ticked counter, all on the same frames
    std::vector<std::uint32_t> shown;
    for (const std::uint32_t id : listed)
    {
      if (m_CountersHidden.count(id) == 0)
        shown.push_back(id);
    }
    const plUiRect area(cx, y, cw, rect.y + rect.height - kPad - y);
    if (shown.empty())
    {
      EmptyState(area, listed.empty() ? "No counter matches" : "Nothing ticked", listed.empty() ? "Change the filter on the left." : "Tick a counter on the left to chart it.");
      return;
    }

    const std::size_t first = static_cast<std::size_t>(m_dCountersStart);
    const std::size_t count = std::max<std::size_t>(1, std::min(n - first, static_cast<std::size_t>(std::ceil(m_dCountersStart + m_dCountersView)) - first));

    // Ctrl+wheel zooms and Shift+wheel scrolls the frames; the plain wheel scrolls the list of charts
    const bool overCharts = m_Ui.IsHot(area) || (area.Contains(input.m_vMousePos) && !m_Ui.IsAnyPopupOpen());
    const bool frameWheel = overCharts && (input.m_Modifiers.m_bCtrl || input.m_Modifiers.m_bShift || input.m_vWheel.x != 0.0f) && !input.m_vWheel.IsZero();
    if (frameWheel)
    {
      const float plotX = area.x + kPlotLeft;
      const float plotW = std::max(1.0f, area.width - kPlotLeft - kPlotRight - 14.0f);
      const double anchor = m_dCountersStart + std::clamp(static_cast<double>((input.m_vMousePos.x - plotX) / plotW), 0.0, 1.0) * m_dCountersView;
      if (input.m_Modifiers.m_bCtrl && input.m_vWheel.y != 0.0f)
        zoomAround(anchor, input.m_vWheel.y > 0.0f ? 0.8 : 1.25);
      else
      {
        const float delta = input.m_vWheel.x != 0.0f ? input.m_vWheel.x : -input.m_vWheel.y;
        setWindow(m_dCountersStart + static_cast<double>(delta) / 120.0 * m_dCountersView * 0.15, m_dCountersView);
      }
      m_Ui.RequestRedraw(0.0f);
    }

    const float gap = 8.0f;
    const float plotH = std::clamp((area.height - gap * static_cast<float>(shown.size() - 1)) / static_cast<float>(shown.size()), 120.0f, 240.0f);
    const float contentH = plotH * static_cast<float>(shown.size()) + gap * static_cast<float>(shown.size() - 1);
    // a zoom or scroll of the frames must not also scroll the charts: the scroll area gets a copy then
    float scrollCopy = m_fCountersScroll;
    float& scroll = frameWheel ? scrollCopy : m_fCountersScroll;
    const float contentY = m_Ui.BeginScrollArea(m_Ui.GetId("CountersScroll"), area, contentH, scroll, false);
    const float chartW = area.width - (contentH > area.height ? 14.0f : 0.0f);

    std::vector<PlotSeries> series(1);
    for (std::size_t i = 0; i < shown.size(); ++i)
    {
      const plUiRect chart(area.x, contentY + static_cast<float>(i) * (plotH + gap), chartW, plotH);
      if (chart.y + chart.height < area.y || chart.y > area.y + area.height)
        continue; // off screen: skip the work
      const std::uint32_t id = shown[i];
      series[0].label = std::string(s.Name(id));
      series[0].color = T.m_Accent;
      series[0].values.assign(count, kNaN);
      for (std::size_t k = 0; k < count; ++k)
      {
        for (const pprf::CounterValue& v : s.Frames()[first + k].counters)
        {
          if (v.counterId == id)
          {
            series[0].values[k] = static_cast<float>(v.value);
            break;
          }
        }
      }
      DrawPlot(m_Ui.GetId(0x3D000000ull + id), chart, s.Name(id), series, first, count, "", false);
    }
    m_Ui.EndScrollArea(area, contentH, scroll);
  }

  // ------------------------------------------------------------------------------------------------ Memory

  void ViewerApp::DrawMemoryPage(const plUiRect& rect)
  {
    using namespace pprf::memory;
    auto& ui = m_Memory;
    auto& s = *m_Session;
    const auto& packets = s.cap.GetMemory();
    if (packets.empty() || !s.FrameCount())
    {
      EmptyState(rect, "No memory samples", "Report heap or GPU memory in the producer. Live recording requires Full or Deep detail.");
      return;
    }
    const Index index(packets);
    auto& draw = m_Ui.GetBuilder();
    const auto& t = m_Theme;
    const float x = rect.x + kPad, w = rect.width - 2*kPad;
    float y = rect.y + 8;
    static const char* const tracks[] = {"Heap memory","GPU memory"};
    static const char* const modes[] = {"Timeline","Treemap"};
    const auto oldTrack = ui.track;
    m_Ui.Segmented(m_Ui.GetId("MemTrack"), {x,y,228,28}, std::span(tracks), ui.track);
    m_Ui.Segmented(m_Ui.GetId("MemMode"), {x+240,y,186,28}, std::span(modes), ui.mode);
    if (oldTrack != ui.track) { ui.selected.clear(); ui.scroll = 0; }
    const bool gpu = ui.track != 0;
    const auto frame = [&](size_t i){ return s.Frames()[i].frame.frameIndex; };
    auto sample = [&](size_t i){ return index.At(frame(i)); };
    float bx = x + 438;
    if (!gpu && sample(s.selLast) && !sample(s.selLast)->detail.groups.empty() &&
        ToolButton(bx,y,ui.allocators ? "Call tree" : "Allocators"))
    {
      ui.allocators = !ui.allocators;
      ui.selected.clear();
      ui.scroll = 0;
    }
    y += 36;
    const float chartH = std::clamp(rect.height * .24f, 92.f, 188.f);
    if (!ui.mode)
    {
      size_t first = 0, count = 0;
      RibbonWindow(first,count);
      PlotSeries series;
      series.color = gpu ? Color(226,226,232,255) : t.m_Accent;
      series.label = gpu ? "GPU" : "Heap";
      series.values.assign(count,kNaN);
      for (size_t i=0;i<count;++i)
      {
        auto p = sample(first+i);
        if (!p || (gpu ? p->gpu.empty() : p->allocators.empty())) continue;
        double sum = 0;
        if (gpu) { for (auto& a : p->gpu) sum += static_cast<double>(a.bytes); }
        else { for (auto& a : p->allocators) if (!a.parentAllocatorId && !a.parentNameId) sum += static_cast<double>(a.liveBytes); }
        series.values[i] = static_cast<float>(sum);
      }
      DrawPlot(m_Ui.GetId("MemPlot"), {x,y,w,chartH}, gpu ? "Reported GPU category sum" : "Live heap", {series}, first,count,"bytes",false);
      y += chartH + 6;
    }
    // Resolve after the plot has processed input. A single click compares consecutive observations.
    auto current = sample(s.selLast);
    if (!current || (gpu ? current->gpu.empty() : current->allocators.empty()))
    {
      Text({x,y,w,26}, "No sample at or before this frame for this track.",13,t.m_TextDim);
      return;
    }
    const auto* prior = s.selFirst != s.selLast ? sample(s.selFirst) : current->frameIndex ? index.At(current->frameIndex-1) : nullptr;
    if (prior && (prior->generation != current->generation || prior == current ||
        (gpu ? prior->gpu.empty() : prior->allocators.empty()))) prior = nullptr;
    const auto build = [&](const pprf::MemoryPacket& p){
      return gpu ? Gpu(s.cap,p) : Heap(s.cap,p,ui.prefix,ui.search.m_sText.c_str(),ui.unnamed,ui.allocators);
    };
    auto v = build(*current);
    auto a = prior ? build(*prior) : View{};
    if (!v.valid) { Text({x,y,w,24},"Inconsistent memory records. Breakdown unavailable.",13,t.m_TextDim); return; }
    if (!a.valid || a.calls != v.calls || (prior && prior->detail.epoch != current->detail.epoch)) prior = nullptr;
    auto delta = [](Id from, Id to){ return from == to ? std::string("0") : (from > to ? "-" : "+") + FmtBytes(from > to ? from-to : to-from); };
    std::string heading = prior ? "A  " + FmtCount(prior->frameIndex) + "     " : "No baseline     ";
    heading += "B  " + FmtCount(current->frameIndex) + (current->frameIndex < frame(s.selLast) ? " (held)" : "") +
      "      Total  " + FmtBytes(v.total) + (prior ? "    " + delta(a.total,v.total) : "");
    if (current->detail.dropped)
    {
      heading += "    INCOMPLETE   rejected operations " + FmtCount(current->detail.dropped);
      prior = nullptr;
    }
    Text({x,y,w,22},heading,13,t.m_Text);
    y += 25;
    if (v.calls)
    {
      const auto choose = [&](std::string path, bool unnamed) {
        ui.prefix = path; ui.unnamed = unnamed; ui.search.SetText("");
        ui.prefixPage = 0; ui.scroll = 0; ui.selected.clear();
      };
      bx = x;
      if (ToolButton(bx,y,"All")) choose({},false);
      if (ToolButton(bx,y,"Unnamed")) choose({},true);
      const auto parent = ui.prefix.rfind('/');
      if (!ui.prefix.empty() && ToolButton(bx,y,"Up")) choose(parent == std::string::npos ? "" : ui.prefix.substr(0,parent),false);
      std::vector<std::string> children;
      for (auto& p : v.prefixes)
      {
        if (p == ui.prefix || !Matches(p,ui.prefix)) continue;
        if (p.find('/',ui.prefix.empty()?0:ui.prefix.size()+1) == std::string::npos) children.push_back(p);
      }
      if (ui.prefixPage >= children.size()) ui.prefixPage = 0;
      unsigned next = ui.prefixPage;
      for (;next<children.size();++next)
      {
        auto label = children[next].substr(ui.prefix.empty()?0:ui.prefix.size()+1);
        if (next != ui.prefixPage && bx+TextWidth(label,13)+32 > x+w-240) break;
        if (m_Ui.Button(m_Ui.GetId(0x22110000u+next),{bx,y,std::min(144.f,TextWidth(label,13)+24),28},SV(label),plUiButtonStyle::Secondary))
          choose(children[next],false);
        bx += std::min(144.f,TextWidth(label,13)+24)+6;
      }
      if ((next < children.size() || ui.prefixPage) && ToolButton(bx,y,"More")) ui.prefixPage = next;
      plUiTextEditOptions opt;
      opt.m_bSearch = true; opt.m_sPlaceholder = "Search names";
      if (bx < x+w-90) plUiTextEdit::Draw(m_Ui,m_Ui.GetId("MemSearch"),{bx,y,x+w-bx,28},ui.search,opt);
      y += 32;
      Text({x,y,w,20}, (ui.unnamed ? "Unnamed" : ui.prefix.empty() ? "All calls" : ui.prefix) +
        "    Filtered " + FmtBytes(v.root.live) + (prior ? "  " + delta(a.root.live,v.root.live) : "") +
        "    With stack " + FmtBytes(v.coverage) +
        "    Unnamed in heap " + FmtBytes(v.unnamed) +
        (current->detail.stackPeriod > 1 ? "    Stack sample 1/" + FmtCount(current->detail.stackPeriod) + " (observed only)" : ""),12,t.m_TextDim);
      y += 22;
    }
    else
    {
      Text({x,y,w,19},gpu ? (v.additive ? "Unique backing bytes. Streamed mips do not establish physical residency or budget." :
        "Reported categories. Overlap and residency unknown.") : "Allocator totals. Select a row for peak and counters.",12,t.m_TextDim);
      y += 21;
    }

    struct Row { const Node* node; const Node* old; std::string path; int depth; };
    std::vector<Row> rows;
    auto flatten = [&](auto&& recurse,const Node& node,const Node* old,std::string path,int depth)->void {
      std::vector<Id> ids;
      for (auto& entry : node.children) ids.push_back(entry.first);
      std::stable_sort(ids.begin(),ids.end(),[&](Id l, Id r){return node.children.at(l).live > node.children.at(r).live;});
      for (Id id : ids)
      {
        const auto& child = node.children.at(id);
        const auto* prev = old && old->children.contains(id) ? &old->children.at(id) : nullptr;
        auto key = path+"/"+std::to_string(id);
        rows.push_back({&child,prev,key,depth});
        if (!child.children.empty() && !ui.folded.contains(key)) recurse(recurse,child,prev,key,depth+1);
      }
    };
    flatten(flatten,v.root,prior ? &a.root : nullptr,gpu?"gpu":v.calls?"calls":"heap",0);
    if (ui.mode)
    {
      if (!v.additive || !v.root.live)
      {
        Text({x,y,w,24},"Treemap unavailable without a positive, disjoint breakdown. Use the table below.",12,t.m_TextDim);
        y += 28;
      }
      else
      {
        unsigned tile = 0;
        auto layout = [&](auto&& visit,const Node& node,plUiRect box,std::string path,int level)->void{
          Id remaining = node.live;
          auto paint = [&](const Node& child,Id bytes,const std::string& key,bool self){
            if (!bytes || !remaining) return;
            plUiRect part = box;
            const float fraction = static_cast<float>(static_cast<double>(bytes)/static_cast<double>(remaining));
            if (box.width > box.height) { part.width *= fraction; box.x += part.width; box.width -= part.width; }
            else { part.height *= fraction; box.y += part.height; box.height -= part.height; }
            remaining -= bytes;
            if (!self && !child.children.empty() && !ui.folded.contains(key)) { visit(visit,child,part,key,level+1); return; }
            if (part.width < 2 || part.height < 2) return;
            ++tile;
            part.width -= 1; part.height -= 1;
            bool hover = false;
            if (m_Ui.ButtonBehavior(m_Ui.GetId(0x44200000u+tile),part,&hover)) ui.selected = key;
            const auto color = tile%3==0 ? Color(53,80,114,255) : tile%3==1 ? Color(24,92,108,255) : Color(46,92,76,255);
            draw.AddRect(part,ui.selected==key||hover ? plUiTheme::Mix(color,t.m_Accent,.35f) : color);
            const auto label = child.label+(self?" (self)":"");
            if (hover) HoverCard(label,FmtBytes(bytes),FmtPct(static_cast<double>(bytes)/static_cast<double>(v.root.live))+" of view");
            if (part.width>58 && part.height>21)
            {
              draw.PushClip(part);
              Text({part.x+5,part.y+2,part.width-8,17},label,12,t.m_Text);
              if (part.height>39) Text({part.x+5,part.y+19,part.width-8,17},FmtBytes(bytes),12,t.m_Text);
              draw.PopClip();
            }
          };
          for (auto& [id,child] : node.children) paint(child,child.live,path+"/"+std::to_string(id),false);
          if (node.self) paint(node,node.self,path,true);
        };
        layout(layout,v.root,{x,y,w,chartH},gpu?"gpu":v.calls?"calls":"heap",0);
        y += chartH + 6;
      }
    }
    const float split = x+w*.43f, col = (x+w-split)/5;
    auto cells = [&](float top,const std::string& title,const std::array<std::string,5>& data,Color color,float indent){
      Text({x+indent,top,std::max(1.f,split-x-indent-6),23},title,12,color);
      for(unsigned i=0;i<5;++i) Text({split+col*i,top,col-5,23},data[i],11.5f,color,plUiTextHAlign::Right);
    };
    cells(y,v.calls?"ALLOCATION CALL TREE":gpu?(v.additive?"GPU BACKING":"REPORTED CATEGORY"):"ALLOCATOR",
      {"A","B LIVE","GROWTH",gpu?"SHARE":"SELF",gpu?"":"LIVE #"},t.m_TextFaint,4);
    y += 25;
    const float bottom = rect.y+rect.height-65;
    if (bottom <= y) return;
    const plUiRect list(x,y,w,bottom-y);
    const float content = static_cast<float>(rows.size())*25;
    const float start = m_Ui.BeginScrollArea(m_Ui.GetId("MemoryRows"),list,content,ui.scroll,false);
    const Row* selected = nullptr;
    for(unsigned i=0;i<rows.size();++i)
    {
      const auto& row = rows[i];
      const auto& n = *row.node;
      if (row.path == ui.selected) selected = &row;
      float top = start + static_cast<float>(i)*25;
      if (top+25<y || top>bottom) continue;
      const float indent = std::min(split-x-50,static_cast<float>(row.depth)*14);
      bool hover = false;
      const plUiRect area(x,top,w-8,24);
      if (m_Ui.ButtonBehavior(m_Ui.GetId(0x44300000u+i),area,&hover))
      {
        ui.selected = row.path;
        selected = &row;
        if (!n.children.empty() && m_Ui.GetInput().m_vMousePos.x < x+indent+25)
        {
          if (!ui.folded.erase(row.path)) ui.folded[row.path] = true;
        }
      }
      if (hover || row.path==ui.selected) draw.AddRect(area,plUiTheme::Mix(t.m_Surface,t.m_Accent,.17f));
      if (hover) HoverCard(n.label,n.info,FmtBytes(n.live));
      std::string title = (n.children.empty()?"    ":ui.folded.contains(row.path)?">  ":"v  ")+n.label;
      cells(top,title,{row.old?FmtBytes(row.old->live):"-",FmtBytes(n.live),row.old?delta(row.old->live,n.live):"-",
        gpu?(v.additive&&v.total?FmtPct(static_cast<double>(n.live)/static_cast<double>(v.total)):"-"):FmtBytes(n.self),
        gpu?"":FmtCount(n.count)},t.m_Text,indent+4);
    }
    m_Ui.EndScrollArea(list,content,ui.scroll);
    if (rows.empty()) Text(list,"No matching names. Clear search or select All.",13,t.m_TextDim);
    if (selected)
    {
      auto& n = *selected->node;
      const auto* prev = selected->old;
      std::string stats = n.label;
      if (v.calls)
      {
        stats += "    Self # "+FmtCount(n.selfCount);
        if (prev) stats += "    Live # " + FmtCount(prev->count) + " to " + FmtCount(n.count);
        if (prev && prev->acquired<=n.acquired && prev->released<=n.released && !current->detail.dropped)
          stats += "    Acquired "+FmtBytes(n.acquired-prev->acquired)+"    Returned "+FmtBytes(n.released-prev->released);
      }
      Text({x,bottom,w-105,22},stats,12,t.m_Accent);
      Text({x,bottom+23,w,22},n.info,12,t.m_Text);
      bx=x+w-100;
      if (!n.copy.empty() && ToolButton(bx,bottom,"Copy ID")) m_App.SetClipboardText(SV(n.copy));
    }
    else Text({x,bottom,w,23},"Select a row for details. Drag the timeline or ribbon to compare two frames.",12,t.m_TextDim);
  }

  // ------------------------------------------------------------------------------------------------ Compare

  void ViewerApp::DrawComparePage(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const float x = rect.x + kPad;
    const float w = rect.width - kPad * 2.0f;

    if (!m_Baseline)
    {
      EmptyState(rect, "Compare with a baseline", "Open an earlier capture of the same scene to see which scopes got slower or faster since then.");
      float bx = rect.x + rect.width * 0.5f - 170.0f;
      const float by = rect.y + rect.height * 0.42f + 78.0f;
      if (ToolButton(bx, by, "Open the baseline capture\xE2\x80\xA6", plUiButtonStyle::Primary))
        OpenFileDialog(true);
      if (s.path.empty() && !s.IsLive() && ToolButton(bx, by, "Use a demo baseline"))
        m_Baseline = Session::Demo(7, 0.8);
      return;
    }
    Session& base = *m_Baseline;

    // --- header ---
    float y = rect.y + 10.0f;
    Text(plUiRect(x, y, 70.0f, 28.0f), "Baseline", 12.5f, T.m_TextDim);
    const std::string baseTitle = base.title + " \xC2\xB7 " + FmtCount(base.FrameCount()) + " frames";
    Text(plUiRect(x + 66.0f, y, w - 420.0f, 28.0f), baseTitle, 13.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    float right = rect.x + rect.width - kPad;
    if (ToolButtonRight(right, y, "Copy summary", plUiButtonStyle::Secondary, false, plUiIcons::kCopy))
    {
      m_App.SetClipboardText(SV(pprf::WriteDiff(base.cap, s.cap).markdown));
      Toast("A Markdown summary of the comparison is on the clipboard.", plUiToastKind::Success);
    }
    if (ToolButtonRight(right, y, "Remove", plUiButtonStyle::Quiet))
    {
      m_Baseline.reset();
      return;
    }
    if (ToolButtonRight(right, y, "Change\xE2\x80\xA6", plUiButtonStyle::Quiet))
      OpenFileDialog(true);
    y += 40.0f;

    // --- frame time cards: baseline, this capture and the change ---
    const FrameSummary a = base.Summary();
    const FrameSummary c = s.Summary();
    struct Card
    {
      const char* label;
      double before;
      double after;
      bool percentage;
    };
    const Card cards[] = {
      {"MEDIAN FRAME", a.medianMs, c.medianMs, false},
      {"95% OF FRAMES BELOW", a.p95Ms, c.p95Ms, false},
      {"99% OF FRAMES BELOW", a.p99Ms, c.p99Ms, false},
      {"FRAMES OVER BUDGET", a.frames > 0 ? static_cast<double>(a.overBudget) / static_cast<double>(a.frames) : 0.0, c.frames > 0 ? static_cast<double>(c.overBudget) / static_cast<double>(c.frames) : 0.0, true},
    };
    const float cardW = (w - 30.0f) / 4.0f;
    for (int i = 0; i < 4; ++i)
    {
      const plUiRect card(x + static_cast<float>(i) * (cardW + 10.0f), y, cardW, 66.0f);
      Panel(card);
      Text(plUiRect(card.x + 12.0f, card.y + 8.0f, card.width - 24.0f, 14.0f), cards[i].label, 10.5f, T.m_TextFaint, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      const std::string before = cards[i].percentage ? FmtPct(cards[i].before) : FmtMs(cards[i].before);
      const std::string after = cards[i].percentage ? FmtPct(cards[i].after) : FmtMs(cards[i].after);
      const float bw = TextWidth(before, 13.0f);
      Text(plUiRect(card.x + 12.0f, card.y + 30.0f, bw + 2.0f, 24.0f), before, 13.0f, T.m_TextDim);
      b.AddPath(plUiIcons::kChevronRight, plUiRect(card.x + 18.0f + bw, card.y + 37.0f, 9.0f, 9.0f), T.m_TextFaint);
      Text(plUiRect(card.x + 34.0f + bw, card.y + 30.0f, 120.0f, 24.0f), after, 16.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);

      const double change = cards[i].percentage ? cards[i].after - cards[i].before : (cards[i].before > 0 ? cards[i].after / cards[i].before - 1.0 : 0.0);
      const bool worse = change > 0.02;
      const bool better = change < -0.02;
      const std::string delta = (change > 0 ? "+" : "") + FmtPct(change) + (cards[i].percentage ? " of frames" : "");
      Text(plUiRect(card.x + 12.0f, card.y + 30.0f, card.width - 24.0f, 24.0f), delta, 12.5f, worse ? T.m_Error : better ? T.m_Success : T.m_TextDim, plUiTextHAlign::Right, plUiFontSlot::SemiBold);
    }
    y += 78.0f;

    // --- how frame times are spread: baseline as grey bars, this capture as the line ---
    const plUiRect histogram(x, y, w, 112.0f);
    b.AddRect(histogram, T.m_Surface, plUiTheme::Slant(6.0f));
    {
      constexpr int kBins = 60;
      const double budget = s.BudgetMs();
      const double maxMs = budget * 2.5;
      float before[kBins] = {};
      float after[kBins] = {};
      const auto fill = [&](Session& session, float* bins)
      {
        const std::size_t n = session.FrameCount();
        for (std::size_t i = 0; i < n; ++i)
          bins[std::min(kBins - 1, static_cast<int>(session.FrameMs(i) / maxMs * kBins))] += 1.0f / static_cast<float>(std::max<std::size_t>(n, 1));
      };
      fill(base, before);
      fill(s, after);
      float top = 0.001f;
      for (int i = 0; i < kBins; ++i)
        top = std::max({top, before[i], after[i]});

      const plUiRect plot(histogram.x + 12.0f, histogram.y + 26.0f, histogram.width - 24.0f, histogram.height - 46.0f);
      const float binW = plot.width / kBins;
      plUiVec2 line[kBins * 2];
      for (int i = 0; i < kBins; ++i)
      {
        const float hb = before[i] / top * plot.height;
        if (hb > 0.0f)
          b.AddRect(plUiRect(plot.x + binW * static_cast<float>(i) + 1.0f, plot.y + plot.height - hb, binW - 2.0f, hb), Color(92, 92, 100, 255));
        const float ha = after[i] / top * plot.height;
        line[i * 2] = plUiVec2(plot.x + binW * static_cast<float>(i), plot.y + plot.height - ha);
        line[i * 2 + 1] = plUiVec2(plot.x + binW * static_cast<float>(i + 1), plot.y + plot.height - ha);
      }
      b.AddPolyline(std::span(line), T.m_Accent, 1.5f);
      const float budgetX = plot.x + static_cast<float>(budget / maxMs) * plot.width;
      const plUiVec2 tick[] = {plUiVec2(budgetX, plot.y - 4.0f), plUiVec2(budgetX, plot.y + plot.height)};
      b.AddDashedPolyline(std::span(tick), T.m_Text, 1.0f, 4.0f, 3.0f);
      Mono(plUiRect(budgetX + 5.0f, plot.y - 6.0f, 120.0f, 14.0f), "budget " + FmtMs(budget), 10.5f, T.m_TextDim);
      Mono(plUiRect(plot.x, plot.y + plot.height + 3.0f, 60.0f, 14.0f), "0", 10.5f, T.m_TextFaint);
      Mono(plUiRect(plot.x + plot.width - 100.0f, plot.y + plot.height + 3.0f, 100.0f, 14.0f), FmtMs(maxMs) + " or more", 10.5f, T.m_TextFaint, plUiTextHAlign::Right);

      Text(plUiRect(histogram.x + 12.0f, histogram.y + 5.0f, 300.0f, 18.0f), "How long frames take", 12.5f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      float lx = histogram.x + histogram.width - 12.0f;
      const auto legend = [&](const char* label, const Color& color)
      {
        const float tw = TextWidth(label, 12.0f);
        lx -= tw;
        Text(plUiRect(lx, histogram.y + 5.0f, tw + 2.0f, 18.0f), label, 12.0f, T.m_TextDim);
        lx -= 12.0f;
        b.AddRect(plUiRect(lx, histogram.y + 11.0f, 7.0f, 7.0f), color, 2.0f);
        lx -= 16.0f;
      };
      legend("This capture", T.m_Accent);
      legend("Baseline", Color(92, 92, 100, 255));
    }
    y += 122.0f;

    // --- what changed, scope by scope ---
    static const char* const kKinds[] = {"CPU scopes", "GPU passes"};
    static const char* const kFilters[] = {"All", "Slower", "Faster", "New or removed"};
    m_Ui.Segmented(m_Ui.GetId("CompareKind"), plUiRect(x, y, 210.0f, 28.0f), std::span(kKinds), m_uiCompareKind);
    m_Ui.Segmented(m_Ui.GetId("CompareFilter"), plUiRect(x + 220.0f, y, 410.0f, 28.0f), std::span(kFilters), m_uiCompareFilter);
    if (w > 870.0f)
    {
      float noiseUs = m_fCompareNoiseMs * 1000.0f;
      m_Ui.Slider(m_Ui.GetId("CompareNoise"), plUiRect(x + 644.0f, y - 10.0f, w - 644.0f, 28.0f), "Ignore changes under", noiseUs, 0.0f, 500.0f, " \xC2\xB5s");
      m_fCompareNoiseMs = noiseUs / 1000.0f;
    }
    y += 38.0f;

    static struct
    {
      const Session* base = nullptr;
      const Session* test = nullptr;
      std::uint64_t baseVersion = 0, testVersion = 0;
      std::uint32_t kind = 99;
      std::vector<DiffRow> rows;
    } cache;
    if (cache.base != &base || cache.test != &s || cache.baseVersion != base.version || cache.testVersion != s.version || cache.kind != m_uiCompareKind)
    {
      cache.base = &base;
      cache.test = &s;
      cache.baseVersion = base.version;
      cache.testVersion = s.version;
      cache.kind = m_uiCompareKind;
      cache.rows.clear();
      std::unordered_map<std::string, std::size_t> byName;
      const auto add = [&](Session& session, bool isBase)
      {
        const RangeStats& stats = session.Whole();
        const double frames = static_cast<double>(std::max<std::size_t>(stats.frames, 1));
        const auto put = [&](std::uint32_t nameId, double totalMs)
        {
          const std::string name(session.Name(nameId));
          auto it = byName.find(name);
          if (it == byName.end())
          {
            it = byName.emplace(name, cache.rows.size()).first;
            cache.rows.emplace_back();
            cache.rows.back().name = name;
          }
          DiffRow& row = cache.rows[it->second];
          (isBase ? row.baseMs : row.thisMs) += totalMs / frames;
          (isBase ? row.inBase : row.inThis) = true;
        };
        if (m_uiCompareKind == 0)
        {
          for (const ScopeRow& row : stats.rows)
            put(row.nameId, row.selfMs);
        }
        else
        {
          for (const GpuRow& row : stats.gpu)
            put(row.nameId, row.totalMs);
        }
      };
      add(base, true);
      add(s, false);
    }

    std::vector<std::uint32_t> order;
    for (std::uint32_t i = 0; i < cache.rows.size(); ++i)
    {
      const DiffRow& row = cache.rows[i];
      const bool changed = row.inBase != row.inThis;
      const bool keep = m_uiCompareFilter == 0 || (m_uiCompareFilter == 1 && row.Delta() > m_fCompareNoiseMs) || (m_uiCompareFilter == 2 && row.Delta() < -m_fCompareNoiseMs) || (m_uiCompareFilter == 3 && changed);
      if (keep)
        order.push_back(i);
    }
    const std::int32_t column = m_CompareTable.m_Header.m_iSortColumn;
    const bool ascending = m_CompareTable.m_Header.m_bSortAscending;
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t ia, std::uint32_t ib)
      {
        if (column < 0)
          return std::abs(cache.rows[ia].Delta()) > std::abs(cache.rows[ib].Delta());
        const DiffRow& p = cache.rows[ascending ? ia : ib];
        const DiffRow& q = cache.rows[ascending ? ib : ia];
        switch (column)
        {
          case 0: return p.name < q.name;
          case 1: return p.baseMs < q.baseMs;
          case 2: return p.thisMs < q.thisMs;
          default: return p.Delta() < q.Delta();
        } });

    static const plUiTableColumn kColumns[] = {
      {"SCOPE", 280.0f, 130.0f, plUiTextHAlign::Left, true, true},
      {"BASELINE", 110.0f, 70.0f, plUiTextHAlign::Right, true, false},
      {"THIS CAPTURE", 120.0f, 70.0f, plUiTextHAlign::Right, true, false},
      {"CHANGE PER FRAME", 240.0f, 150.0f, plUiTextHAlign::Left, true, false},
      {"CHANGE", 90.0f, 60.0f, plUiTextHAlign::Right, true, false},
    };
    double largest = 0.001;
    for (const DiffRow& row : cache.rows)
      largest = std::max(largest, std::abs(row.Delta()));

    std::uint32_t selectedRow = plUiInvalidIndex;
    const std::string_view selectedName = s.Name(s.selName);
    for (std::uint32_t r = 0; r < order.size(); ++r)
    {
      if (s.selName != 0 && cache.rows[order[r]].name == selectedName)
        selectedRow = r;
    }
    if (selectedRow == plUiInvalidIndex)
    {
      if (m_CompareTable.GetSelectionCount() != 0)
        m_CompareTable.ClearSelection();
    }
    else if (!(m_CompareTable.GetSelectionCount() == 1 && m_CompareTable.IsSelected(selectedRow)))
      m_CompareTable.SelectOnly(selectedRow);

    plUiTableStyle style;
    style.m_fRowHeight = 25.0f;
    style.m_fCellPadding = 10.0f;
    const plUiRect tableRect(x, y, w, rect.y + rect.height - y - kPad);
    const plUiTableResult result = plUiTable::Draw(m_Ui, m_Ui.GetId("CompareTable"), tableRect, std::span(kColumns), static_cast<std::uint32_t>(order.size()), m_CompareTable,
      [&](std::uint32_t r, std::uint32_t col, const plUiRect&, plUiTableCellContext& ctx)
      {
        const DiffRow& row = cache.rows[order[r]];
        const double delta = row.Delta();
        const bool noise = std::abs(delta) < m_fCompareNoiseMs;
        const Color tone = noise ? T.m_TextFaint : delta > 0 ? T.m_Error : T.m_Success;
        switch (col)
        {
          case 0: ctx.Text(SV(row.name), noise ? T.m_TextDim : T.m_Text); break;
          case 1:
            if (row.inBase)
              ctx.TextDim(SV(FmtMs(row.baseMs)));
            else
              ctx.Badge("new", T.m_Warning);
            break;
          case 2:
            if (row.inThis)
              ctx.Text(SV(FmtMs(row.thisMs)));
            else
              ctx.Badge("removed", T.m_TextDim);
            break;
          case 3:
          {
            // slower grows to the right of the centre line, faster to the left
            const plUiRect content = ctx.GetContentRect();
            const float half = (content.width - 76.0f) * 0.5f;
            const float cx = content.x + half;
            const float cy = content.y + content.height * 0.5f;
            const float bw = half * static_cast<float>(std::abs(delta) / largest);
            ctx.GetBuilder().AddRect(plUiRect(cx, content.y + 3.0f, 1.0f, content.height - 6.0f), T.m_LineStrong);
            if (bw > 0.5f)
              ctx.GetBuilder().AddRect(plUiRect(delta > 0 ? cx + 1.0f : cx - bw, cy - 3.0f, bw, 6.0f), tone, 2.0f);
            m_Ui.Label(plUiFontSlot::Body, plUiRect(content.x + half * 2.0f + 6.0f, content.y, 70.0f, content.height), SV((delta > 0 ? "+" : delta < 0 ? "-" : "") + FmtMs(std::abs(delta))), 12.0f, tone);
            break;
          }
          default:
            if (row.inBase && row.inThis && row.baseMs > 1e-6)
              ctx.Text(SV((delta > 0 ? "+" : "") + FmtPct(delta / row.baseMs)), tone);
            break;
        }
      },
      style);
    if (result.m_bSelectionChanged)
    {
      plUiArray<std::uint32_t> rows;
      m_CompareTable.GetSelectedRows(rows);
      if (!rows.empty() && rows[0] < order.size())
        SelectScope(s.cap.FindString(cache.rows[order[rows[0]]].name));
    }
    if (order.empty())
      Text(plUiRect(tableRect.x, tableRect.y + 48.0f, tableRect.width, 20.0f), "Nothing matches this filter.", 12.5f, T.m_TextDim, plUiTextHAlign::Center);
  }
} // namespace ppv
