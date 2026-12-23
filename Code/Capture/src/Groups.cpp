#include <pprf/Capture.h>
#include <algorithm>
#include <bit>
#include <cmath>

namespace pprf
{
  namespace
  {
    enum : std::uint8_t
    {
      Grammar = 1,
      Definition = 1,
      Matrix = 2,
      Selection = 3,
      Coverage = 4,
      Field = 5,
      NonzeroFilter = 6,
      ExactFilter = 7,
      LocalOptions = 8,
      RowOrder = 9
    };

    struct Cursor
    {
      std::span<const std::uint8_t> bytes;
      bool valid = true;

      std::uint8_t Byte()
      {
        if (bytes.empty())
        {
          valid = false;
          return 0;
        }
        const auto b = bytes.front();
        bytes = bytes.subspan(1);
        return b;
      }

      std::uint32_t Word()
      {
        std::uint32_t result = 0;
        for (unsigned shift = 0; shift < 32; shift += 8)
        {
          result |= static_cast<std::uint32_t>(Byte()) << shift;
        }
        return result;
      }

      std::uint64_t Index()
      {
        const std::uint64_t low = Word();
        return low | (static_cast<std::uint64_t>(Word()) << 32);
      }

      std::string Label()
      {
        const auto size = Byte();
        if (!size || size > 40 || bytes.size() < size || bytes.front() == ' ' || bytes[size - 1] == ' ')
        {
          valid = false;
          return {};
        }
        for (auto c : bytes.first(size))
        {
          if (c < 32 || c > 126)
          {
            valid = false;
            return {};
          }
        }
        std::string s(bytes.begin(), bytes.begin() + size);
        bytes = bytes.subspan(size);
        return s;
      }

      bool Done() const { return valid && bytes.empty(); }
    };

    bool Descriptor(Cursor& r, GroupDescriptor& d)
    {
      d.revision = r.Word();
      d.id = r.Label();
      d.title = r.Label();
      d.dimension = r.Label();
      const unsigned rows = r.Byte(), metrics = r.Byte();
      if (!r.valid || !d.revision || !rows || rows > 16 || !metrics || metrics > 4 || d.id.find('.') == std::string::npos ||
          d.id.front() == '.' || d.id.back() == '.' || d.id.find("..") != std::string::npos ||
          d.id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != std::string::npos)
      {
        return false;
      }
      for (unsigned i = 0; i < rows; ++i)
      {
        auto name = r.Label();
        if (!r.valid || std::find(d.rows.begin(), d.rows.end(), name) != d.rows.end())
        {
          return false;
        }
        d.rows.push_back(std::move(name));
      }
      for (unsigned i = 0; i < metrics; ++i)
      {
        Metric m{r.Label(), static_cast<MetricKind>(r.Byte()), static_cast<MetricUnit>(r.Byte()), r.Byte()};
        if (!r.valid || std::any_of(d.metrics.begin(), d.metrics.end(), [&](const Metric& old) { return old.name == m.name; }))
        {
          return false;
        }
        d.metrics.push_back(std::move(m));
      }
      return r.Done() && std::any_of(d.metrics.begin(), d.metrics.end(), [](const Metric& m) { return m.Supported(); });
    }
  } // namespace

  bool GroupDescriptor::HasThirdAxis() const
  {
    return metrics.size() == 4 && Presentation(0) == PointsXY && metrics[3].Supported() &&
           metrics[3].kind == MetricKind::Gauge && metrics[3].unit == MetricUnit::Ratio;
  }

