#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace pprf
{
  // Group grammar 1. All cells are four bytes, including future unknown
  // metrics, so an unsupported column need not hide its neighbours.
  enum class MetricKind : std::uint8_t { Delta = 1, Gauge = 2 };
  enum class MetricUnit : std::uint8_t { Count = 1, Bytes, Ms, Ratio };
  enum MetricView : std::uint8_t { Chart = 1, Table = 2, Reference = 4, Lanes = 8, Stacked = 16, Heatmap = 32, Grid = 64 };

  constexpr std::uint8_t LogPower = 128;
  constexpr std::uint8_t ParentColumn = 132;
  constexpr std::uint8_t PointsXY = 136;
  constexpr std::uint8_t Links = 144;
  constexpr std::uint8_t RowLink = 148;
  constexpr std::uint8_t Interval = 152;

  struct Metric
  {
    std::string name;
    MetricKind kind;
    MetricUnit unit;
    std::uint8_t views;
    bool Supported() const
    {
      return (kind == MetricKind::Delta || kind == MetricKind::Gauge) &&
        unit >= MetricUnit::Count && unit <= MetricUnit::Ratio && (views & (Chart | Table));
    }
    bool operator==(const Metric&) const = default;
  };

  struct GroupDescriptor
  {
    std::string id, title, dimension;
    std::uint32_t revision = 0;
    std::vector<std::string> rows;
    std::vector<Metric> metrics;
    // Only exact supported combinations opt in. Future hints keep the base UI.
    std::uint8_t Presentation(std::size_t index) const;
    bool HasThirdAxis() const;
    bool operator==(const GroupDescriptor&) const = default;
  };

  struct GroupSample
  {
    std::uint64_t frame = 0;
    std::array<std::uint32_t, 16 * 4> cells{};
  };

  struct ScalarField
  {
    std::uint64_t frame = 0;
    std::uint8_t width = 0;
    std::uint8_t height = 0;
    std::vector<float> cells;
  };

  struct Group
  {
    static constexpr std::size_t MaxSamples = 32768;
    std::uint8_t slot = 0;
    GroupDescriptor desc;
    std::deque<GroupSample> samples;
    std::deque<ScalarField> fields;
    std::uint64_t evicted = 0;
    double Value(const GroupSample& sample, std::size_t row, std::size_t metric) const;
    double Total(const GroupSample& sample, std::size_t metric) const;
    int StateAt(const GroupSample& sample, std::size_t row) const;
    // Inclusive retained run. Do not join across missing SDK frames.
    std::pair<std::uint64_t, std::uint64_t> Run(std::size_t index, std::size_t row) const;
  };

  struct ValueFilter
  {
    std::uint8_t column = 255;
    std::uint32_t value = 0;
  };

  struct ViewOptions
  {
    std::uint8_t plane = 0;
    std::uint8_t byteColumn = 255;
    std::uint64_t minimum = 0;
    // Zero keeps producer order. Columns 1..3 are total/last, average and peak/runs.
    std::uint8_t sortColumn = 0;
    bool ascending = false;
    bool difference = false;
  };

  struct GroupSelection
  {
    std::uint8_t slot = 0, metric = 0, row = 0;
    std::uint64_t first = 0, last = 0; // inclusive SDK frame IDs
    bool nonzero = false;
    ValueFilter filter{};
    ViewOptions options{};
  };
}
