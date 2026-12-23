#include "TestMain.h"
#include <plasma_profiler.h>
#include <pprf/Capture.h>
#include <limits>

using namespace pprf;

namespace
{
  constexpr plp_group_desc Work = {"test.work", 3, "Work", "Lane", 2, 2, {"Alpha", "Beta"},
    {{"Units", PLP_DELTA_U32, PLP_COUNT, PLP_CHART | PLP_TABLE}, {"Latency", PLP_GAUGE_F32, PLP_MS, PLP_TABLE}}};

  std::vector<std::uint8_t> Definition(std::uint8_t kind = 2)
  {
    std::vector<std::uint8_t> data;
    Writer w(data);
    w.BeginPacket(PacketType::Group);
    w.U8(1);
    w.U8(1);
    w.U8(0);
    w.U32(1);
    w.String("test.work");
    w.String("Work");
    w.String("Lane");
    w.U8(1);
    w.U8(2);
    w.String("Alpha");
    w.String("Count");
    w.U8(1);
    w.U8(1);
    w.U8(3);
    w.String("Delay");
    w.U8(kind);
    w.U8(3);
    w.U8(2);
    w.EndPacket();
    return data;
  }

  void Point(Writer& w, std::uint64_t frame, float value)
  {
    w.BeginPacket(PacketType::Group);
    w.U8(1);
    w.U8(2);
    w.U8(0);
    w.U64(frame);
    w.U32(440);
    w.F32(value);
    w.EndPacket();
  }
} // namespace

TEST(GroupRegistrationAndReplay)
{
  plp_config c;
  plp_config_defaults(&c);
  c.capture_path = "group-sdk.plprof";
  c.listen_port = 0;
  CHECK_EQ(plp_init(&c), 0);
  auto d = Work;
  d.id = "bad";
  CHECK(!plp_register_group(&d));
  d = Work;
  d.rows[1] = d.rows[0];
  CHECK(!plp_register_group(&d));
  d = Work;
  d.title = "Bad\nTitle";
  CHECK(!plp_register_group(&d));
  d.title = "01234567890123456789012345678901234567890";
  CHECK(!plp_register_group(&d));
  const auto group = plp_register_group(&Work);
  CHECK(group != 0);
  CHECK_EQ(plp_register_group(&Work), group);
  d = Work;
  ++d.revision;
  CHECK(!plp_register_group(&d));
  plp_value cells[4]{};
  cells[0].delta = 440;
  cells[1].gauge = std::numeric_limits<float>::infinity();
  CHECK(!plp_group_sample(group, cells, 4));
  cells[1].gauge = 2.5f;
  cells[2].delta = 200;
  CHECK(!plp_group_sample(group, cells, 3));
  for (int i = 0; i < 3; ++i)
  {
    cells[3].gauge = static_cast<float>(i);
    CHECK(plp_group_sample(group, cells, 4));
    CHECK(!plp_group_sample(group, cells, 4));
    if (i < 2)
    {
      plp_frame();
    }
  }
  plp_shutdown();
  auto original = Capture::Load(c.capture_path);
  CHECK(original && original->GetGroups().size() == 1);
  if (!original || original->GetGroups().empty())
  {
    return;
  }
  CHECK(original->GetHello().capabilities.value_or(0) & Capability(PacketType::Group));
  original->groupSelection = GroupSelection{0, 1, 1, 2, 3};
  for (auto format : {FileFormat::V2, FileFormat::V3, FileFormat::V3Zstd})
  {
    CHECK(original->Save("group-model.plprof", nullptr, format));
    auto saved = Capture::Load("group-model.plprof");
    CHECK(saved && saved->GetGroups().size() == 1 && saved->groupSelection);
    if (!saved || saved->GetGroups().empty() || !saved->groupSelection)
    {
      continue;
    }
    CHECK_EQ(saved->SkippedGroups(), 0u);
    CHECK_EQ(saved->groupSelection->first, 2u);
    CHECK_EQ(saved->groupSelection->last, 3u);
    CHECK_EQ(saved->groupSelection->row, 1u);
    CHECK_EQ(saved->groupSelection->metric, 1u);
    const auto& g = saved->GetGroups().front();
    CHECK(g.desc == original->GetGroups().front().desc);
    CHECK_EQ(g.desc.revision, 3u);
    CHECK_EQ(g.samples.size(), 3u);
    for (const auto& p : g.samples)
    {
      CHECK_EQ(g.Value(p, 0, 0) + g.Value(p, 1, 0), 640);
      CHECK_EQ(g.Value(p, 0, 1), 2.5);
      CHECK_EQ(g.Value(p, 1, 1), static_cast<double>(p.frame - 1));
    }
  }
  c.capture_path = nullptr;
  CHECK_EQ(plp_init(&c), 0);
  CHECK(!plp_group_sample(group, cells, 4));
  CHECK(plp_register_group(&Work) != group);
  plp_shutdown();
}