  std::uint8_t GroupDescriptor::Presentation(std::size_t index) const
  {
    const auto& m = metrics[index];
    if (!m.Supported())
    {
      return 0;
    }
    if ((m.views & ~LogPower) == (Chart | Table | Grid) && metrics.size() == 1 && rows.size() == 1 && m.kind == MetricKind::Gauge)
    {
      return Grid;
    }
    if (m.views == (Chart | Table | Heatmap))
    {
      return Heatmap;
    }
    if (m.views == (Chart | Table | Stacked))
    {
      return Stacked;
    }
    if (m.kind != MetricKind::Gauge)
    {
      return 0;
    }
    if (index == 0 && m.unit == MetricUnit::Count && metrics.size() >= 2 && metrics[1].Supported() &&
        metrics[1].kind == MetricKind::Gauge)
    {
      if (m.views == (Chart | Table | Links) && metrics[1].unit == MetricUnit::Count)
      {
        return Links;
      }
      if (m.views == (Chart | Table | PointsXY) && metrics.size() >= 3 && metrics[1].unit == MetricUnit::Ratio &&
          metrics[2].Supported() && metrics[2].kind == MetricKind::Gauge && metrics[2].unit == MetricUnit::Ratio)
      {
        return PointsXY;
      }
    }
    if (m.views == (Chart | Table | RowLink) && m.unit == MetricUnit::Count && m.name != id)
    {
      return RowLink;
    }
    if (m.views == (Chart | Table | ParentColumn) && m.unit == MetricUnit::Count && index + 1 == metrics.size())
    {
      return ParentColumn;
    }
    if (m.views == (Chart | Table | Lanes) && m.unit == MetricUnit::Count)
    {
      return Lanes;
    }
    if (m.views == (Chart | Table | Interval) && m.unit == MetricUnit::Ms && index + 1 < metrics.size())
    {
      const auto& duration = metrics[index + 1];
      if (duration.Supported() && duration.kind == MetricKind::Gauge && duration.unit == MetricUnit::Ms)
      {
        return Interval;
      }
    }
    if (m.views == (Chart | Table | Reference) && index + 1 < metrics.size())
    {
      const auto& ref = metrics[index + 1];
      if (ref.Supported() && ref.kind == m.kind && ref.unit == m.unit)
      {
        return Reference;
      }
    }
    return 0;
  }

  double Group::Total(const GroupSample& sample, std::size_t metric) const
  {
    double total = 0;
    for (std::size_t r = 0; r < desc.rows.size(); ++r)
    {
      total += Value(sample, r, metric);
    }
    return total;
  }

  int Group::StateAt(const GroupSample& sample, std::size_t row) const
  {
    int state = -1;
    for (std::size_t i = 0; i < desc.metrics.size(); ++i)
    {
      if (desc.Presentation(i) != Lanes)
      {
        continue;
      }
      const auto v = Value(sample, row, i);
      if (v == 0)
      {
        continue;
      }
      if (v != 1 || state >= 0)
      {
        return -2; // invalid, distinct from idle
      }
      state = static_cast<int>(i);
    }
    return state;
  }

  std::pair<std::uint64_t, std::uint64_t> Group::Run(std::size_t index, std::size_t row) const
  {
    const int state = StateAt(samples[index], row);
    std::size_t first = index, last = index;
    while (first && samples[first].frame - samples[first - 1].frame == 1 && StateAt(samples[first - 1], row) == state)
    {
      --first;
    }
    while (last + 1 < samples.size() && samples[last + 1].frame - samples[last].frame == 1 && StateAt(samples[last + 1], row) == state)
    {
      ++last;
    }
    return {samples[first].frame, samples[last].frame};
  }

  double Group::Value(const GroupSample& sample, std::size_t row, std::size_t metric) const
  {
    const auto bits = sample.cells[row * desc.metrics.size() + metric];
    if (desc.metrics[metric].kind == MetricKind::Gauge)
    {
      return std::bit_cast<float>(bits);
    }
    return bits;
  }

  void Capture::OnGroup(std::span<const std::uint8_t> payload)
  {
    Count(PacketType::Group);
    if (!ReadGroup(payload))
    {
      ++m_skippedGroups;
    }
  }

