#include <Viewer/ViewerApp.h>
#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

namespace ppv
{
  void ViewerApp::OpenGroup(std::size_t index)
  {
    const auto& groups = m_Session->cap.GetGroups();
    if (index >= groups.size())
    {
      return;
    }
    if (index != m_Group || m_Page != Page::Producer)
    {
      const auto& saved = m_Session->cap.groupViews[groups[index].slot];
      m_Row = saved ? saved->row : 0;
      m_Nonzero[groups[index].slot] = saved && saved->nonzero;
      m_ValueFilters[groups[index].slot] = saved ? saved->filter : pprf::ValueFilter{};
      m_ViewOptions[groups[index].slot] = saved ? saved->options : pprf::ViewOptions{};
      m_Metric = saved ? saved->metric : 0;
      const auto& metrics = groups[index].desc.metrics;
      if (m_Metric >= metrics.size() || !metrics[m_Metric].Supported())
      {
        m_Metric = static_cast<std::size_t>(
          std::find_if(metrics.begin(), metrics.end(), [](const auto& m) { return m.Supported(); }) - metrics.begin());
      }
      m_RevealGroupRow = true;
    }
    m_Group = index;
    m_Page = Page::Producer;
  }

  void ViewerApp::RememberGroupSelection()
  {
    Session& s = *m_Session;
    s.cap.groupSelection.reset();
    if (m_Page == Page::Producer && m_Group < s.cap.GetGroups().size() && s.FrameCount())
    {
      s.cap.groupSelection = pprf::GroupSelection{s.cap.GetGroups()[m_Group].slot, static_cast<std::uint8_t>(m_Metric),
        static_cast<std::uint8_t>(m_Row), s.Frames()[s.selFirst].frame.frameIndex, s.Frames()[s.selLast].frame.frameIndex};
      s.cap.groupSelection->nonzero = m_Nonzero[s.cap.groupSelection->slot];
      s.cap.groupSelection->filter = m_ValueFilters[s.cap.groupSelection->slot];
      s.cap.groupSelection->options = m_ViewOptions[s.cap.groupSelection->slot];
      s.cap.groupViews[s.cap.groupSelection->slot] = s.cap.groupSelection;
    }
  }