TEST(GroupMalformedAndFutureDataAreLocal)
{
  auto definition = Definition();
  std::vector<std::uint8_t> bytes;
  Writer w(bytes);
  w.Write(Hello{});
  w.Write(Frame{1});
  Point(w, 1, 1); // missing descriptor
  auto bad = definition;
  bad[8] = 8;
  w.Bytes(bad);
  bad = definition;
  bad[15] = 255; // impossible string length
  w.Bytes(bad);
  w.Bytes(definition);
  w.Bytes(definition);     // replay
  w.Bytes(Definition(77)); // conflicting slot
  Point(w, 1, std::numeric_limits<float>::quiet_NaN());
  Point(w, 1, 1);
  Point(w, 1, 2);  // duplicate
  Point(w, 88, 1); // absent frame
  w.BeginPacket(PacketType::Group);
  for (int i = 0; i < 1025; ++i)
  {
    w.U8(0);
  }
  w.EndPacket();
  w.BeginPacket(static_cast<PacketType>(239));
  w.U32(99);
  w.EndPacket();
  w.Write(Frame{2});
  Point(w, 2, 3);
  Capture model;
  for (const auto& byte : bytes)
  {
    CHECK(model.Feed({&byte, 1}).Ok());
  }
  CHECK_EQ(model.SkippedGroups(), 8u);
  CHECK_EQ(model.GetFrames().size(), 2u);
  CHECK_EQ(model.GetGroups().size(), 1u);
  if (!model.GetGroups().empty())
  {
    CHECK_EQ(model.GetGroups()[0].samples.size(), 2u);
  }

  Capture future;
  future.OnFrame(Frame{1});
  CHECK(future.Feed(Definition(77)).Ok());
  bytes.clear();
  Point(w, 1, 2);
  CHECK(future.Feed(bytes).Ok());
  CHECK_EQ(future.GetGroups().size(), 1u);
  if (!future.GetGroups().empty())
  {
    const auto& g = future.GetGroups()[0];
    CHECK(!g.desc.metrics[1].Supported());
    CHECK_EQ(g.samples.size(), 1u);
    if (!g.samples.empty())
    {
      CHECK_EQ(g.Value(g.samples.front(), 0, 0), 440);
    }
  }
}

TEST(GroupRetentionIsBounded)
{
  Capture model;
  CHECK(model.Feed(Definition()).Ok());
  std::vector<std::uint8_t> bytes;
  Writer w(bytes);
  for (std::uint64_t frame = 1; frame <= Group::MaxSamples + 3; ++frame)
  {
    model.OnFrame(Frame{frame});
    bytes.clear();
    Point(w, frame, 1);
    CHECK(model.Feed(bytes).Ok());
  }
  CHECK_EQ(model.GetGroups().size(), 1u);
  if (model.GetGroups().empty())
  {
    return;
  }
  const auto& g = model.GetGroups()[0];
  CHECK_EQ(g.samples.size(), Group::MaxSamples);
  CHECK_EQ(g.evicted, 3u);
  CHECK_EQ(g.samples.front().frame, 4u);
}

TEST(GroupStreamingSkipsOversizeWithoutLosingFraming)
{
  std::vector<std::uint8_t> bytes;
  Writer w(bytes);
  w.Write(Hello{});
  w.BeginPacket(PacketType::Group);
  const std::vector<std::uint8_t> junk(600000, 7);
  w.Bytes(junk);
  w.EndPacket();
  w.Write(Frame{5});
  w.Bytes(Definition());
  Point(w, 5, 1.5f);
  Capture model;
  CHECK(model.Feed(std::span(bytes).first(4096)).Ok());
  CHECK(model.HasPartialPacket());
  CHECK(model.Feed(std::span(bytes).subspan(4096)).Ok());
  CHECK(!model.HasPartialPacket());
  CHECK_EQ(model.SkippedGroups(), 1u);
  CHECK(model.GetGroups().size() == 1 && model.GetGroups()[0].samples.size() == 1);

  Capture header;
  const std::uint8_t huge[] = {19, 2, 0, 0, 255, 255, 255, 255};
  CHECK(header.Feed(huge).Ok());
  CHECK(header.HasPartialPacket());
  CHECK(header.GetGroups().empty());
}