  bool Capture::ReadGroup(std::span<const std::uint8_t> payload)
  {
    if (payload.size() < 3 || payload.size() > 2061)
    {
      return false;
    }
    Cursor r{payload};
    if (r.Byte() != Grammar)
    {
      return false;
    }
    const auto tag = r.Byte(), slot = r.Byte();
    if (slot >= groupViews.size())
    {
      return false;
    }
    const auto it = std::find_if(m_groups.begin(), m_groups.end(), [slot](const Group& g) { return g.slot == slot; });
    if (tag == Definition)
    {
      GroupDescriptor d;
      if (!Descriptor(r, d))
      {
        return false;
      }
      if (it != m_groups.end())
      {
        return it->desc == d; // identical replay on resubscribe
      }
      for (const auto& g : m_groups)
      {
        if (g.desc.id == d.id)
        {
          return false;
        }
      }
      auto& g = m_groups.emplace_back();
      g.slot = slot;
      g.desc = std::move(d);
      return true;
    }
    if (it == m_groups.end())
    {
      return false;
    }
    Group& group = *it;
    const auto& d = group.desc;
    if (tag == Field)
    {
      ScalarField field;
      field.frame = r.Index();
      field.width = r.Byte();
      field.height = r.Byte();
      const std::size_t count = field.width * field.height;
      if (d.Presentation(0) != Grid || group.samples.empty() || group.samples.back().frame != field.frame ||
          (!group.fields.empty() && group.fields.back().frame >= field.frame) || !count || count > 512 || field.width > 64 ||
          field.height > 64 || r.bytes.size() != count * 4)
      {
        return false;
      }

      float peak = 0;
      field.cells.reserve(count);
      for (std::size_t i = 0; i < count; ++i)
      {
        const float value = std::bit_cast<float>(r.Word());
        if (!(value >= 0 && value <= 1e12f))
        {
          return false;
        }
        peak = std::max(peak, value);
        field.cells.push_back(value);
      }
      if (!r.Done() || peak != group.Value(group.samples.back(), 0, 0))
      {
        return false;
      }

      // At most 4 MiB of cell storage per group. Older peaks remain inspectable.
      if (group.fields.size() == 2048)
      {
        group.fields.pop_front();
      }
      group.fields.push_back(std::move(field));
      return true;
    }
    if (tag == Coverage)
    {
      const auto lost = r.Index();
      if (!r.Done() || !group.samples.empty())
      {
        return false;
      }
      group.evicted = lost;
      return true;
    }
    if (tag == RowOrder)
    {
      const auto column = r.Byte();
      const auto flags = r.Byte();
      if (!r.Done() || !groupSelection || groupSelection->slot != slot || column > 3 || flags > 3 || (!column && (flags & 1)))
      {
        return false;
      }
      groupSelection->options.sortColumn = column;
      groupSelection->options.ascending = (flags & 1) != 0;
      groupSelection->options.difference = (flags & 2) != 0;
      groupViews[slot] = groupSelection;
      return true;
    }
    if (tag == LocalOptions)
    {
      const ViewOptions options{r.Byte(), r.Byte(), r.Index()};
      const auto column = options.byteColumn;
      if (!r.Done() || !groupSelection || groupSelection->slot != slot || options.plane > 2 ||
          (options.plane && !d.HasThirdAxis()) || options.minimum > 1000000000000ull ||
          (column != 255 && (column >= d.metrics.size() || !d.metrics[column].Supported() ||
                             d.metrics[column].unit != MetricUnit::Bytes)))
      {
        return false;
      }
      groupSelection->options = options;
      groupViews[slot] = groupSelection;
      return true;
    }
    if (tag == ExactFilter)
    {
      const ValueFilter filter{r.Byte(), r.Word()};
      if (!r.Done() || !groupSelection || groupSelection->slot != slot || filter.column >= d.metrics.size() ||
          !d.metrics[filter.column].Supported() || d.metrics[filter.column].unit != MetricUnit::Count)
      {
        return false;
      }
      groupSelection->filter = filter;
      groupViews[slot] = groupSelection;
      return true;
    }
    if (tag == NonzeroFilter)
    {
      // Optional local hint immediately following its ordinary selection.
      if (!r.Done() || !groupSelection || groupSelection->slot != slot)
      {
        return false;
      }
      groupSelection->nonzero = true;
      groupViews[slot] = groupSelection;
      return true;
    }
    if (tag == Selection)
    {
      GroupSelection s{slot, r.Byte(), r.Byte(), r.Index(), r.Index()};
      if (!r.Done() || s.metric >= d.metrics.size() || !d.metrics[s.metric].Supported() || s.row >= d.rows.size() ||
          s.first > s.last || !FindFrame(s.first) || !FindFrame(s.last))
      {
        return false;
      }
      groupSelection = s;
      groupViews[slot] = s;
      return true;
    }
    if (tag != Matrix)
    {
      return false;
    }
    GroupSample point;
    const auto relation = d.Presentation(0);
    point.frame = r.Index();
    const auto* frame = FindFrame(point.frame);
    if (!frame || !frame->hasFramePacket || (!group.samples.empty() && point.frame <= group.samples.back().frame) ||
        r.bytes.size() != d.rows.size() * d.metrics.size() * 4)
    {
      return false;
    }
    for (std::size_t i = 0; i < d.rows.size() * d.metrics.size(); ++i)
    {
      const auto& m = d.metrics[i % d.metrics.size()];
      const auto value = r.Word();
      if (m.Supported() && m.kind == MetricKind::Gauge)
      {
        const float v = std::bit_cast<float>(value);
        if (!(v >= 0 && v <= 1e12f))
        {
          return false;
        }
        const auto column = i % d.metrics.size();
        if (d.Presentation(column) == RowLink && (v > 16 || v != std::floor(v)))
        {
          return false;
        }
        if (relation == PointsXY && column < 3 && (v > 1 || (column == 0 && v != 0 && v != 1)))
        {
          return false;
        }
        if (relation == Links && column < 2 &&
            (v >= static_cast<float>(1u << (column == 0 ? d.rows.size() : 24)) || v != std::floor(v)))
        {
          return false;
        }
        if ((i + 1) % d.metrics.size() == 0 && d.Presentation(d.metrics.size() - 1) == ParentColumn &&
            (v > static_cast<float>(i / d.metrics.size()) || v != static_cast<float>(static_cast<unsigned>(v))))
        {
          return false;
        }
      }
      point.cells[i] = value;
    }
    if (!r.Done())
    {
      return false;
    }
    for (std::size_t row = 0; row < d.rows.size(); ++row)
    {
      if (group.StateAt(point, row) == -2)
      {
        return false;
      }
    }
    if (group.samples.size() == Group::MaxSamples)
    {
      if (!group.fields.empty() && group.fields.front().frame == group.samples.front().frame)
      {
        group.fields.pop_front();
      }
      group.samples.pop_front();
      if (group.evicted != UINT64_MAX)
      {
        ++group.evicted;
      }
    }
    group.samples.push_back(point);
    return true;
  }