  void ViewerApp::DrawGroupPage(const plUiRect& rect)
  {
    Session& s = *m_Session;
    if (m_Group >= s.cap.GetGroups().size())
    {
      return;
    }
    const auto& group = s.cap.GetGroups()[m_Group];
    const auto& d = group.desc;
    auto& view = m_ViewOptions[group.slot];
    auto& b = m_Ui.GetBuilder();
    const auto& t = m_Theme;
    const float x = rect.x + 14, width = rect.width - 28;
    float y = rect.y + 10;
    Text(plUiRect(x, y, width * 0.5f, 24), d.title, 16, t.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    Mono(plUiRect(x + width * 0.5f, y, width * 0.5f, 24), std::format("{}  v{}", d.id, d.revision), 11, t.m_TextFaint,
      plUiTextHAlign::Right);
    y += 32;
    const float tabWidth = width / static_cast<float>(d.metrics.size());
    for (std::size_t i = 0; i < d.metrics.size(); ++i)
    {
      const auto& metric = d.metrics[i];
      const plUiRect tab(x + tabWidth * static_cast<float>(i), y, tabWidth - 3, 28);
      bool hovered = false;
      if (metric.Supported() && m_Ui.ButtonBehavior(m_Ui.GetId(0x4B000000ull + i), tab, &hovered))
      {
        m_Metric = i;
      }
      b.AddRect(tab, m_Metric == i ? t.m_Raised : hovered ? t.m_RowHover : t.m_Surface);
      if (i == m_Metric)
      {
        b.AddRect(plUiRect(tab.x, y + 26, tab.width, 2), t.m_Accent);
      }
      Text(
        tab, metric.Supported() ? metric.name : "Unsupported", 12, m_Metric == i ? t.m_Accent : t.m_TextDim, plUiTextHAlign::Center);
    }
    y += 38;
    if (group.samples.empty())
    {
      Text(plUiRect(x, y, width, 36), "No samples in the retained frames", 13, t.m_TextDim);
      return;
    }

    const auto& m = d.metrics[m_Metric];
    const auto presentation = d.Presentation(m_Metric);
    const bool paired = presentation == pprf::Reference;
    const bool difference = paired && view.difference;
    const auto measure = [&](const pprf::GroupSample& sample, std::size_t row)
    {
      const double raw = group.Value(sample, row, m_Metric);
      return difference ? raw - group.Value(sample, row, m_Metric + 1) : raw;
    };
    const bool delta = m.kind == pprf::MetricKind::Delta;
    const auto initialRow = m_Row;
    const char* unit = m.unit == pprf::MetricUnit::Ms      ? "ms"
                       : m.unit == pprf::MetricUnit::Bytes ? "bytes"
                       : m.unit == pprf::MetricUnit::Ratio ? "ratio"
                                                           : "count";
    const auto& samples = group.samples;
    const auto lower = [&](std::uint64_t frame)
    { return std::lower_bound(samples.begin(), samples.end(), frame, [](const auto& p, std::uint64_t id) { return p.frame < id; }); };
    if (m.views & pprf::Chart)
    {
      // Bound redraw work even when the core capture is long. Keep the chart
      // stable while dragging. A table click switches the plotted dimension.
      std::size_t start = 0, count = 0;
      RibbonWindow(start, count);
      if (count > pprf::Group::MaxSamples)
      {
        count = pprf::Group::MaxSamples;
        start = std::min(s.selFirst, s.FrameCount() - count);
      }
      const float height =
        (m.views & pprf::Table) ? std::clamp(rect.height * 0.42f, 110.0f, 320.0f) : std::max(90.0f, rect.height - 131);
      const plUiRect plot(x, y, width, height);
      if (presentation == pprf::PointsXY || presentation == pprf::Links)
      {
        const auto frame = s.Frames()[s.selLast].frame.frameIndex;
        const auto point = lower(frame);
        const bool observed = point != samples.end() && point->frame == frame;
        if (!observed && presentation != pprf::PointsXY)
        {
          Text(plot, "No observation here. Choose Prev or Next for the selected row.", 13, t.m_TextDim);
        }
        else if (presentation == pprf::PointsXY)
        {
          const std::size_t horizontal = view.plane == 2 ? 2 : 1;
          const std::size_t vertical = view.plane ? 3 : 2;
          const auto drawable = [&](const auto& sample, std::size_t row)
          {
            return group.Value(sample, row, 0) && group.Value(sample, row, vertical) <= 1;
          };
          const bool depth = d.HasThirdAxis() && plot.width >= 520;
          const std::size_t depthColumn = 6 - horizontal - vertical;
          const float w = std::max(1.0f, plot.width - 32 - (depth ? 142.0f : 0.0f));
          const float h = std::max(1.0f, plot.height - 32);
          b.AddRect(plot, t.m_Surface);
          b.AddRect(plUiRect(plot.x + 16 + w / 2, plot.y, 1, plot.height), t.m_Line);
          b.AddRect(plUiRect(plot.x, plot.y + 16 + h / 2, w + 32, 1), t.m_Line);
          // Keep the unprojected coordinate visible. Equal planar positions can
          // still be distinguished by selecting a row or changing the plane.
          const float rail = plot.x + w + 48;
          if (depth)
          {
            b.AddRect(plUiRect(rail, plot.y + 16, 2, h), t.m_Line);
            Text(plUiRect(rail + 10, y + 4, 112, 32), d.metrics[depthColumn].name, 11, t.m_TextDim);
          }
          const auto depthMark = [&](const auto& sample, Color color, float size)
          {
            if (!depth || group.Value(sample, m_Row, depthColumn) > 1)
            {
              return;
            }
            const auto z = static_cast<float>(group.Value(sample, m_Row, depthColumn));
            b.AddRect(plUiRect(rail - size, plot.y + 16 + (1 - z) * h - 2, size * 2, 4), color, 2);
          };
          const auto location = [&](const auto& sample, std::size_t row, float radius)
          {
            const float px = static_cast<float>(group.Value(sample, row, horizontal));
            const float py = static_cast<float>(group.Value(sample, row, vertical));
            return plUiRect(plot.x + 16 + px * w - radius, plot.y + 16 + (1 - py) * h - radius, radius * 2, radius * 2);
          };
          // Unconnected samples never imply motion through an unobserved interval.
          auto trail = point;
          int age = 0;
          while (age < 64 && trail != samples.begin())
          {
            --trail;
            if (trail->frame < s.Frames()[s.selFirst].frame.frameIndex)
            {
              break;
            }
            ++age;
            for (std::size_t row = 0; row < d.rows.size(); ++row)
            {
              if (!drawable(*trail, row))
              {
                continue;
              }
              const auto marker = location(*trail, row, row == m_Row ? 5.0f : 3.0f);
              auto color = GroupKeyColor(row);
              color.a = static_cast<std::uint8_t>(248 - 3 * age);
              b.AddRect(marker, color, 2);
              if (row == m_Row)
              {
                depthMark(*trail, color, 5);
              }
              bool hovered = false;
              if (m_Ui.ButtonBehavior(m_Ui.GetId(0x51000000ull + age * 16 + row), marker, &hovered))
              {
                const auto slot = s.SlotOfFrame(trail->frame);
                if (slot < s.FrameCount() && s.Frames()[slot].frame.frameIndex == trail->frame)
                {
                  m_Row = row;
                  SelectFrames(slot, slot);
                  return;
                }
              }
              if (hovered)
              {
                HoverCard(d.rows[row], std::format("Frame {}", trail->frame),
                  std::format("({:.4f}, {:.4f})", group.Value(*trail, row, horizontal), group.Value(*trail, row, vertical)));
              }
            }
          }
          Text(plUiRect(x + 6, y, width - 12, 16), std::format("{} earlier observations  /  click a point to inspect", age), 11,
            t.m_TextDim);
          for (std::size_t i = 0; observed && i < d.rows.size(); ++i)
          {
            if (!drawable(*point, i))
            {
              continue;
            }
            const auto hit = location(*point, i, 9);
            bool hovered = false;
            if (m_Ui.ButtonBehavior(m_Ui.GetId(0x50000000ull + i), hit, &hovered))
            {
              m_Row = i;
            }
            b.AddRect(hit, m_Row == i ? t.m_Accent : GroupKeyColor(i), 7);
            if (depth && m_Row == i && group.Value(*point, i, depthColumn) <= 1)
            {
              depthMark(*point, t.m_Accent, 10);
              Text(plUiRect(rail + 10, y + 38, 112, 20),
                std::format("{}  {:.4f}", d.rows[i], group.Value(*point, i, depthColumn)), 12, t.m_Accent);
            }
            if (hovered)
            {
              HoverCard(d.rows[i], std::format("{} {:.4f}", d.metrics[horizontal].name, group.Value(*point, i, horizontal)),
                std::format("{} {:.4f}", d.metrics[vertical].name, group.Value(*point, i, vertical)));
            }
          }
        }
        else
        {
          // Directed adjacency matrix. Rows are origins, columns are destinations.
          const float side = std::min(plot.height, plot.width * 0.55f) / static_cast<float>(d.rows.size());
          const float left = plot.x + side * static_cast<float>(d.rows.size()) + 12;
          for (std::size_t i = 0; i < d.rows.size(); ++i)
          {
            const auto mask = static_cast<unsigned>(group.Value(*point, i, 0));
            for (std::size_t j = 0; j < d.rows.size(); ++j)
            {
              const bool linked = (mask & (1u << j)) != 0;
              const plUiRect tile(plot.x + side * static_cast<float>(j), plot.y + side * static_cast<float>(i),
                std::max(1.0f, side - 1), std::max(1.0f, side - 1));
              bool hovered = false;
              if (m_Ui.ButtonBehavior(m_Ui.GetId(0x51000000ull + 16 * i + j), tile, &hovered))
              {
                m_Row = linked ? j : i;
              }
              const auto base = m_Row == i ? t.m_Raised : t.m_Surface;
              const auto active = group.Value(*point, i, 1) ? t.m_Warning : t.m_Accent;
              b.AddRect(tile, linked ? active : base);
              if (hovered)
              {
                HoverCard(d.rows[i], std::format("{} {}", linked ? "To" : "No link to", d.rows[j]), "Click a link to follow it");
              }
            }
          }
          const float span = plot.x + plot.width - left;
          Text(plUiRect(left, plot.y, span, 22), "Source rows / destination columns", 12, t.m_TextDim);
          Text(plUiRect(left, plot.y + 24, span, 22), d.rows[m_Row], 14, t.m_Accent);
          Text(plUiRect(left, plot.y + 48, span, 22), std::format("{} {:.0f}", d.metrics[1].name, group.Value(*point, m_Row, 1)), 12,
            t.m_Text);
          if (plot.height >= 110)
          {
            const auto mask = static_cast<unsigned>(group.Value(*point, m_Row, 0));
            std::string targets;
            for (std::size_t j = 0; j < d.rows.size(); ++j)
            {
              if (mask & (1u << j))
              {
                targets += "  " + d.rows[j];
              }
            }
            Text(plUiRect(left, plot.y + 74, span, 22), targets.empty() ? "No outgoing links" : "To" + targets, 12, t.m_TextDim);
          }
        }
      }
      else if (presentation == pprf::Interval)
      {
        // Intervals share a producer clock within one snapshot. They cannot
        // be converted to SDK frame indices without a clock mapping.
        const auto frame = s.Frames()[s.selLast].frame.frameIndex;
        const auto point = lower(frame);
        b.AddRect(plot, t.m_Surface);
        if (point == samples.end() || point->frame != frame)
        {
          Text(plot, "No observation at cursor", 13, t.m_TextDim);
        }
        else
        {
          const auto begin = [&](std::size_t row) { return group.Value(*point, row, m_Metric); };
          const auto duration = [&](std::size_t row) { return group.Value(*point, row, m_Metric + 1); };
          double firstTime = std::numeric_limits<double>::max();
          double lastTime = 0;
          for (std::size_t row = 0; row < d.rows.size(); ++row)
          {
            if (duration(row) > 0)
            {
              firstTime = std::min(firstTime, begin(row));
              lastTime = std::max(lastTime, begin(row) + duration(row));
            }
          }

          if (firstTime >= lastTime)
          {
            Text(plot, "No intervals at cursor", 13, t.m_TextDim);
          }
          else
          {
            const float left = x + std::min(width * 0.25f, 120.0f);
            const float span = std::max(1.0f, x + width - left - 6);
            const float step = (plot.height - 30) / static_cast<float>(d.rows.size());
            const auto position = [&](double time)
            {
              return left + span * static_cast<float>((time - firstTime) / (lastTime - firstTime));
            };
            const auto label = duration(m_Row) > 0
                                 ? std::format("{}   [{:.3f}, {:.3f}) ms", d.rows[m_Row], begin(m_Row), begin(m_Row) + duration(m_Row))
                                 : std::string("Select a range");
            Text(plUiRect(x + 6, y, width - 12, 24), std::format("Source time  /  {}", label), 12, t.m_Text);
            for (std::size_t row = 0; row < d.rows.size(); ++row)
            {
              if (duration(row) <= 0)
              {
                continue;
              }
              const float top = y + 26 + step * static_cast<float>(row);
              const float startX = position(begin(row));
              const float endX = position(begin(row) + duration(row));
              const plUiRect bar(startX, top, std::max(2.0f, endX - startX), std::max(2.0f, step - 2));
              bool hovered = false;
              if (m_Ui.ButtonBehavior(m_Ui.GetId(0x52000000ull + row), bar, &hovered))
              {
                m_Row = row;
                SelectFrames(s.selLast, s.selLast);
              }
              b.AddRect(bar, row == m_Row ? t.m_Accent : GroupKeyColor(row), 2);
              if (step >= 12)
              {
                Text(plUiRect(x + 6, top, left - x - 10, step), d.rows[row], 11, t.m_TextDim);
              }
              if (hovered)
              {
                HoverCard(d.rows[row], std::format("Start {:.3f} ms", begin(row)), std::format("Duration {:.3f} ms", duration(row)));
              }
            }
          }
        }
      }
      else if (presentation == pprf::Grid)
      {
        const auto frame = s.Frames()[s.selLast].frame.frameIndex;
        const auto field = std::lower_bound(
          group.fields.begin(), group.fields.end(), frame, [](const auto& entry, std::uint64_t id) { return entry.frame < id; });
        if (field == group.fields.end() || field->frame != frame)
        {
          Text(plot, "No retained field at this frame", 13, t.m_TextDim);
          // Sparse data is never silently carried forward. Move the shared
          // cursor only when the user explicitly chooses an observation.
          float right = plot.x + plot.width;
          if (field != group.fields.begin() && ToolButtonRight(right, plot.y, "Previous field"))
          {
            const auto slot = s.SlotOfFrame((field - 1)->frame);
            if (slot < s.FrameCount())
            {
              SelectFrames(slot, slot);
            }
          }
          if (field != group.fields.end() && ToolButtonRight(right, plot.y, "Next field"))
          {
            const auto slot = s.SlotOfFrame(field->frame);
            if (slot < s.FrameCount())
            {
              SelectFrames(slot, slot);
            }
          }
        }
        else
        {
          const float peak = *std::max_element(field->cells.begin(), field->cells.end());
          const float side = std::min(plot.width / field->width, plot.height / field->height);
          const float left = plot.x + (plot.width - side * field->width) * 0.5f;
          const auto mouse = m_Ui.GetInput().m_vMousePos;
          for (std::size_t i = 0; i < field->cells.size(); ++i)
          {
            const auto col = i % field->width;
            const auto row = i / field->width;
            const float value = field->cells[i];
            float intensity = peak > 0 ? value / peak : 0;
            if (m.views & pprf::LogPower)
            {
              intensity = std::clamp(1.0f + std::log10(std::max(intensity, 1e-6f)) / 3.0f, 0.0f, 1.0f);
            }
            const plUiRect cell(left + side * static_cast<float>(col), plot.y + side * static_cast<float>(row), side, side);
            b.AddRect(cell, Color(38, 208, 235, static_cast<std::uint8_t>(24 + 231 * intensity)));
            if (mouse.x >= cell.x && mouse.x < cell.x + side && mouse.y >= cell.y && mouse.y < cell.y + side)
            {
              HoverCard(std::format("Column {} / row {}", col, row), std::format("{:.8g} {}", value, unit),
                std::format("Frame {} / peak {:.6g}", frame, peak));
            }
          }
          const float sizeX = field->width * side;
          const float sizeY = field->height * side;
          b.AddRect(plUiRect(left + sizeX * 0.5f, plot.y, 1, sizeY), t.m_Line);
          b.AddRect(plUiRect(left, plot.y + sizeY * 0.5f, sizeX, 1), t.m_Line);
        }
      }
      else if (presentation == pprf::Lanes || presentation == pprf::Stacked || presentation == pprf::Heatmap)
      {
        DrawGroupBands(plot, group, start, count, presentation == pprf::Lanes);
      }
      else if (count)
      {
        std::vector<PlotSeries> series(paired && !difference ? 2 : 1);
        for (std::size_t k = 0; k < series.size(); ++k)
        {
          series[k].color = k ? t.m_Warning : t.m_Accent;
          series[k].label = d.metrics[m_Metric + k].name;
          series[k].values.resize(count, std::numeric_limits<float>::quiet_NaN());
        }
        const auto end = s.Frames()[start + count - 1].frame.frameIndex;
        for (auto it = lower(s.Frames()[start].frame.frameIndex); it != samples.end() && it->frame <= end; ++it)
        {
          const auto slot = s.SlotOfFrame(it->frame);
          if (slot >= start && slot < start + count)
          {
            for (std::size_t k = 0; k < series.size(); ++k)
            {
              const double value = k ? group.Value(*it, m_Row, m_Metric + k) : measure(*it, m_Row);
              series[k].values[slot - start] = static_cast<float>(value);
            }
          }
        }
        const auto title = difference ? std::format("{}  /  {} minus {}", d.rows[m_Row], m.name, d.metrics[m_Metric + 1].name)
                                      : std::format("{}  /  {}", d.rows[m_Row], unit);
        DrawPlot(m_Ui.GetId("GroupPlot"), plot, title, series, start, count, unit, true);
      }
      y += height + 8;
    }

    const auto first = s.Frames()[s.selFirst].frame.frameIndex;
    const auto last = s.Frames()[s.selLast].frame.frameIndex;
    const auto cursor = lower(last);
    const bool present = cursor != samples.end() && cursor->frame == last;
    const bool lanes = presentation == pprf::Lanes;
    struct Summary
    {
      double sum = 0, peak = 0, latest = 0;
      std::size_t runs = 0;
      bool nonzero = false;
    };
    std::array<Summary, 16> stats{};
    std::size_t seen = 0;
    std::uint64_t previous = 0;
    for (auto it = lower(first); it != samples.end() && it->frame <= last; ++it)
    {
      ++seen;
      for (std::size_t row = 0; row < d.rows.size(); ++row)
      {
        auto& a = stats[row];
        const double value = measure(*it, row);
        a.nonzero |= value != 0;
        if (lanes && value == 1 && (a.latest == 0 || it->frame - previous != 1))
        {
          ++a.runs;
        }
        a.latest = value;
        a.sum += a.latest;
        a.peak = seen == 1 ? value : std::max(a.peak, value);
      }
      previous = it->frame;
    }
    const bool partial = !seen || last - first != seen - 1;
    // A discontinuity must not turn a capture pause into idle time. Use the
    // closing frame's own duration so appending frames cannot change the rate.
    double seconds = 0;
    if (delta && !partial && seen == s.SelectedFrames())
    {
      const auto begin = s.FrameBeginUs(s.selFirst);
      const auto end = s.FrameBeginUs(s.selLast);
      const auto closing = s.Frames()[s.selLast].frame.cpuUs;
      if (closing && (end > begin || seen == 1))
      {
        seconds = (static_cast<double>(end - begin) + closing) / 1000000.0;
      }
    }
    std::string coverage = std::format("{} sample{} in selection{}", seen, seen == 1 ? "" : "s", partial ? "  /  incomplete" : "");
    if (group.evicted)
    {
      coverage += std::format("  /  {} expired", group.evicted);
    }
    if (presentation && !present)
    {
      coverage += "  /  no sample at cursor";
    }
    if (!(m.views & pprf::Table) && d.rows.size() > 1)
    {
      float right = x + width;
      if (ToolButtonRight(right, y, "Next row"))
      {
        m_Row = (m_Row + 1) % d.rows.size();
      }
    }
    auto& filter = m_GroupFilters[group.slot];
    auto& nonzero = m_Nonzero[group.slot];
    auto& facet = m_ValueFilters[group.slot];
    const bool showFilter = (m.views & pprf::Table) && width > 430 && d.rows.size() > 1;
    const float filterWidth = showFilter ? 180.0f : 0.0f;
    float right = x + width - filterWidth - 8;
    if ((m.views & pprf::Table) && width > 680)
    {
      if (showFilter && ToolButtonRight(right, y, nonzero ? "Show all" : "Nonzero"))
      {
        nonzero = !nonzero;
        m_GroupScroll = 0;
      }
      const bool next = ToolButtonRight(right, y, "Next");
      const bool prev = ToolButtonRight(right, y, "Prev");
      // A reference is local to this capture and valid only at the exact observation.
      const auto& groups = s.cap.GetGroups();
      for (std::size_t column = 0; column < d.metrics.size(); ++column)
      {
        if (d.Presentation(column) != pprf::RowLink)
        {
          continue;
        }

        const auto link = present ? static_cast<std::size_t>(group.Value(*cursor, m_Row, column)) : 0;
        const auto target = std::find_if(groups.begin(), groups.end(),
          [&](const auto& candidate)
          {
            if (!link || candidate.desc.id != d.metrics[column].name || link > candidate.desc.rows.size())
            {
              return false;
            }
            const auto sample = std::lower_bound(candidate.samples.begin(), candidate.samples.end(), last,
              [](const auto& entry, std::uint64_t id) { return entry.frame < id; });
            return sample != candidate.samples.end() && sample->frame == last;
          });
        if (ToolButtonRight(right, y, "Follow", plUiButtonStyle::Secondary, target == groups.end()))
        {
          RememberGroupSelection();
          OpenGroup(static_cast<std::size_t>(target - groups.begin()));
          m_Row = link - 1;
          m_Nonzero[target->slot] = false;
          m_ValueFilters[target->slot] = {};
          m_ViewOptions[target->slot] = {};
          m_GroupFilters[target->slot].m_sText.clear();
          SelectFrames(s.selLast, s.selLast);
          return;
        }
        break;
      }
      if (paired && ToolButtonRight(right, y, difference ? "Both" : "Difference"))
      {
        view.difference = !view.difference;
      }
      if (presentation == pprf::PointsXY && d.HasThirdAxis())
      {
        constexpr const char* planes[] = {"XY", "XZ", "YZ"};
        if (ToolButtonRight(right, y, planes[view.plane]))
        {
          view.plane = static_cast<std::uint8_t>((view.plane + 1) % 3);
        }
      }
      if (showFilter && view.byteColumn < d.metrics.size())
      {
        if (ToolButtonRight(right, y, std::format("Clear {} >= {} B", view.byteColumn + 1, view.minimum)))
        {
          view.byteColumn = 255;
          view.minimum = 0;
          m_GroupScroll = 0;
        }
      }
      else if (showFilter && !difference && m.unit == pprf::MetricUnit::Bytes)
      {
        const double bytes = present ? group.Value(*cursor, m_Row, m_Metric) : 0;
        const bool valid = bytes > 0 && bytes <= 1e12 && bytes == std::floor(bytes);
        if (ToolButtonRight(right, y, "At least", plUiButtonStyle::Secondary, !valid))
        {
          view.byteColumn = static_cast<std::uint8_t>(m_Metric);
          view.minimum = static_cast<std::uint64_t>(bytes);
          m_GroupScroll = 0;
        }
      }
      if (showFilter && facet.column < d.metrics.size())
      {
        if (ToolButtonRight(right, y, std::format("Clear {}={}", facet.column + 1, facet.value)))
        {
          facet = {};
          m_GroupScroll = 0;
        }
      }
      else if (showFilter && !difference && m.unit == pprf::MetricUnit::Count)
      {
        const double value = present ? group.Value(*cursor, m_Row, m_Metric) : -1;
        const bool valid = value >= 0 && value <= std::numeric_limits<std::uint32_t>::max() && value == std::floor(value);
        if (ToolButtonRight(right, y, "Match", plUiButtonStyle::Secondary, !valid))
        {
          facet = {static_cast<std::uint8_t>(m_Metric), static_cast<std::uint32_t>(value)};
          m_GroupScroll = 0;
        }
      }
      if (prev || next)
      {
        auto it = cursor;
        if (next && present)
        {
          ++it;
        }
        while (prev ? it != samples.begin() : it != samples.end())
        {
          if (prev)
          {
            --it;
          }
          const auto activity = presentation == pprf::Interval ? m_Metric + 1 : m_Metric;
          if (difference ? measure(*it, m_Row) != 0 : group.Value(*it, m_Row, activity) > 0)
          {
            const auto slot = s.SlotOfFrame(it->frame);
            if (slot < s.FrameCount() && s.Frames()[slot].frame.frameIndex == it->frame)
            {
              SelectFrames(slot, slot);
              break;
            }
          }
          if (next)
          {
            ++it;
          }
        }
      }
    }
    Text(plUiRect(x, y, right - x, 23), coverage, 12, partial || group.evicted ? t.m_Warning : t.m_TextDim);
    if (showFilter)
    {
      plUiTextEditOptions options;
      options.m_bSearch = true;
      options.m_sPlaceholder = "Filter rows";
      plUiTextEdit::Draw(
        m_Ui, m_Ui.GetId(0x4D000000ull + group.slot), plUiRect(x + width - filterWidth, y, filterWidth, 24), filter, options);
    }
    y += 28;
    // A single observation exposes every supported value without losing the
    // current row or navigating away from the evidence frame.
    if (present && first == last && (m.views & pprf::Table) && width > 680 && y + 88 < rect.y + rect.height)
    {
      const float span = width / static_cast<float>(d.metrics.size());
      for (std::size_t i = 0; i < d.metrics.size(); ++i)
      {
        if (d.metrics[i].Supported())
        {
          const float left = x + span * static_cast<float>(i);
          Text(plUiRect(left, y, span - 4, 18), d.metrics[i].name, 11, t.m_TextDim);
          Mono(plUiRect(left, y + 18, span - 4, 18), std::format("{:.8g}", group.Value(*cursor, m_Row, i)), 12, t.m_Accent);
        }
      }
      y += 40;
    }
    if (!(m.views & pprf::Table) || y + 30 > rect.y + rect.height)
    {
      return;
    }

    const bool showRate = delta && !paired && width >= 620;
    const float col = width * (paired || showRate ? 0.15f : 0.21f);
    const auto cell = [&](float top, int i) { return plUiRect(x + width - 16 - col * (3 - i), top, col - 4, 28); };
    b.AddRect(plUiRect(x, y, width, 28), t.m_Surface);
    Text(plUiRect(x + 10, y, width * (paired ? 0.18f : 0.32f), 28), d.dimension, 12, t.m_TextDim);
    if (paired)
    {
      Text(
        plUiRect(x + width * 0.21f, y, width * 0.30f, 28), std::format("Cursor / {}", d.metrics[m_Metric + 1].name), 12, t.m_TextDim);
    }
    const auto header = [&](std::uint8_t column, std::string label)
    {
      const auto bounds = cell(y, column - 1);
      bool hovered = false;
      if (m_Ui.ButtonBehavior(m_Ui.GetId(0x53000000ull + column), bounds, &hovered))
      {
        const bool same = view.sortColumn == column;
        view.sortColumn = same && view.ascending ? 0 : column;
        view.ascending = same && !view.ascending;
        m_GroupScroll = 0;
      }
      if (view.sortColumn == column)
      {
        label += view.ascending ? "  ^" : "  v";
      }
      Text(bounds, label, 12, hovered || view.sortColumn == column ? t.m_Accent : t.m_TextDim, plUiTextHAlign::Right);
    };
    header(1, lanes ? "Active frames" : std::format("{} ({})", delta ? "Sum" : "Last", unit));
    header(2, lanes ? "Sample share" : "Average");
    header(3, lanes ? "Runs" : "Peak");
    if (showRate)
    {
      Text(cell(y, -1), std::format("{} / s", unit), 12, t.m_TextDim, plUiTextHAlign::Right);
    }
    y += 28;
    const plUiRect body(x, y, width, std::max(1.0f, rect.y + rect.height - y - 8));
    const std::string_view query(filter.m_sText.c_str(), filter.m_sText.size());
    const auto visible = [&](std::size_t row)
    {
      if (width > 680 && view.byteColumn < d.metrics.size() &&
          (!present || group.Value(*cursor, row, view.byteColumn) < static_cast<double>(view.minimum)))
      {
        return false;
      }
      if (width > 680 && facet.column < d.metrics.size() && (!present || group.Value(*cursor, row, facet.column) != facet.value))
      {
        return false;
      }
      return (!nonzero || width <= 680 || stats[row].nonzero) && (!showFilter || ContainsNoCase(d.rows[row], query));
    };
    std::size_t matches = 0;
    std::array<std::size_t, 16> order{};
    for (std::size_t i = 0; i < d.rows.size(); ++i)
    {
      if (visible(i))
      {
        order[matches++] = i;
      }
    }

    // Order visual rows only. Links, colours, selection and parent references
    // always address the original producer ordinal, including when values tie.
    if (view.sortColumn && seen)
    {
      const auto key = [&](std::size_t i)
      {
        const auto& item = stats[i];
        if (view.sortColumn == 3)
        {
          return lanes ? static_cast<double>(item.runs) : item.peak;
        }
        // All rows have the same sample count, so sums also order averages.
        return view.sortColumn == 2 || delta || lanes ? item.sum : item.latest;
      };
      std::sort(order.begin(), order.begin() + matches, [&](std::size_t a, std::size_t b)
      {
        const auto left = key(a);
        const auto right = key(b);
        if (left == right)
        {
          return a < b;
        }
        return view.ascending ? left < right : left > right;
      });
    }
    const float content = static_cast<float>(matches) * 30;
    if ((m_RevealGroupRow || initialRow != m_Row) && visible(m_Row))
    {
      const auto selected = std::find(order.begin(), order.begin() + matches, m_Row);
      m_GroupScroll = 30.0f * static_cast<float>(selected - order.begin());
    }
    m_RevealGroupRow = false;
    if (!matches)
    {
      Text(body, "No matching rows", 12, t.m_TextDim);
    }
    // A chart click can jump beyond the final page. Clamp before the first
    // draw so both immediate selection and restored selection show the same rows.
    m_GroupScroll = std::clamp(m_GroupScroll, 0.0f, std::max(0.0f, content - body.height));
    float top = m_Ui.BeginScrollArea(m_Ui.GetId("GroupRows"), body, content, m_GroupScroll, false);
    for (std::size_t rank = 0; rank < matches; ++rank)
    {
      const auto i = order[rank];
      const plUiRect row(x, top, width - 6, 30);
      bool hovered = false;
      if (m_Ui.ButtonBehavior(m_Ui.GetId(0x4C000000ull + i), row, &hovered))
      {
        m_Row = i;
        // Match the visible row anchor used by file replay on the next layout.
        m_RevealGroupRow = true;
      }
      if (i == m_Row || hovered)
      {
        b.AddRect(row, i == m_Row ? t.m_Raised : t.m_RowHover);
      }
      if (i == m_Row)
      {
        b.AddRect(plUiRect(x, top + 6, 3, 18), t.m_Accent);
      }
      const bool stacked = presentation == pprf::Stacked;
      if (stacked)
      {
        b.AddRect(plUiRect(x + 10, top + 10, 8, 8), GroupKeyColor(i), 2);
      }
      float indent = 0;
      const auto parentColumn = d.metrics.size() - 1;
      if (present && d.Presentation(parentColumn) == pprf::ParentColumn)
      {
        // Parent indices strictly decrease. Preserve the source row for selection.
        auto node = i;
        while (node > 0)
        {
          const auto parent = static_cast<std::size_t>(group.Value(*cursor, node, parentColumn));
          if (!parent || parent > node)
          {
            break;
          }
          node = parent - 1;
          indent += 6;
        }
      }
      const float labelWidth = width * (paired ? 0.18f : 0.32f);
      indent = std::min(indent, labelWidth * 0.55f);
      Text(plUiRect(x + (stacked ? 24 : 10) + indent, top, labelWidth - indent, 28), d.rows[i], 13,
        i == m_Row ? t.m_Accent : t.m_Text);
      if (paired)
      {
        const float left = x + width * 0.21f, span = width * 0.29f;
        if (present)
        {
          const double current = group.Value(*cursor, i, m_Metric), ref = group.Value(*cursor, i, m_Metric + 1);
          const double scale = std::max(current, ref);
          b.AddRect(plUiRect(left, top + 21, span, 4), t.m_Line);
          if (scale > 0)
          {
            b.AddRect(plUiRect(left, top + 21, span * static_cast<float>(current / scale), 4), t.m_Accent);
            b.AddRect(plUiRect(left + span * static_cast<float>(ref / scale) - 1, top + 18, 2, 10), t.m_Warning);
          }
          Mono(plUiRect(left, top, span, 18), std::format("{:.2f} / {:.2f}", current, ref), 11, t.m_Text);
        }
        else
        {
          Text(plUiRect(left, top, span, 28), "-", 12, t.m_TextDim);
        }
      }
      const auto& a = stats[i];
      if (showRate)
      {
        const auto rate = seconds > 0 ? std::format("{:.2f}", a.sum / seconds) : std::string("-");
        Mono(cell(top, -1), rate, 12, t.m_Text, plUiTextHAlign::Right);
      }
      const auto value = [&](int index, double v)
      {
        std::string text = "-";
        if (seen)
        {
          if ((delta || lanes) && index != 1)
          {
            text = FmtCount(static_cast<std::uint64_t>(v));
          }
          else
          {
            text = lanes ? std::format("{:.1f}%", 100 * v) : std::format("{:.2f}", v);
          }
        }
        Mono(cell(top, index), text, 12, t.m_Text, plUiTextHAlign::Right);
      };
      value(0, delta || lanes ? a.sum : a.latest);
      value(1, seen ? a.sum / static_cast<double>(seen) : 0);
      value(2, lanes ? static_cast<double>(a.runs) : a.peak);
      m_Ui.HLine(x, top + 29, width, t.m_Line);
      top += 30;
    }
    m_Ui.EndScrollArea(body, content, m_GroupScroll);
  }
} // namespace ppv