TEST(GroupDictionaryCapacity)
{
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = "capacity.plprof";
  CHECK_EQ(plp_init(&config), 0);
  auto desc = Work;
  desc.row_count = PLP_MAX_ROWS;
  desc.metric_count = PLP_MAX_METRICS;
  desc.metrics[2] = {"Pending", PLP_DELTA_U32, PLP_COUNT, PLP_CHART | PLP_TABLE | PLP_HEATMAP};
  desc.metrics[3] = {"Finished", PLP_DELTA_U32, PLP_COUNT, PLP_TABLE};

  std::array<std::string, PLP_MAX_ROWS> labels;
  for (std::size_t i = 0; i < labels.size(); ++i)
  {
    labels[i] = std::string(38, 'a') + std::to_string(i);
    desc.rows[i] = labels[i].c_str();
  }

  plp_value matrix[PLP_MAX_ROWS * PLP_MAX_METRICS]{};
  matrix[63].delta = UINT32_MAX;
  for (unsigned i = 0; i < PLP_MAX_GROUPS; ++i)
  {
    const auto name = "test.series" + std::to_string(i);
    desc.id = name.c_str();
    const auto handle = plp_register_group(&desc);
    CHECK(handle);
    CHECK(plp_group_sample(handle, matrix, 64));
  }
  desc.id = "test.toomany";
  CHECK(!plp_register_group(&desc));
  plp_shutdown();

  auto capture = Capture::Load(config.capture_path);
  if (!capture || capture->GetGroups().size() != PLP_MAX_GROUPS)
  {
    CHECK(false);
    return;
  }
  const auto& group = capture->GetGroups().back();
  CHECK_EQ(group.slot, 7);
  CHECK_EQ(group.desc.Presentation(2), Heatmap);
  CHECK_EQ(group.samples.size(), 1u);
  if (!group.samples.empty())
  {
    CHECK_EQ(group.Value(group.samples.front(), 15, 3), 4294967295.0);
  }
}

TEST(ParentColumnReplay)
{
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = "tree.plprof";
  CHECK_EQ(plp_init(&config), 0);
  plp_group_desc desc = {"test.tree", 1, "Tree", "Node", 3, 2, {"A", "B", "C"},
    {{"Load", PLP_GAUGE_F32, PLP_RATIO, PLP_CHART | PLP_TABLE},
      {"Parent", PLP_GAUGE_F32, PLP_COUNT, PLP_CHART | PLP_TABLE | PLP_PARENT}}};
  const auto handle = plp_register_group(&desc);
  CHECK(handle);
  plp_value values[6]{};
  values[3].gauge = 2;
  CHECK(!plp_group_sample(handle, values, 6));
  values[3].gauge = 0.5f;
  CHECK(!plp_group_sample(handle, values, 6));
  values[3].gauge = 1;
  values[5].gauge = 2;
  CHECK(plp_group_sample(handle, values, 6));
  plp_shutdown();

  auto capture = Capture::Load(config.capture_path);
  if (!capture || capture->GetGroups().size() != 1 || capture->GetGroups()[0].samples.size() != 1)
  {
    CHECK(false);
    return;
  }
  const auto& tree = capture->GetGroups()[0];
  CHECK_EQ(tree.desc.Presentation(1), ParentColumn);
  CHECK_EQ(tree.Value(tree.samples.front(), 2, 1), 2);
}