  void Capture::EncodeGroups(Writer& w) const
  {
    for (const Group& g : m_groups)
    {
      const auto start = [&](std::uint8_t tag)
      {
        w.BeginPacket(PacketType::Group);
        w.U8(Grammar);
        w.U8(tag);
        w.U8(g.slot);
      };
      const auto& d = g.desc;
      start(Definition);
      w.U32(d.revision);
      w.String(d.id);
      w.String(d.title);
      w.String(d.dimension);
      w.U8(static_cast<std::uint8_t>(d.rows.size()));
      w.U8(static_cast<std::uint8_t>(d.metrics.size()));
      for (const auto& row : d.rows)
      {
        w.String(row);
      }
      for (const Metric& m : d.metrics)
      {
        w.String(m.name);
        w.U8(static_cast<std::uint8_t>(m.kind));
        w.U8(static_cast<std::uint8_t>(m.unit));
        w.U8(m.views);
      }
      w.EndPacket();
      if (g.evicted)
      {
        start(Coverage);
        w.U64(g.evicted);
        w.EndPacket();
      }
      auto field = g.fields.begin();
      for (const auto& point : g.samples)
      {
        start(Matrix);
        w.U64(point.frame);
        for (std::size_t i = 0; i < d.rows.size() * d.metrics.size(); ++i)
        {
          w.U32(point.cells[i]);
        }
        w.EndPacket();
        if (field != g.fields.end() && field->frame == point.frame)
        {
          start(Field);
          w.U64(field->frame);
          w.U8(field->width);
          w.U8(field->height);
          for (const float value : field->cells)
          {
            w.F32(value);
          }
          w.EndPacket();
          ++field;
        }
      }
    }
    if (!groupSelection)
    {
      return;
    }
    // Reuse the existing local hint. Last wins for single-selection readers.
    const auto selection = [&](const GroupSelection& view)
    {
      w.BeginPacket(PacketType::Group);
      w.U8(Grammar);
      w.U8(Selection);
      w.U8(view.slot);
      w.U8(view.metric);
      w.U8(view.row);
      w.U64(groupSelection->first);
      w.U64(groupSelection->last);
      w.EndPacket();
      if (view.nonzero)
      {
        w.BeginPacket(PacketType::Group);
        w.U8(Grammar);
        w.U8(NonzeroFilter);
        w.U8(view.slot);
        w.EndPacket();
      }
      if (view.filter.column != 255)
      {
        w.BeginPacket(PacketType::Group);
        w.U8(Grammar);
        w.U8(ExactFilter);
        w.U8(view.slot);
        w.U8(view.filter.column);
        w.U32(view.filter.value);
        w.EndPacket();
      }
      if (view.options.plane || view.options.byteColumn != 255)
      {
        w.BeginPacket(PacketType::Group);
        w.U8(Grammar);
        w.U8(LocalOptions);
        w.U8(view.slot);
        w.U8(view.options.plane);
        w.U8(view.options.byteColumn);
        w.U64(view.options.minimum);
        w.EndPacket();
      }
      if (view.options.sortColumn || view.options.difference)
      {
        w.BeginPacket(PacketType::Group);
        w.U8(Grammar);
        w.U8(RowOrder);
        w.U8(view.slot);
        w.U8(view.options.sortColumn);
        w.U8(static_cast<std::uint8_t>((view.options.ascending ? 1 : 0) | (view.options.difference ? 2 : 0)));
        w.EndPacket();
      }
    };
    for (const auto& view : groupViews)
    {
      if (view && view->slot != groupSelection->slot)
      {
        selection(*view);
      }
    }
    selection(*groupSelection);
  }
} // namespace pprf
