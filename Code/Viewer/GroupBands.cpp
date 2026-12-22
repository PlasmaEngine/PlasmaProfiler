#include <Viewer/ViewerApp.h>
#include <algorithm>
#include <format>

namespace ppv
{
  Color ViewerApp::GroupKeyColor(std::size_t i)
  {
    static const Color colors[] = {{38, 208, 235, 255}, {156, 137, 247, 255}, {244, 170, 68, 255}, {99, 209, 146, 255},
      {226, 115, 162, 255}, {105, 154, 244, 255}, {164, 212, 92, 255}, {226, 118, 103, 255}, {74, 188, 183, 255}, {204, 155, 237, 255},
      {178, 176, 130, 255}, {181, 194, 222, 255}, {85, 154, 234, 255}, {225, 131, 64, 255}, {53, 183, 105, 255}, {232, 210, 124, 255}};
    return colors[i];
  }

  void ViewerApp::DrawGroupBands(const plUiRect& rect, const pprf::Group& g, std::size_t start, std::size_t count, bool lanes)
  {
    if (!count || rect.width < 150 || rect.height < 60)
    {
      return;
    }
    Session& s = *m_Session;
    auto& b = m_Ui.GetBuilder();
    const auto& t = m_Theme;
    const auto& d = g.desc;
    const auto& input = m_Ui.GetInput();
    const bool heat = d.Presentation(m_Metric) == pprf::Heatmap;
    const float inset = (lanes || heat) ? std::min(125.0f, rect.width * 0.25f) : 12.0f;
    const plUiRect plot(rect.x + inset, rect.y + 34, rect.width - inset - 12, rect.height - 44);
    const float rowHeight = plot.height / static_cast<float>(d.rows.size());
    b.AddRect(rect, t.m_Surface, 5);
    // The ribbon can contain frame records without data and holes in SDK IDs.
    // Use a bounded slot map. Never stretch a sample to cover an absent frame.
    std::vector<const pprf::GroupSample*> points(count, nullptr);
    double peak = 0;
    const auto first = s.Frames()[start].frame.frameIndex;
    const auto last = s.Frames()[start + count - 1].frame.frameIndex;
    auto it =
      std::lower_bound(g.samples.begin(), g.samples.end(), first, [](const auto& p, std::uint64_t id) { return p.frame < id; });
    for (; it != g.samples.end() && it->frame <= last; ++it)
    {
      const auto slot = s.SlotOfFrame(it->frame);
      if (slot < start || slot >= start + count)
      {
        continue;
      }
      points[slot - start] = &*it;
      if (heat)
      {
        for (std::size_t r = 0; r < d.rows.size(); ++r)
        {
          peak = std::max(peak, g.Value(*it, r, m_Metric));
        }
      }
      else if (!lanes)
      {
        peak = std::max(peak, g.Total(*it, m_Metric));
      }
    }

    const auto x = [&](std::size_t slot) { return plot.x + plot.width * static_cast<float>(slot) / static_cast<float>(count); };
    const auto index = [](float fraction, std::size_t size)
    { return std::min(size - 1, static_cast<std::size_t>(std::clamp(fraction, 0.0f, 1.0f) * static_cast<float>(size))); };
    bool hovered = false, held = false;
    const bool clicked = m_Ui.ButtonBehavior(m_Ui.GetId("GroupBands"), plot, &hovered, &held);
    const auto at = index((input.m_vMousePos.x - plot.x) / plot.width, count);
    const auto row = index((input.m_vMousePos.y - plot.y) / plot.height, d.rows.size());
    const auto* point = points[at];
    if (heat)
    {
      Text(plUiRect(rect.x + 12, rect.y + 3, rect.width - 24, 26),
        std::format("{}   /   bucket peak   /   scale 0 to {:.3g}", d.metrics[m_Metric].name, peak), 12, t.m_Text);
      for (std::size_t r = 0; r < d.rows.size(); ++r)
      {
        const float top = plot.y + rowHeight * static_cast<float>(r);
        if (rowHeight >= 12)
        {
          Text(plUiRect(rect.x + 10, top, inset - 14, rowHeight), d.rows[r], 12, r == m_Row ? t.m_Accent : t.m_TextDim);
        }
      }
      if (clicked && point)
      {
        m_Row = row;
        SelectFrames(start + at, start + at);
      }
    }
    else if (lanes)
    {
      const float keyWidth = (rect.width - 16) / static_cast<float>(d.metrics.size());
      for (std::size_t k = 0; k < d.metrics.size(); ++k)
      {
        if (d.Presentation(k) != pprf::Lanes)
        {
          continue;
        }
        const float left = rect.x + 10 + keyWidth * static_cast<float>(k);
        b.AddRect(plUiRect(left, rect.y + 12, 8, 8), GroupKeyColor(k), 2);
        Text(plUiRect(left + 14, rect.y + 4, keyWidth - 18, 24), d.metrics[k].name, 12, k == m_Metric ? t.m_Text : t.m_TextDim);
      }
      for (std::size_t r = 0; r < d.rows.size(); ++r)
      {
        const float top = plot.y + rowHeight * static_cast<float>(r);
        if (rowHeight >= 12)
        {
          Text(plUiRect(rect.x + 10, top, inset - 14, rowHeight), d.rows[r], 12, r == m_Row ? t.m_Accent : t.m_TextDim);
        }
        b.AddRect(plUiRect(plot.x, top, plot.width, rowHeight - 1), r == m_Row ? t.m_Raised : t.m_Field);
      }
      if (clicked && point)
      {
        const auto state = g.StateAt(*point, row);
        m_Row = row;
        if (state >= 0)
        {
          m_Metric = static_cast<std::size_t>(state);
          const auto p = std::lower_bound(
            g.samples.begin(), g.samples.end(), point->frame, [](const auto& sample, std::uint64_t id) { return sample.frame < id; });
          const auto run = g.Run(static_cast<std::size_t>(p - g.samples.begin()), row);
          SelectFrames(s.SlotOfFrame(run.first), s.SlotOfFrame(run.second));
        }
        else
        {
          SelectFrames(start + at, start + at);
        }
      }
    }
    else
    {
      if (held)
      {
        if (input.m_bMousePressed)
        {
          m_uiRibbonAnchor = input.m_Modifiers.m_bShift ? s.selFirst : start + at;
        }
        SelectFrames(std::min(m_uiRibbonAnchor, start + at), std::max(m_uiRibbonAnchor, start + at));
      }
      b.AddRect(plot, t.m_Field);
      const auto* selected = s.selLast >= start && s.selLast - start < count ? points[s.selLast - start] : nullptr;
      const auto unit = d.metrics[m_Metric].unit;
      const char* suffix = unit == pprf::MetricUnit::Bytes   ? "bytes"
                           : unit == pprf::MetricUnit::Ms    ? "ms"
                           : unit == pprf::MetricUnit::Ratio ? "ratio"
                                                             : "count";
      const auto total = selected ? std::format("{:.2f}", g.Total(*selected, m_Metric)) : std::string("-");
      Text(plUiRect(rect.x + 12, rect.y + 3, rect.width - 24, 26),
        std::format("Total {} {}   /   Peak {:.2f}   /   {} rows", total, suffix, peak, d.rows.size()), 12, t.m_Text);
    }

    // Downsample to bounded screen columns. A stack always comes from ONE
    // frame (maximum total). Mixed lane buckets get a neutral transition tick.
    const auto columns = std::min(count, static_cast<std::size_t>(std::clamp(plot.width, 1.0f, 1200.0f)));
    for (std::size_t c = 0; c < columns; ++c)
    {
      const auto lo = c * count / columns, hi = (c + 1) * count / columns;
      const float left = x(lo), width = x(hi) - left;
      const pprf::GroupSample* best = nullptr;
      double maxTotal = -1;
      bool gap = false;
      for (std::size_t k = lo; k < hi; ++k)
      {
        if (!points[k] || (k && points[k - 1] && points[k]->frame - points[k - 1]->frame != 1))
        {
          gap = true;
        }
        if (points[k] && !lanes && !heat)
        {
          const double total = g.Total(*points[k], m_Metric);
          if (total > maxTotal)
          {
            best = points[k];
            maxTotal = total;
          }
        }
      }
      if (heat)
      {
        for (std::size_t r = 0; r < d.rows.size(); ++r)
        {
          double value = -1;
          for (std::size_t k = lo; k < hi; ++k)
          {
            if (points[k])
            {
              value = std::max(value, g.Value(*points[k], r, m_Metric));
            }
          }
          if (value >= 0)
          {
            const double intensity = peak > 0 ? value / peak : 0;
            const auto alpha = static_cast<std::uint8_t>(28 + 227 * intensity);
            const float top = plot.y + rowHeight * static_cast<float>(r);
            b.AddRect(plUiRect(left, top, width, rowHeight - 1), Color(38, 208, 235, alpha));
          }
        }
        if (gap)
        {
          b.AddRect(plUiRect(left, plot.y, width, 2), t.m_Warning);
        }
        continue;
      }
      if (gap && (lanes || !best))
      {
        b.AddRect(plUiRect(left, plot.y, std::min(2.0f, width), plot.height), t.m_Warning);
      }
      if (lanes)
      {
        if (!points[lo])
        {
          continue;
        }
        for (std::size_t r = 0; r < d.rows.size(); ++r)
        {
          const int state = g.StateAt(*points[lo], r);
          bool mixed = gap && hi - lo > 1;
          for (std::size_t k = lo + 1; k < hi && !mixed; ++k)
          {
            mixed = !points[k] || g.StateAt(*points[k], r) != state;
          }
          if (state < 0 && !mixed)
          {
            continue;
          }
          const float top = plot.y + (static_cast<float>(r) + 0.2f) * rowHeight;
          const auto color = mixed ? t.m_TextFaint : GroupKeyColor(static_cast<std::size_t>(state));
          const float pad = gap ? std::min(2.0f, width) : 0;
          if (width > pad)
          {
            b.AddRect(plUiRect(left + pad, top, width - pad, rowHeight * 0.6f), color);
          }
        }
      }
      else if (best && peak > 0)
      {
        float bottom = plot.y + plot.height;
        for (std::size_t r = 0; r < d.rows.size(); ++r)
        {
          const float h = plot.height * static_cast<float>(g.Value(*best, r, m_Metric) / peak);
          bottom -= h;
          if (h > 0)
          {
            b.AddRect(plUiRect(left, bottom, width, h), GroupKeyColor(r));
          }
        }
        if (gap)
        {
          b.AddRect(plUiRect(left, plot.y, std::min(2.0f, width), plot.height), t.m_Warning);
        }
      }
    }
    if (s.selLast >= start && s.selFirst < start + count)
    {
      const float left = x(std::max(start, s.selFirst) - start);
      const float right = x(std::min(start + count, s.selLast + 1) - start);
      b.AddRect(plUiRect(left, plot.y, std::max(1.0f, right - left), plot.height), Color(255, 255, 255, 35));
      b.AddRect(plUiRect(left, plot.y, 1, plot.height), t.m_Text);
      b.AddRect(plUiRect(right - 1, plot.y, 1, plot.height), t.m_Text);
    }
    if (hovered || held)
    {
      b.AddRect(plUiRect(x(at), plot.y, 1, plot.height), t.m_Text);
      const auto frame = std::format("Frame {}", s.Frames()[start + at].frame.frameIndex);
      if (!point)
      {
        HoverCard(frame, "No sample");
      }
      else if (heat)
      {
        HoverCard(d.rows[row], std::format("{}   {:.6g}", d.metrics[m_Metric].name, g.Value(*point, row, m_Metric)), frame);
      }
      else if (lanes)
      {
        const int state = g.StateAt(*point, row);
        HoverCard(d.rows[row], state < 0 ? "Idle" : d.metrics[state].name, frame);
      }
      else
      {
        HoverCard(frame, std::format("Total {:.2f}", g.Total(*point, m_Metric)),
          std::format("{}   {:.2f}", d.rows[m_Row], g.Value(*point, m_Row, m_Metric)));
      }
    }
  }
} // namespace ppv