TEST(RelationalReplay)
{
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = "relations.plprof";
  CHECK_EQ(plp_init(&config), 0);
  plp_group_desc points = {"test.xy", 1, "Motion", "Slot", 2, 3, {"A", "B"},
    {{"Present", PLP_GAUGE_F32, PLP_COUNT, PLP_CHART | PLP_TABLE | PLP_XY}, {"X", PLP_GAUGE_F32, PLP_RATIO, PLP_CHART | PLP_TABLE},
      {"Y", PLP_GAUGE_F32, PLP_RATIO, PLP_CHART | PLP_TABLE}}};
  auto links = points;
  links.id = "test.links";
  links.metric_count = 2;
  links.metrics[0].views = PLP_CHART | PLP_TABLE | PLP_LINKS;
  CHECK(!plp_register_group(&links));
  links.metrics[1].unit = PLP_COUNT;
  const auto xy = plp_register_group(&points);
  const auto graph = plp_register_group(&links);
  CHECK(xy && graph);
  auto reference = links;
  reference.id = "test.reference";
  reference.metrics[0].views = PLP_CHART | PLP_TABLE | PLP_ROW_LINK;
  reference.metrics[0].name = points.id;
  reference.metrics[1].unit = PLP_BYTES;
  const auto relation = plp_register_group(&reference);
  CHECK(relation);
  auto spans = links;
  spans.id = "test.spans";
  spans.metrics[0].views = PLP_CHART | PLP_TABLE | PLP_INTERVAL;
  spans.metrics[0].unit = PLP_MS;
  CHECK(!plp_register_group(&spans));
  spans.metrics[1].unit = PLP_MS;
  const auto intervals = plp_register_group(&spans);
  CHECK(intervals);
  plp_value cells[6]{};
  cells[0].gauge = 17;
  CHECK(!plp_group_sample(relation, cells, 4));
  cells[0].gauge = 0.5f;
  CHECK(!plp_group_sample(relation, cells, 4));
  CHECK(!plp_group_sample(xy, cells, 6));
  CHECK(!plp_group_sample(graph, cells, 4));
  cells[0].gauge = 1;
  cells[2].gauge = 2;
  CHECK(!plp_group_sample(xy, cells, 6));
  cells[2].gauge = 0.75f;
  CHECK(plp_group_sample(xy, cells, 6));
  cells[2].gauge = 4;
  CHECK(!plp_group_sample(graph, cells, 4));
  cells[2].gauge = 1;
  cells[0].gauge = 2;
  cells[1].gauge = 3;
  CHECK(plp_group_sample(graph, cells, 4));
  CHECK(plp_group_sample(relation, cells, 4));
  CHECK(plp_group_sample(intervals, cells, 4));
  plp_shutdown();

  auto capture = Capture::Load(config.capture_path);
  if (!capture || capture->GetGroups().size() != 4)
  {
    CHECK(false);
    return;
  }
  CHECK_EQ(capture->GetGroups()[0].desc.Presentation(0), PointsXY);
  CHECK_EQ(capture->GetGroups()[1].desc.Presentation(0), Links);
  CHECK_EQ(capture->GetGroups()[2].desc.Presentation(0), RowLink);
  CHECK_EQ(capture->GetGroups()[3].desc.Presentation(0), Interval);
  for (const auto& group : capture->GetGroups())
  {
    CHECK_EQ(group.samples.size(), 1u);
  }
  if (capture->GetGroups()[1].samples.empty())
  {
    return;
  }
  const auto frame = capture->GetGroups()[1].samples.front().frame;
  capture->groupSelection = GroupSelection{1, 0, 1, frame, frame, true};
  capture->groupSelection->filter = {1, 3};
  capture->groupViews[2] = GroupSelection{2, 1, 0, frame, frame};
  capture->groupViews[2]->options = {0, 1, 5000000000ull, 3, true, true};
  for (auto format : {FileFormat::V2, FileFormat::V3, FileFormat::V3Zstd})
  {
    CHECK(capture->Save("relations-copy.plprof", nullptr, format));
    const auto copy = Capture::Load("relations-copy.plprof");
    CHECK(copy && copy->groupSelection && copy->groupSelection->nonzero && copy->groupSelection->row == 1);
    CHECK(copy && copy->groupSelection && copy->groupSelection->filter.column == 1 && copy->groupSelection->filter.value == 3);
    CHECK(copy && copy->GetGroups().size() == 4 && copy->GetGroups()[3].desc.Presentation(0) == Interval);
    CHECK(copy && copy->groupViews[2] && copy->groupViews[2]->options.minimum == 5000000000ull);
    CHECK(copy && copy->groupViews[2] && copy->groupViews[2]->options.sortColumn == 3 && copy->groupViews[2]->options.ascending);
    CHECK(copy && copy->groupViews[2] && copy->groupViews[2]->options.difference);
  }
}

