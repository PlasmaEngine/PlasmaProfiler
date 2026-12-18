// The timeline: one lane per thread and per GPU queue, scopes as nested blocks over time. The wheel zooms around the
// mouse, dragging pans, and the frames next to the selection stay visible so it can be panned past its ends.
#include <Viewer/ViewerApp.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ppv
{
  namespace
  {
    constexpr float kToolbarHeight = 44.0f;
    constexpr float kRulerHeight = 24.0f;
    constexpr float kLaneHeader = 22.0f;
    constexpr float kRowHeight = 18.0f;
    constexpr float kLanePad = 6.0f;
    constexpr float kMinLabelWidth = 34.0f;
    constexpr double kMinSpanUs = 20.0;
    constexpr int kMaxDepth = 64;
    const char* const kShadeNames[] = {"Shade by name", "Shade by slowness"};

    struct Lane
    {
      std::uint64_t threadId = 0;
      bool gpu = false;
      pprf::GpuQueue queue = pprf::GpuQueue::Graphics;
      std::string label;
      int rows = 0;
      float y = 0;
      float height = 0;
      bool folded = false;
    };

    /// A round step (1, 2 or 5 times a power of ten) of at least 'minimum'.
    double NiceStep(double minimum)
    {
      const double power = std::pow(10.0, std::floor(std::log10(std::max(minimum, 1e-9))));
      const double f = minimum / power;
      return (f <= 1.0 ? 1.0 : f <= 2.0 ? 2.0 : f <= 5.0 ? 5.0 : 10.0) * power;
    }
  } // namespace

  void ViewerApp::FitTimeline()
  {
    m_fTlSpanUs = 0;
  }

  void ViewerApp::DrawTimelinePage(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    Session& s = *m_Session;
    const plUiInputState& input = m_Ui.GetInput();
    const auto& frames = s.Frames();

    // --- toolbar ---
    {
      float x = rect.x + 12.0f;
      const float y = rect.y + 8.0f;
      m_Ui.Segmented(m_Ui.GetId("TlShade"), plUiRect(x, y, 280.0f, 28.0f), std::span(kShadeNames), m_uiTlShade);
      x += 288.0f;
      if (ToolButton(x, y, "Fit selection", plUiButtonStyle::Quiet))
        m_fTlSpanUs = 0;
      const char* hint = m_uiTlShade == 1 ? "Red means a call took longer than this scope usually does." : "Scroll to zoom, drag to pan, double-click a scope to zoom to it.";
      Text(plUiRect(x + 4.0f, y, rect.x + rect.width - x - 16.0f, 28.0f), hint, 12.0f, T.m_TextFaint, plUiTextHAlign::Right);
    }

    const plUiRect ruler(rect.x, rect.y + kToolbarHeight, rect.width, kRulerHeight);
    const plUiRect area(rect.x, ruler.y + kRulerHeight, rect.width, rect.height - kToolbarHeight - kRulerHeight);
    if (area.height < 20.0f || area.width < 20.0f)
      return;

    // --- time window ---
    const double baseUs = static_cast<double>(s.FrameBeginUs(s.selFirst));
    if (m_fTlSpanUs <= 0 || m_uiTlFitFirst != s.selFirst || m_uiTlFitLast != s.selLast)
    {
      m_uiTlFitFirst = s.selFirst;
      m_uiTlFitLast = s.selLast;
      const double lastSpan = s.selFirst == s.selLast ? static_cast<double>(std::max<std::uint32_t>(frames[s.selLast].frame.cpuUs, 100)) : static_cast<double>(s.FrameSpanUs(s.selLast));
      const double total = std::max(lastSpan, static_cast<double>(s.FrameBeginUs(s.selLast)) - baseUs + lastSpan);
      m_fTlStartUs = -total * 0.02;
      m_fTlSpanUs = total * 1.04;
    }

    const double pxPerUs = static_cast<double>(area.width) / m_fTlSpanUs;
    const auto xOf = [&](double us) { return area.x + static_cast<float>((us - m_fTlStartUs) * pxPerUs); };

    // frames that overlap the window
    const double t0 = baseUs + m_fTlStartUs;
    const double t1 = t0 + m_fTlSpanUs;
    std::size_t vFirst = static_cast<std::size_t>(std::upper_bound(frames.begin(), frames.end(), t0, [](double t, const pprf::FrameRecord& f) { return t < static_cast<double>(f.frame.beginUs); }) - frames.begin());
    vFirst = vFirst > 0 ? vFirst - 1 : 0;
    std::size_t vEnd = vFirst;
    while (vEnd < frames.size() && static_cast<double>(frames[vEnd].frame.beginUs) < t1)
      ++vEnd;
    if (vEnd == vFirst)
      vEnd = std::min(vFirst + 1, frames.size());

    // --- lanes: threads in the capture's order with the main thread first, then the GPU queues ---
    std::vector<Lane> lanes;
    const std::uint64_t mainThread = s.MainThread();
    const auto addThread = [&](std::uint64_t id)
    {
      Lane lane;
      lane.threadId = id;
      lane.label = ThreadLabel(id);
      lane.folded = m_TlFolded.count(id) != 0;
      lanes.push_back(lane);
    };
    if (mainThread != 0)
      addThread(mainThread);
    for (const pprf::ThreadEntry& t : s.cap.GetThreads())
    {
      if (t.threadId != mainThread)
        addThread(t.threadId);
    }
    const std::size_t threadLanes = lanes.size();

    const auto laneOfThread = [&](std::uint64_t id) -> Lane*
    {
      for (std::size_t i = 0; i < lanes.size(); ++i)
      {
        if (!lanes[i].gpu && lanes[i].threadId == id)
          return &lanes[i];
      }
      if (lanes.size() > 200)
        return nullptr;
      addThread(id); // a thread the capture never announced
      return &lanes.back();
    };

    for (std::size_t slot = vFirst; slot < vEnd; ++slot)
    {
      for (const pprf::ScopesPacket& p : frames[slot].threadScopes)
      {
        Lane* lane = laneOfThread(p.threadId);
        if (lane == nullptr)
          continue;
        for (const pprf::Scope& sc : p.scopes)
          lane->rows = std::max(lane->rows, std::min<int>(sc.depth, kMaxDepth - 1) + 1);
      }
    }
    PLUI_IGNORE_UNUSED(threadLanes);

    // GPU passes carry no depth, so they nest by time on each queue: a pass inside another one's span sits a row below
    // it (RENDER FRAME, then a view, then its passes). A pass belongs to the frame that recorded it (plp_gpu_frame) but
    // runs a few frames later on the GPU, so passes in the window can come from frames that start before it.
    struct GpuBlock
    {
      std::size_t slot = 0;
      const pprf::GpuPass* pass = nullptr;
      std::uint32_t index = 0;
      int queue = 0;
      double begin = 0;
      double end = 0;
      int depth = 0;
    };
    constexpr std::size_t kGpuLagFrames = 16;
    const std::size_t gpuFirst = vFirst > kGpuLagFrames ? vFirst - kGpuLagFrames : 0;
    std::vector<GpuBlock> gpuBlocks;
    for (std::size_t slot = gpuFirst; slot < vEnd; ++slot)
    {
      const double frameBegin = static_cast<double>(frames[slot].frame.beginUs) - baseUs;
      for (const pprf::GpuPacket& p : frames[slot].gpu)
      {
        for (std::size_t i = 0; i < p.passes.size(); ++i)
        {
          const pprf::GpuPass& pass = p.passes[i];
          if ((pass.flags & pprf::GpuPassFlags::NoGpuTiming) != 0)
            continue;
          GpuBlock block;
          block.slot = slot;
          block.pass = &pass;
          block.index = static_cast<std::uint32_t>(i);
          block.queue = static_cast<int>(pass.queue);
          block.begin = frameBegin + pass.beginDeltaUs;
          block.end = block.begin + pass.durationUs;
          gpuBlocks.push_back(block);
        }
      }
    }
    // parents first: earlier begin, then the longer pass
    std::stable_sort(gpuBlocks.begin(), gpuBlocks.end(), [](const GpuBlock& a, const GpuBlock& b)
      {
        if (a.queue != b.queue)
          return a.queue < b.queue;
        if (a.begin != b.begin)
          return a.begin < b.begin;
        return a.end > b.end;
      });

    int gpuRows[256] = {}; // Preserve unfamiliar queue IDs instead of aliasing known queues.
    {
      // the times are whole microseconds, so a child may end up to 1 µs after its parent
      constexpr double kNestSlackUs = 1.0;
      std::vector<double> openEnds;
      int queue = -1;
      for (GpuBlock& block : gpuBlocks)
      {
        if (block.queue != queue)
        {
          queue = block.queue;
          openEnds.clear();
        }
        while (!openEnds.empty() && !(block.begin < openEnds.back() && block.end <= openEnds.back() + kNestSlackUs))
          openEnds.pop_back();
        block.depth = static_cast<int>(openEnds.size());
        openEnds.push_back(block.end);

        if (block.end >= m_fTlStartUs && block.begin <= m_fTlStartUs + m_fTlSpanUs)
          gpuRows[block.queue] = std::max(gpuRows[block.queue], std::min(block.depth, kMaxDepth - 1) + 1);
      }
    }

    for (int q = 0; q < 256; ++q)
    {
      if (gpuRows[q] == 0)
        continue;
      Lane lane;
      lane.gpu = true;
      lane.queue = static_cast<pprf::GpuQueue>(q);
      lane.threadId = 0xFFFF0000ull + static_cast<std::uint64_t>(q);
      lane.label = std::string("GPU ") + pprf::ToString(lane.queue);
      if (q > static_cast<int>(pprf::GpuQueue::Transfer))
        lane.label += " " + std::to_string(q);
      lane.rows = gpuRows[q];
      lane.folded = m_TlFolded.count(lane.threadId) != 0;
      lanes.push_back(lane);
    }
    // threads without scopes in view take no room
    lanes.erase(std::remove_if(lanes.begin(), lanes.end(), [](const Lane& l) { return l.rows == 0; }), lanes.end());

    float contentHeight = 4.0f;
    for (Lane& lane : lanes)
    {
      lane.y = contentHeight;
      lane.height = kLaneHeader + (lane.folded ? 0.0f : static_cast<float>(lane.rows) * kRowHeight + kLanePad);
      contentHeight += lane.height;
    }
    m_fTlScrollY = std::clamp(m_fTlScrollY, 0.0f, std::max(0.0f, contentHeight - area.height));

    // --- ruler ---
    b.AddRect(ruler, T.m_Surface);
    m_Ui.HLine(ruler.x, ruler.y + ruler.height - 1.0f, ruler.width, T.m_Line);
    b.PushClip(ruler);
    {
      const double step = NiceStep(90.0 / pxPerUs);
      // one unit for the whole ruler, picked from the largest time in view, with just enough decimals to tell ticks apart
      const double largest = std::max(std::abs(m_fTlStartUs), std::abs(m_fTlStartUs + m_fTlSpanUs));
      const double unitUs = largest >= 2.0e6 ? 1.0e6 : largest >= 2000.0 ? 1000.0 : 1.0;
      const char* unitName = unitUs == 1.0e6 ? " s" : unitUs == 1000.0 ? " ms" : " \xC2\xB5s";
      const int decimals = std::clamp(static_cast<int>(std::ceil(-std::log10(step / unitUs) - 1e-9)), 0, 4);
      for (double t = std::ceil(m_fTlStartUs / step) * step; t < m_fTlStartUs + m_fTlSpanUs; t += step)
      {
        const float x = plUiMath::Round(xOf(t));
        b.AddRect(plUiRect(x, ruler.y + ruler.height - 6.0f, 1.0f, 6.0f), T.m_LineStrong);
        const double shown = std::abs(t) < step * 0.5 ? 0.0 : t;
        char label[48];
        snprintf(label, sizeof(label), "%.*f%s", decimals, shown / unitUs, unitName);
        Mono(plUiRect(x + 4.0f, ruler.y, 90.0f, ruler.height - 2.0f), shown == 0.0 ? std::string("0") : std::string(label), 10.5f, T.m_TextFaint);
      }
    }
    b.PopClip();

    // --- lanes ---
    b.PushClip(area);
    const double budgetUs = s.BudgetMs() * 1000.0;
    const float pxPerFrame = static_cast<float>(static_cast<double>(s.FrameSpanUs(std::min(vFirst, frames.size() - 1))) * pxPerUs);

    // frame boundaries, the idle part of each frame and frames over the budget
    for (std::size_t slot = vFirst; slot < vEnd; ++slot)
    {
      const double begin = static_cast<double>(frames[slot].frame.beginUs) - baseUs;
      const double cpuUs = frames[slot].frame.cpuUs;
      const double spanUs = static_cast<double>(s.FrameSpanUs(slot));
      const float x = xOf(begin);
      const float xCpu = xOf(begin + cpuUs);
      const float xEnd = xOf(begin + spanUs);
      if (xEnd - xCpu > 1.0f)
        b.AddRect(plUiRect(xCpu, area.y, xEnd - xCpu, area.height), Color(12, 12, 13, 255));
      if (cpuUs > budgetUs)
        b.AddRect(plUiRect(xOf(begin + budgetUs), area.y, xCpu - xOf(begin + budgetUs), area.height), plUiTheme::Mix(T.m_Field, T.m_Error, 0.09f));
      if (pxPerFrame > 12.0f)
        b.AddRect(plUiRect(plUiMath::Round(x), area.y, 1.0f, area.height), slot >= s.selFirst && slot <= s.selLast + 1 ? T.m_LineStrong : T.m_Line);
    }

    const plUiVec2 mouse = input.m_vMousePos;
    const bool mouseInArea = m_Ui.IsHot(area);
    struct Hit
    {
      bool valid = false;
      std::size_t slot = 0;
      const pprf::ScopesPacket* packet = nullptr;
      const pprf::GpuPass* pass = nullptr;
      std::uint32_t index = 0;
      std::uint64_t laneId = 0;
      double beginUs = 0;
      double durationUs = 0;
    } hit;

    std::vector<float> lastX(lanes.size() * kMaxDepth, -1e9f);
    std::vector<std::uint32_t> selfUs;
    const bool lowDetail = pxPerFrame < 2.0f;

    const auto drawBlock = [&](const plUiRect& r, std::uint32_t nameId, Color fill, bool selectedName, bool selectedInstance, bool straddle)
    {
      const plUiRect body(r.x, r.y, r.width > 3.0f ? r.width - 1.0f : r.width, r.height - 1.0f);
      b.AddRect(body, fill);
      if (selectedName && m_uiTlShade == 1)
        b.AddRectOutline(body, T.m_Accent, 1.0f, 0.0f);
      if (selectedInstance)
        b.AddRectOutline(body, T.m_Text, 1.5f, 0.0f);
      if (straddle && body.width > 8.0f)
      {
        // a torn left edge: the scope began in an earlier frame
        const float h = body.height / 3.0f;
        for (int k = 0; k < 3; ++k)
        {
          const plUiVec2 tri[] = {plUiVec2(body.x, body.y + h * static_cast<float>(k)), plUiVec2(body.x + 4.0f, body.y + h * (static_cast<float>(k) + 0.5f)), plUiVec2(body.x, body.y + h * static_cast<float>(k + 1))};
          b.AddTriangles(std::span(tri), T.m_Field);
        }
      }
      if (body.width >= kMinLabelWidth)
      {
        const float left = std::max(body.x, area.x) + 5.0f;
        const float right = body.x + body.width - 3.0f;
        if (right - left > 20.0f)
        {
          b.PushClip(plUiRect(left, body.y, right - left, body.height));
          const bool onAccent = selectedName && m_uiTlShade == 0;
          Text(plUiRect(left, body.y, 600.0f, body.height), s.Name(nameId), 11.5f, onAccent ? T.m_OnAccent : T.m_Text, plUiTextHAlign::Left, onAccent ? plUiFontSlot::SemiBold : plUiFontSlot::Body);
          b.PopClip();
        }
      }
    };

    for (std::size_t slot = vFirst; slot < vEnd; ++slot)
    {
      const pprf::FrameRecord& f = frames[slot];
      const double frameBegin = static_cast<double>(f.frame.beginUs) - baseUs;

      for (const pprf::ScopesPacket& p : f.threadScopes)
      {
        std::size_t laneIndex = 0;
        while (laneIndex < lanes.size() && (lanes[laneIndex].gpu || lanes[laneIndex].threadId != p.threadId))
          ++laneIndex;
        if (laneIndex == lanes.size() || lanes[laneIndex].folded)
          continue;
        const Lane& lane = lanes[laneIndex];
        const float laneTop = area.y + lane.y + kLaneHeader - m_fTlScrollY;
        if (laneTop > area.y + area.height || laneTop + lane.height < area.y)
          continue;

        if (m_uiTlShade == 1)
          ComputeSelfUs(p, selfUs);

        for (std::size_t i = 0; i < p.scopes.size(); ++i)
        {
          const pprf::Scope& sc = p.scopes[i];
          const int depth = std::min<int>(sc.depth, kMaxDepth - 1);
          if (lowDetail && depth > 1)
            continue;
          const double begin = frameBegin + sc.beginDeltaUs;
          const float x0 = xOf(begin);
          const float x1 = xOf(begin + sc.durationUs);
          if (x1 < area.x || x0 > area.x + area.width)
            continue;

          const float w = std::max(x1 - x0, 1.0f);
          if (w < 1.5f)
          {
            // many tiny scopes on the same pixel draw once
            float& last = lastX[laneIndex * kMaxDepth + static_cast<std::size_t>(depth)];
            if (std::floor(x0) == last)
              continue;
            last = std::floor(x0);
          }

          const plUiRect r(x0, laneTop + static_cast<float>(depth) * kRowHeight, w, kRowHeight);
          const bool selectedName = !s.selQueue && sc.nameId == s.selName && s.selName != 0;
          const bool selectedInstance = !m_SelInstance.gpu && m_SelInstance.slot == slot && m_SelInstance.threadId == p.threadId && m_SelInstance.index == i;
          const bool straddle = (sc.flags & pprf::ScopeFlags::Straddle) != 0;

          Color fill;
          if (m_uiTlShade == 1)
          {
            const float median = straddle ? 0.0f : s.MedianSelfMs(sc.nameId);
            const float ratio = median > 0.0005f ? (selfUs[i] / 1000.0f) / median : 1.0f;
            fill = plUiTheme::Mix(Color(58, 58, 63, 255), T.m_Error, std::clamp((ratio - 1.3f) / 2.5f, 0.0f, 1.0f));
          }
          else
            fill = selectedName ? T.m_Accent : NameShade(sc.nameId);

          const bool hovered = mouseInArea && mouse.x >= r.x && mouse.x < r.x + r.width && mouse.y >= r.y && mouse.y < r.y + r.height;
          if (hovered)
          {
            hit.valid = true;
            hit.slot = slot;
            hit.packet = &p;
            hit.pass = nullptr;
            hit.index = static_cast<std::uint32_t>(i);
            hit.laneId = p.threadId;
            hit.beginUs = begin;
            hit.durationUs = sc.durationUs;
            if (!(selectedName && m_uiTlShade == 0))
              fill = plUiTheme::Mix(fill, T.m_Text, 0.18f);
          }
          drawBlock(r, sc.nameId, fill, selectedName, selectedInstance, straddle);
        }
      }
    }

    for (const GpuBlock& block : gpuBlocks)
    {
      const pprf::GpuPass& pass = *block.pass;
      if (lowDetail && block.depth > 1)
        continue;
      std::size_t laneIndex = 0;
      while (laneIndex < lanes.size() && !(lanes[laneIndex].gpu && lanes[laneIndex].queue == pass.queue))
        ++laneIndex;
      if (laneIndex == lanes.size() || lanes[laneIndex].folded)
        continue;
      const Lane& lane = lanes[laneIndex];

      const float x0 = xOf(block.begin);
      const float x1 = xOf(block.end);
      if (x1 < area.x || x0 > area.x + area.width)
        continue;

      const float w = std::max(x1 - x0, 1.0f);
      const int depth = std::min(block.depth, kMaxDepth - 1);
      if (w < 1.5f)
      {
        // many tiny passes on the same pixel draw once
        float& last = lastX[laneIndex * kMaxDepth + static_cast<std::size_t>(depth)];
        if (std::floor(x0) == last)
          continue;
        last = std::floor(x0);
      }

      const plUiRect r(x0, area.y + lane.y + kLaneHeader - m_fTlScrollY + static_cast<float>(depth) * kRowHeight, w, kRowHeight);
      const bool selectedName = s.MatchesGpu(pass.nameId, pass.queue) && s.selName != 0;
      const bool selectedInstance = m_SelInstance.gpu && m_SelInstance.slot == block.slot && m_SelInstance.index == block.index && m_SelInstance.threadId == lane.threadId;
      Color fill = selectedName && m_uiTlShade == 0 ? T.m_Accent : NameShade(pass.nameId);
      const bool hovered = mouseInArea && mouse.x >= r.x && mouse.x < r.x + r.width && mouse.y >= r.y && mouse.y < r.y + r.height;
      if (hovered)
      {
        hit.valid = true;
        hit.slot = block.slot;
        hit.packet = nullptr;
        hit.pass = &pass;
        hit.index = block.index;
        hit.laneId = lane.threadId;
        hit.beginUs = block.begin;
        hit.durationUs = pass.durationUs;
        if (!(selectedName && m_uiTlShade == 0))
          fill = plUiTheme::Mix(fill, T.m_Text, 0.18f);
      }
      drawBlock(r, pass.nameId, fill, selectedName, selectedInstance, false);
    }

    // lane headers on top of the blocks, so the names stay readable while panning
    for (const Lane& lane : lanes)
    {
      const float y = area.y + lane.y - m_fTlScrollY;
      if (y > area.y + area.height || y + kLaneHeader < area.y)
        continue;
      m_Ui.HLine(area.x, y, area.width, T.m_Line);
      const float labelW = TextWidth(lane.label, 11.5f, plUiFontSlot::SemiBold) + 34.0f;
      const plUiRect header(area.x + 6.0f, y + 3.0f, labelW, kLaneHeader - 5.0f);
      bool hovered = false;
      if (m_Ui.ButtonBehavior(m_Ui.GetId(0x7A000000ull + lane.threadId), header, &hovered))
      {
        if (lane.folded)
          m_TlFolded.erase(lane.threadId);
        else
          m_TlFolded.insert(lane.threadId);
      }
      b.AddRect(header, hovered ? T.m_Raised : T.m_Field, 4.0f);
      b.AddPath(lane.folded ? plUiIcons::kChevronRight : plUiIcons::kChevronDown, plUiRect(header.x + 6.0f, header.y + 4.5f, 8.0f, 8.0f), T.m_TextDim);
      Text(plUiRect(header.x + 20.0f, header.y, labelW, header.height), lane.label, 11.5f, lane.threadId == mainThread ? T.m_Text : T.m_TextDim, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    }

    // frame numbers along the bottom edge
    if (pxPerFrame > 64.0f)
    {
      for (std::size_t slot = vFirst; slot < vEnd; ++slot)
      {
        const float x = xOf(static_cast<double>(frames[slot].frame.beginUs) - baseUs);
        Mono(plUiRect(x + 5.0f, area.y + area.height - 18.0f, 120.0f, 14.0f), "frame " + FmtCount(frames[slot].frame.frameIndex), 10.5f, T.m_TextFaint);
      }
    }
    b.PopClip();

    if (lanes.empty())
      EmptyState(area, "No scopes in these frames", "These frames have frame times only. Raise the detail level to Frame or Full, or add scopes to the application with PLP_SCOPE or PLP_SCOPE_BEGIN.");

    // --- input ---
    const plUiRect canvas(area.x, ruler.y, area.width, area.height + kRulerHeight);
    const plUiId id = m_Ui.GetId("TimelineCanvas");
    bool hovered = false, held = false;
    const bool clicked = m_Ui.ButtonBehavior(id, canvas, &hovered, &held);
    if (held && input.m_bMousePressed)
    {
      m_vTlPress = mouse;
      m_bTlDragging = false;
      m_TlPressInstance = Instance();
      m_uiTlPressName = 0;
      if (hit.valid)
      {
        m_uiTlPressName = hit.packet != nullptr ? hit.packet->scopes[hit.index].nameId : hit.pass->nameId;
        m_TlPressInstance.slot = hit.slot;
        m_TlPressInstance.threadId = hit.laneId;
        m_TlPressInstance.index = hit.index;
        m_TlPressInstance.gpu = hit.pass != nullptr;
        m_TlPressQueue = hit.pass ? std::optional(hit.pass->queue) : std::nullopt;
      }
      if (input.m_uiClickCount == 2 && hit.valid)
      {
        // zoom to the scope under the mouse
        m_fTlStartUs = hit.beginUs - hit.durationUs * 0.1;
        m_fTlSpanUs = std::max(hit.durationUs * 1.2, kMinSpanUs);
      }
    }
    else if (held)
    {
      const plUiVec2 delta = mouse - m_vTlPress;
      if (!m_bTlDragging && (std::abs(delta.x) > 3.0f || std::abs(delta.y) > 3.0f))
        m_bTlDragging = true;
      if (m_bTlDragging)
      {
        m_fTlStartUs -= static_cast<double>(delta.x) / pxPerUs;
        m_fTlScrollY -= delta.y;
        m_vTlPress = mouse;
        m_Ui.SetCursor(plUiCursor::Hand);
      }
    }
    if (clicked && !m_bTlDragging)
    {
      if (m_TlPressInstance.IsValid())
      {
        SelectScope(m_uiTlPressName, m_TlPressQueue);
        m_SelInstance = m_TlPressInstance;
        s.follow = false;
      }
      else
        SelectScope(0);
    }

    if (mouseInArea && !input.m_vWheel.IsZero())
    {
      if (input.m_Modifiers.m_bShift)
        m_fTlScrollY -= input.m_vWheel.y;
      else if (input.m_vWheel.y != 0.0f)
      {
        const double zoom = input.m_vWheel.y > 0.0f ? 0.8 : 1.25;
        const double anchor = m_fTlStartUs + static_cast<double>(mouse.x - area.x) / pxPerUs;
        const double maxSpan = static_cast<double>(frames.back().frame.beginUs - frames.front().frame.beginUs) + static_cast<double>(s.FrameSpanUs(frames.size() - 1)) * 2.0 + 1000.0;
        const double span = std::clamp(m_fTlSpanUs * zoom, kMinSpanUs, maxSpan);
        m_fTlStartUs = anchor - (anchor - m_fTlStartUs) * (span / m_fTlSpanUs);
        m_fTlSpanUs = span;
      }
    }

    // --- hover read-out ---
    if (hit.valid && !m_bTlDragging)
    {
      if (hit.packet != nullptr)
      {
        ComputeSelfUs(*hit.packet, selfUs);
        const pprf::Scope& sc = hit.packet->scopes[hit.index];
        const float median = s.MedianSelfMs(sc.nameId);
        std::string line2 = ThreadLabel(hit.packet->threadId) + " \xC2\xB7 frame " + FmtCount(frames[hit.slot].frame.frameIndex);
        if ((sc.flags & pprf::ScopeFlags::Straddle) != 0)
          line2 += " \xC2\xB7 began in an earlier frame";
        std::string line1 = FmtMs(sc.durationUs / 1000.0) + " \xC2\xB7 self " + FmtMs(selfUs[hit.index] / 1000.0);
        if (median > 0.0f)
          line1 += " (usually " + FmtMs(median) + ")";
        HoverCard(s.Name(sc.nameId), line1, line2);
      }
      else
      {
        std::string line2 = FmtCount(hit.pass->draws) + " draws";
        if (hit.pass->dispatches > 0)
          line2 += " \xC2\xB7 " + FmtCount(hit.pass->dispatches) + " dispatches";
        line2 += " \xC2\xB7 recorded on the CPU in " + FmtMs(hit.pass->cpuRecordUs / 1000.0);
        HoverCard(s.Name(hit.pass->nameId), FmtMs(hit.pass->durationUs / 1000.0) + " on GPU " + pprf::ToString(hit.pass->queue), line2);
      }
    }
  }
} // namespace ppv