TEST(ScalarFieldReplay)
{
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = "field.plprof";
  CHECK_EQ(plp_init(&config), 0);
  const plp_group_desc desc = {
    "test.field", 1, "Surface", "Source", 1, 1, {"A"}, {{"Peak", PLP_GAUGE_F32, PLP_RATIO, PLP_CHART | PLP_TABLE | PLP_GRID}}};
  const auto handle = plp_register_group(&desc);
  CHECK(handle);
  float cells[512] = {};
  cells[511] = std::numeric_limits<float>::quiet_NaN();
  CHECK(!plp_group_grid(handle, 32, 16, cells, 512));
  cells[511] = 0.75f;
  CHECK(!plp_group_grid(handle, 32, 16, cells, 511));
  CHECK(!plp_group_grid(handle, 65, 1, cells, 65));
  CHECK(plp_group_grid(handle, 32, 16, cells, 512));
  CHECK(!plp_group_grid(handle, 32, 16, cells, 512));
  plp_frame();
  cells[0] = 0.875f;
  CHECK(plp_group_grid(handle, 32, 16, cells, 512));
  plp_shutdown();

  auto capture = Capture::Load(config.capture_path);
  if (!capture)
  {
    CHECK(false);
    return;
  }
  for (auto format : {FileFormat::V2, FileFormat::V3, FileFormat::V3Zstd})
  {
    CHECK(capture->Save("field-saved.plprof", nullptr, format));
    auto copy = Capture::Load("field-saved.plprof");
    if (!copy || copy->GetGroups().size() != 1 || copy->GetGroups()[0].fields.size() != 2)
    {
      CHECK(false);
      continue;
    }

    const auto& group = copy->GetGroups()[0];
    CHECK_EQ(group.desc.Presentation(0), Grid);
    CHECK_EQ(group.fields.front().cells.at(511), 0.75f);
    CHECK_EQ(group.fields.front().cells.at(0), 0.0f);
    CHECK_EQ(group.fields.back().cells.at(0), 0.875f);
    CHECK_EQ(group.fields.back().frame, group.samples.back().frame);
  }
}

TEST(GroupPresentationsConformance)
{
  plp_config config;
  plp_config_defaults(&config);
  config.listen_port = 0;
  config.capture_path = "view-fixture.plprof";
  CHECK_EQ(plp_init(&config), 0);
  constexpr auto both = PLP_CHART | PLP_TABLE;
  plp_group_desc d = {"fixture.activity", 1, "Activity", "Item", 2, 2, {"A", "B"},
    {{"Ready", PLP_GAUGE_F32, PLP_COUNT, both | PLP_LANES}, {"Busy", PLP_GAUGE_F32, PLP_COUNT, both | PLP_LANES}}};
  auto bad = d;
  bad.metrics[0].views |= PLP_STACKED;
  CHECK(!plp_register_group(&bad));
  bad = d;
  bad.metrics[1].unit = PLP_BYTES;
  CHECK(!plp_register_group(&bad));
  bad = d;
  bad.metrics[1].views = both | PLP_REFERENCE;
  CHECK(!plp_register_group(&bad));
  const auto states = plp_register_group(&d);
  d.id = "fixture.compare";
  d.metrics[0] = {"Used", PLP_GAUGE_F32, PLP_MS, both | PLP_REFERENCE};
  d.metrics[1] = {"Limit", PLP_GAUGE_F32, PLP_RATIO, both};
  CHECK(!plp_register_group(&d));
  d.metrics[1].unit = PLP_MS;
  d.metrics[1].views = both | PLP_HEATMAP;
  const auto pair = plp_register_group(&d);
  d.id = "fixture.mix";
  d.metric_count = 1;
  d.metrics[0] = {"Size", PLP_DELTA_U32, PLP_BYTES, both | PLP_STACKED};
  const auto stack = plp_register_group(&d);
  CHECK(states && pair && stack);
  plp_value cells[4]{};
  cells[0].gauge = cells[1].gauge = 1;
  CHECK(!plp_group_sample(states, cells, 4));
  cells[1].gauge = 0.25f;
  CHECK(!plp_group_sample(states, cells, 4));
  cells[1].gauge = 0;
  cells[3].gauge = 1;
  for (int f = 1; f <= 6; ++f)
  {
    if (f == 5)
    {
      cells[0].gauge = 0;
      cells[1].gauge = 1;
    }
    if (f != 3)
    {
      CHECK(plp_group_sample(states, cells, 4));
    }
    plp_value gauges[4]{};
    gauges[0].gauge = 2.25f;
    gauges[1].gauge = 1.5f;
    CHECK(plp_group_sample(pair, gauges, 4));
    plp_value sizes[2]{};
    sizes[0].delta = sizes[1].delta = UINT32_MAX;
    CHECK(plp_group_sample(stack, sizes, 2));
    if (f < 6)
    {
      plp_frame();
    }
  }
  plp_shutdown();
  auto capture = Capture::Load(config.capture_path);
  CHECK(capture && capture->GetGroups().size() == 3);
  if (!capture || capture->GetGroups().size() != 3)
  {
    return;
  }
  capture->groupViews[2] = GroupSelection{2, 0, 1, 1, 2};
  capture->groupSelection = GroupSelection{0, 1, 0, 5, 6};
  for (auto format : {FileFormat::V2, FileFormat::V3, FileFormat::V3Zstd})
  {
    CHECK(capture->Save("view-replay.plprof", nullptr, format));
    auto replay = Capture::Load("view-replay.plprof");
    CHECK(replay && replay->GetGroups().size() == 3);
    if (!replay || replay->GetGroups().size() != 3)
    {
      continue;
    }
    CHECK(replay->groupSelection && replay->groupSelection->slot == 0 && replay->groupSelection->metric == 1);
    CHECK(replay->groupViews[2] && replay->groupViews[2]->row == 1 && replay->groupViews[2]->first == 5);
    const auto& groups = replay->GetGroups();
    CHECK_EQ(groups[0].desc.Presentation(0), Lanes);
    CHECK_EQ(groups[1].desc.Presentation(0), Reference);
    CHECK_EQ(groups[2].desc.Presentation(0), Stacked);
    CHECK(groups[0].samples.size() == 5 && groups[1].samples.size() == 6 && groups[2].samples.size() == 6);
    if (groups[0].samples.size() != 5 || groups[1].samples.empty() || groups[2].samples.empty())
    {
      continue;
    }
    CHECK_EQ(groups[0].Run(1, 0).second, 2u);
    CHECK_EQ(groups[0].Run(2, 0).first, 4u);
    CHECK_EQ(groups[0].Run(2, 0).second, 4u);
    CHECK_EQ(groups[0].Run(4, 0).first, 5u);
    CHECK_EQ(groups[0].Run(4, 1).first, 4u);
    CHECK_EQ(groups[1].Value(groups[1].samples.front(), 0, 0), 2.25);
    CHECK_EQ(groups[1].Value(groups[1].samples.front(), 0, 1), 1.5);
    CHECK_EQ(groups[2].Total(groups[2].samples.front(), 0), 8589934590.0);
    CHECK_EQ(groups[1].desc.Presentation(1), Heatmap);
    CHECK_EQ(groups[1].Value(groups[1].samples.front(), 0, 1), 1.5);
    auto desc = groups[1].desc;
    desc.metrics.resize(1);
    CHECK_EQ(desc.Presentation(0), 0);
    desc.metrics[0].views = both | 128;
    CHECK(desc.metrics[0].Supported() && !desc.Presentation(0));
  }

  // Bypass the SDK. Invalid lanes must not consume the frame or poison its successor.
  capture->OnFrame(Frame{7});
  std::vector<std::uint8_t> bytes;
  Writer writer(bytes);
  for (float other : {1.0f, 0.25f, 0.0f})
  {
    writer.BeginPacket(PacketType::Group);
    writer.U8(1);
    writer.U8(2);
    writer.U8(0);
    writer.U64(7);
    writer.F32(1);
    writer.F32(other);
    writer.F32(0);
    writer.F32(0);
    writer.EndPacket();
  }
  CHECK(capture->Feed(bytes).Ok());
  CHECK_EQ(capture->SkippedGroups(), 2u);
  const auto& g = capture->GetGroups()[0];
  CHECK_EQ(g.samples.size(), 6u);
  if (!g.samples.empty())
  {
    CHECK_EQ(g.StateAt(g.samples.back(), 1), -1);
  }
}
