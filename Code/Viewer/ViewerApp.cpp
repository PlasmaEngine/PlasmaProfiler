#include <Viewer/ViewerApp.h>

#include <UiBase/UiLog.h>
#include <UiPlatformWin32/UiPlatformShell.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>

namespace ppv
{
  namespace
  {
    constexpr float kTitleHeight = 44.0f;
    constexpr float kRibbonHeight = 116.0f;
    constexpr float kLedgerHeight = 48.0f;
    constexpr float kRailWidth = 172.0f;
    constexpr float kStatusHeight = 26.0f;
    constexpr std::size_t kMaxRecent = 8;
    constexpr std::uint16_t kDefaultPort = 8086;

    const char* const kPageNames[] = {"Timeline", "Scopes", "GPU passes", "Counters", "Samples", "Markers", "Hitches", "Memory", "Leaks", "Compare"};
    const char* const kDetailNames[] = {"Summary", "Frame", "Full", "Deep"};
    const plUiFileFilter kCaptureFilter[] = {{"Plasma Profiler captures", "*.plprof"}, {"All files", "*.*"}};

    plUiStringView SV(std::string_view s)
    {
      return plUiStringView(s.data(), static_cast<std::uint32_t>(s.size()));
    }

    std::filesystem::path PathFromUtf8(const std::string& text)
    {
      return std::filesystem::path(std::u8string(text.begin(), text.end()));
    }

    std::string PathToUtf8(const std::filesystem::path& path)
    {
      const std::u8string text = path.u8string();
      return std::string(text.begin(), text.end());
    }

    bool WriteBmp(const char* szPath, const plUiReadbackImage& img)
    {
      if (!img.IsValid())
        return false;
      const std::uint32_t w = img.m_uiWidth;
      const std::uint32_t h = img.m_uiHeight;
      const std::uint32_t stride = (w * 3 + 3u) & ~3u;
      const std::uint32_t imageBytes = stride * h;
      std::vector<unsigned char> bmp(54u + imageBytes, 0);
      const auto put32 = [&bmp](std::size_t at, std::uint32_t v) { memcpy(&bmp[at], &v, 4); };
      bmp[0] = 'B';
      bmp[1] = 'M';
      put32(2, 54u + imageBytes);
      put32(10, 54u);
      put32(14, 40u);
      put32(18, w);
      put32(22, h);
      bmp[26] = 1;
      bmp[28] = 24;
      put32(34, imageBytes);
      for (std::uint32_t y = 0; y < h; ++y)
      {
        unsigned char* row = bmp.data() + 54u + static_cast<std::size_t>(h - 1 - y) * stride;
        for (std::uint32_t x = 0; x < w; ++x)
        {
          const plUiColor8 px = img.GetPixel(x, y);
          row[x * 3 + 0] = px.b;
          row[x * 3 + 1] = px.g;
          row[x * 3 + 2] = px.r;
        }
      }
      FILE* file = nullptr;
      if (fopen_s(&file, szPath, "wb") != 0 || file == nullptr)
        return false;
      const bool ok = fwrite(bmp.data(), 1, bmp.size(), file) == bmp.size();
      fclose(file);
      return ok;
    }
  } // namespace

  ViewerApp::ViewerApp(plUiApp& ref_app)
    : m_App(ref_app)
    , m_Ui(ref_app.GetContext())
  {
  }

  ViewerApp::~ViewerApp()
  {
    m_Session.reset();
    m_Baseline.reset();
    if (m_SwapChain != plUiInvalidSwapChainId)
      m_App.GetBackend().DestroySwapChain(m_SwapChain);
  }

  void ViewerApp::Initialize(const Options& options)
  {
    // PlasmaUI's dark theme with the profiler's own accent, Arc cyan.
    m_Theme = plUiTheme::Resolve(false, plUiAccent::Cyan);
    m_Theme.m_Accent = Color(47, 211, 247, 255);
    m_Theme.m_AccentInk = m_Theme.m_Accent;
    m_Theme.m_OnAccent = Color(17, 17, 18, 255);
    m_Theme.m_FocusRing = m_Theme.m_Accent;
    m_App.SetTheme(m_Theme);

    m_bHeadless = !options.snapshotPath.empty();
    m_Size = options.size;
    m_Page = static_cast<Page>(std::min<std::uint32_t>(options.page, static_cast<std::uint32_t>(Page::Count) - 1));
    m_ConnectAddress.SetText("localhost:8086");
    m_Toasts.m_fWidth = 380.0f;

    RegisterActions();

    if (!m_bHeadless)
    {
      std::string key;
      for (std::size_t i = 0; i < kMaxRecent; ++i)
      {
        key = std::format("Recent{}", i);
        const plUiString path = m_App.GetSettings().GetString(key);
        if (!path.empty())
          m_Recent.push_back(path.c_str());
      }
      m_fInspectorWidth = static_cast<float>(m_App.GetSettings().GetFloat("InspectorWidth", 340.0));
    }

    if (options.demo)
      SetSession(Session::Demo());
    if (options.sampleDemo)
      OpenNative({});
    if (!options.openPath.empty())
      OpenFile(options.openPath, false);
    if (!options.host.empty())
      ConnectTo(options.host);
    if (options.compareDemo)
      m_Baseline = Session::Demo(7, 0.8);

    if (m_Session)
    {
      if (options.selFirst >= 0)
        m_Session->Select(static_cast<std::size_t>(options.selFirst), static_cast<std::size_t>(std::max(options.selLast, options.selFirst)));
      if (!options.scope.empty())
        m_Session->selName = m_Session->cap.FindString(options.scope);
    }
    if (options.tab >= 0)
    {
      const std::uint32_t tab = static_cast<std::uint32_t>(options.tab);
      m_uiInspectorTab = tab;
      m_uiScopesMode = tab % 2;
      m_uiSamplesMode = tab % 2;
      m_uiTlShade = tab % 2;
      m_uiCompareKind = tab % 2;
      if (m_Page == Page::Memory)
      {
        m_Memory.track = tab % 2;
        m_Memory.mode = (tab / 2) % 2;
      }
    }
    if (options.mouseX >= 0.0f)
      m_SnapshotInput.m_vMousePos = plUiVec2(options.mouseX, options.mouseY);
  }

  int ViewerApp::RunInteractive()
  {
    EnableDrops(true);
    const int code = m_App.Run(std::bind_front(&ViewerApp::OnFrame, this));
    EnableDrops(false);

    std::string key;
    for (std::size_t i = 0; i < kMaxRecent; ++i)
    {
      key = std::format("Recent{}", i);
      m_App.GetSettings().SetString(key, i < m_Recent.size() ? SV(m_Recent[i]) : plUiStringView());
    }
    m_App.GetSettings().SetFloat("InspectorWidth", m_fInspectorWidth);
    return code;
  }

  int ViewerApp::RunSnapshot(const Options& options)
  {
    const char* szPath = options.snapshotPath.c_str();
    const std::uint32_t uiWaitMs = options.waitMs;
    const bool bStopCapture = options.stopCapture;
    if (!options.dropPath.empty())
    {
      if (!TestDrop(PathFromUtf8(options.dropPath)))
        return 1;
      ProcessDrop();
      if (m_Session && options.selFirst >= 0)
        m_Session->Select(static_cast<std::size_t>(options.selFirst), static_cast<std::size_t>(std::max(options.selLast, options.selFirst)));
    }

    // Live sessions get time to receive data, optionally with a Stop capture in the middle, so the snapshot can show it.
    const auto receive = [this](std::uint32_t uiMs)
    {
      for (std::uint32_t waited = 0; waited < uiMs && m_Session; waited += 25)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        m_Session->Pump();
      }
    };
    receive(uiWaitMs);
    if (!options.group.empty())
    {
      if (!m_Session)
        return 1;
      const auto& groups = m_Session->cap.GetGroups();
      const auto it = std::find_if(groups.begin(), groups.end(), [&](const auto& g) { return g.desc.id == options.group; });
      if (it == groups.end() || it->samples.empty())
        return 1;
      OpenGroup(static_cast<std::size_t>(it - groups.begin()));
      if (options.selFirst >= 0)
        SelectFrames(options.selFirst, std::max(options.selFirst, options.selLast));
    }
    if (m_Session && m_Session->IsLive())
    {
      plUiLog::Info("Plasma Profiler: live, {} frames kept in {} bytes.", static_cast<std::uint64_t>(m_Session->FrameCount()), static_cast<std::uint64_t>(m_Session->KeptBytes()));
      plUiLog::Info("Live transport received {} bytes in the initial {} ms window.", m_Session->ReceivedBytes(), uiWaitMs);
      if (bStopCapture)
      {
        const auto before = m_Session->FrameCount();
        const auto first = m_Session->selFirst, last = m_Session->selLast;
        const auto groupSamples = [&]() -> std::size_t
        {
          for (const auto& group : m_Session->cap.GetGroups())
            if (group.desc.id == options.group)
              return group.samples.size();
          return 0;
        };
        const auto initialSamples = groupSamples();
        m_Session->StopCapture();
        // a frame or two may already be on the way; after that the application should send nothing
        receive(250);
        const std::uint64_t settled = m_Session->ReceivedBytes();
        receive(uiWaitMs);
        plUiLog::Info("Plasma Profiler: stopped, {} frames kept in {} bytes; {} bytes arrived in the {} ms after the stop settled.", static_cast<std::uint64_t>(m_Session->FrameCount()),
          static_cast<std::uint64_t>(m_Session->KeptBytes()), static_cast<std::uint64_t>(m_Session->ReceivedBytes() - settled), uiWaitMs);
        if (options.resumeCapture)
        {
          if (!before || before != m_Session->FrameCount() || settled != m_Session->ReceivedBytes() || initialSamples != groupSamples())
            return 1;
          m_Session->StartCapture();
          receive(uiWaitMs);
          plUiLog::Info("Resumed: {} frames, {} groups.", m_Session->FrameCount(), m_Session->cap.GetGroups().size());
          plUiLog::Info("Live group samples before and after resume: {} -> {}.", initialSamples, groupSamples());
          if (m_Session->FrameCount() <= before || (!options.group.empty() && (!initialSamples || groupSamples() <= initialSamples)))
            return 1;
          if (!options.group.empty() && options.selFirst >= 0 &&
              (m_Page != Page::Producer || m_Session->selFirst != first || m_Session->selLast != last || m_Session->follow))
            return 1;
        }
      }
    }
    plUiBackendDX12& backend = m_App.GetBackend();
    m_SwapChain = backend.CreateSwapChain(nullptr, m_Size, false);
    if (m_SwapChain == plUiInvalidSwapChainId)
      return 1;

    const auto frame = [&]() { return m_App.RenderFrame(m_SwapChain, m_Size, 1.0f, m_SnapshotInput, std::bind_front(&ViewerApp::OnFrame, this)).Succeeded(); };
    const auto setLeft = [&](bool bDown, bool bPressed, bool bReleased, std::uint8_t uiClicks)
    {
      m_SnapshotInput.m_ButtonDown[0] = m_SnapshotInput.m_bMouseDown = bDown;
      m_SnapshotInput.m_ButtonPressed[0] = m_SnapshotInput.m_bMousePressed = bPressed;
      m_SnapshotInput.m_ButtonReleased[0] = m_SnapshotInput.m_bMouseReleased = bReleased;
      m_SnapshotInput.m_uiClickCount = uiClicks;
    };

    // The first frames warm up pipelines and let layouts that depend on the previous frame settle.
    const plUiVec2 vRest = m_SnapshotInput.m_vMousePos;
    for (int i = 0; i < 3; ++i)
    {
      if (!frame())
        return 1;
      if (i == 0)
        backend.WaitIdle();
    }

    // Scripted clicks and drags, one input change per frame the way a real mouse delivers them.
    for (const Options::Gesture& g : options.gestures)
    {
      bool ok = true;
      if (g.wheel != 0.0f)
      {
        m_SnapshotInput.m_vMousePos = g.from;
        ok = frame();
        m_SnapshotInput.m_Modifiers.m_bCtrl = g.ctrl;
        m_SnapshotInput.m_Modifiers.m_bShift = g.shift;
        m_SnapshotInput.m_vWheel = plUiVec2(0.0f, g.wheel);
        m_SnapshotInput.m_fWheelDelta = g.wheel;
        ok = ok && frame();
        m_SnapshotInput.m_vWheel = plUiVec2::MakeZero();
        m_SnapshotInput.m_fWheelDelta = 0.0f;
        m_SnapshotInput.m_Modifiers = plUiModifiers();
        ok = ok && frame();
        if (!ok)
          return 1;
        continue;
      }
      for (int click = 0; click < (g.doubleClick ? 2 : 1) && ok; ++click)
      {
        m_SnapshotInput.m_vMousePos = g.from;
        ok = frame();
        setLeft(true, true, false, static_cast<std::uint8_t>(click + 1));
        ok = ok && frame();
        setLeft(true, false, false, 0);
        for (int step = 1; step <= 4 && ok && !(g.to == g.from); ++step)
        {
          m_SnapshotInput.m_vMousePos = g.from + (g.to - g.from) * (static_cast<float>(step) / 4.0f);
          ok = frame();
        }
        setLeft(false, false, true, 0);
        ok = ok && frame();
        setLeft(false, false, false, 0);
        ok = ok && frame();
      }
      if (!ok)
        return 1;
    }
    if (!options.gestures.empty())
    {
      if (options.mouseX >= 0.0f)
        m_SnapshotInput.m_vMousePos = vRest;
      if (!frame() || !frame())
        return 1;
    }

    plUiReadbackImage img;
    if (!backend.ReadbackSwapChain(m_SwapChain, img) || !WriteBmp(szPath, img))
    {
      plUiLog::Error("Plasma Profiler: failed to write the snapshot '{}'.", szPath);
      return 1;
    }
    plUiLog::Success("Plasma Profiler: wrote a {}x{} snapshot to '{}'.", img.m_uiWidth, img.m_uiHeight, szPath);
    if (m_Session && m_Page == Page::Producer && m_Session->FrameCount())
    {
      RememberGroupSelection();
      const auto& group = m_Session->cap.GetGroups()[m_Group];
      const auto& hint = *m_Session->cap.groupSelection;
      plUiLog::Info("Group {} v{} metric {} row {} frames {}-{} samples {} skipped {}.", group.desc.id,
        group.desc.revision, m_Metric, m_Row, hint.first, hint.last, group.samples.size(), m_Session->cap.SkippedGroups());
      plUiLog::Info("Presentation {} at frame {}.", static_cast<unsigned>(group.desc.Presentation(m_Metric)), hint.last);
      plUiLog::Info("Nonzero filter {}.", hint.nonzero ? "on" : "off");
      plUiLog::Info("Row order {} ascending {} difference {}.", static_cast<unsigned>(hint.options.sortColumn),
        hint.options.ascending, hint.options.difference);
      plUiLog::Info("Plane {} byte column {} minimum {}.", static_cast<unsigned>(hint.options.plane),
        static_cast<unsigned>(hint.options.byteColumn), hint.options.minimum);
      if (hint.filter.column != 255)
      {
        plUiLog::Info("Count facet {} value {}.", static_cast<unsigned>(hint.filter.column), hint.filter.value);
      }
    }
    if (!options.saveSnapshotCapture.empty())
    {
      if (!m_Session || !m_Session->FrameCount())
        return 1;
      RememberGroupSelection();
      const auto path = PathFromUtf8(options.saveSnapshotCapture);
      if (std::filesystem::exists(path) || !m_Session->cap.Save(path, nullptr, pprf::FileFormat::V3Zstd))
        return 1;
    }

    // a capture that was asked for and did not open fails the run, so scripts notice
    if (!options.dropPath.empty() && (!m_Session || m_Session->path != PathFromUtf8(options.dropPath) || m_MessageBox.m_bOpen))
    {
      plUiLog::Error("Plasma Profiler: drop failed. Previous capture retained: {}.", m_Session ? m_Session->title : "none");
      return 1;
    }
    if (!options.openPath.empty() && !m_Session && !NativeOpened())
    {
      plUiLog::Error("Plasma Profiler: the capture '{}' could not be opened.", options.openPath.c_str());
      return 1;
    }
    return 0;
  }

  // --- helpers ---

  void ViewerApp::Text(const plUiRect& rect, std::string_view text, float fSize, const Color& color, plUiTextHAlign::Enum align, plUiFontSlot slot)
  {
    m_Ui.Label(slot, rect, SV(text), fSize, color, align);
  }

  void ViewerApp::Mono(const plUiRect& rect, std::string_view text, float fSize, const Color& color, plUiTextHAlign::Enum align)
  {
    m_Ui.Label(plUiFontSlot::Mono, rect, SV(text), fSize, color, align);
  }

  float ViewerApp::TextWidth(std::string_view text, float fSize, plUiFontSlot slot)
  {
    return m_Ui.MeasureTextWidth(slot, SV(text), fSize);
  }

  bool ViewerApp::ToolButton(float& ref_x, float y, std::string_view label, plUiButtonStyle style, bool bDisabled, const char* szIcon)
  {
    const float w = plUiMath::Ceil(TextWidth(label, 13.0f)) + 24.0f + (szIcon != nullptr ? 20.0f : 0.0f);
    const plUiRect rect(ref_x, y, w, 28.0f);
    ref_x += w + 8.0f;
    return m_Ui.Button(m_Ui.GetId(SV(label)), rect, SV(label), style, szIcon, bDisabled);
  }

  bool ViewerApp::ToolButtonRight(float& ref_right, float y, std::string_view label, plUiButtonStyle style, bool bDisabled, const char* szIcon)
  {
    const float w = plUiMath::Ceil(TextWidth(label, 13.0f)) + 24.0f + (szIcon != nullptr ? 20.0f : 0.0f);
    float x = ref_right - w;
    ref_right = x - 8.0f;
    return ToolButton(x, y, label, style, bDisabled, szIcon);
  }

  void ViewerApp::Panel(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    b.AddRect(rect, m_Theme.m_Surface, plUiTheme::Slant(8.0f));
    b.AddRectOutline(rect, m_Theme.m_Line, 1.0f, plUiTheme::Slant(8.0f));
  }

  void ViewerApp::ExplainDisabled(const plUiRect& rect, std::string_view key, std::string_view why)
  {
    if (why.empty())
      return;
    const plUiId id = m_Ui.GetId(SV(key));
    m_Ui.ButtonBehavior(id, rect); // only for the hover; the control is disabled, so a click does nothing
    m_Ui.Tooltip(id, SV(why));
  }

  plUiRect ViewerApp::LastToolButtonRight(float rightBefore, float rightAfter, float y)
  {
    // ToolButtonRight draws at [rightAfter + 8, rightBefore) and leaves an 8 px gap
    return plUiRect(rightAfter + 8.0f, y, rightBefore - rightAfter - 8.0f, 28.0f);
  }

  void ViewerApp::EmptyState(const plUiRect& rect, std::string_view title, std::string_view body)
  {
    const float cy = rect.y + rect.height * 0.42f;
    Text(plUiRect(rect.x, cy - 14.0f, rect.width, 24.0f), title, 16.0f, m_Theme.m_Text, plUiTextHAlign::Center, plUiFontSlot::SemiBold);
    const float w = plUiMath::Min(rect.width - 48.0f, 520.0f);
    m_Ui.Label(plUiFontSlot::Body, plUiRect(rect.x + (rect.width - w) * 0.5f, cy + 16.0f, w, 60.0f), SV(body), 13.0f, m_Theme.m_TextDim, plUiTextHAlign::Center, plUiTextVAlign::Top, true);
  }

  void ViewerApp::HoverCard(std::string_view title, std::string_view line1, std::string_view line2)
  {
    m_bHoverCard = true;
    m_sHoverTitle = title;
    m_sHoverLine1 = line1;
    m_sHoverLine2 = line2;
  }

  Color ViewerApp::NameShade(std::uint32_t nameId) const
  {
    const std::uint32_t h = (nameId * 2654435761u) >> 28; // 0..15
    const std::uint8_t level = static_cast<std::uint8_t>(50 + h * 3);
    return Color(level, level, static_cast<std::uint8_t>(level + 4), 255);
  }

  std::string ViewerApp::ThreadLabel(std::uint64_t threadId) const
  {
    return m_Session ? m_Session->cap.GetThreadName(threadId) : std::string();
  }

  std::string ViewerApp::SymbolLabel(std::uint64_t address, bool bWithFile) const
  {
    const pprf::Capture& cap = m_Session->cap;
    if (const pprf::Symbol* symbol = cap.FindSymbol(address); symbol != nullptr && symbol->functionId != 0)
    {
      std::string text(cap.GetString(symbol->functionId));
      if (bWithFile && symbol->fileId != 0)
      {
        text += "  ";
        text += cap.GetString(symbol->fileId);
        if (symbol->line != 0)
          text += ":" + std::to_string(symbol->line);
      }
      return text;
    }

    char buffer[96];
    for (const pprf::Module& m : cap.GetModules())
    {
      if (address >= m.base && address < m.base + m.size)
      {
        snprintf(buffer, sizeof(buffer), " + 0x%llX", static_cast<unsigned long long>(address - m.base));
        return std::string(cap.GetString(m.nameId)) + buffer;
      }
    }
    snprintf(buffer, sizeof(buffer), "0x%llX", static_cast<unsigned long long>(address));
    return buffer;
  }

  // --- session ---

  void ViewerApp::SetSession(std::unique_ptr<Session> session)
  {
    m_Native.reset();
    m_Session = std::move(session);
    m_Group = m_Metric = m_Row = 0;
    m_Nonzero.fill(false);
    m_ValueFilters.fill({});
    m_ViewOptions.fill({});
    m_RailScroll = m_GroupScroll = 0;
    for (auto& filter : m_GroupFilters)
    {
      filter.m_sText.clear();
    }
    if (m_Page == Page::Producer)
    {
      m_Page = Page::Timeline;
    }

    if (m_Session && m_Session->cap.groupSelection)
    {
      const auto& hint = *m_Session->cap.groupSelection;
      const auto& groups = m_Session->cap.GetGroups();
      for (std::size_t i = 0; i < groups.size(); ++i)
      {
        if (groups[i].slot == hint.slot)
        {
          OpenGroup(i);
          m_Metric = hint.metric;
          m_Row = hint.row;
          break;
        }
      }
    }

    m_SelInstance = Instance();
    m_uiRibbonFirst = 0;
    m_uiRibbonCount = 0;
    m_fTlSpanUs = 0;
    m_fTlScrollY = 0;
    m_TlFolded.clear();
    m_uiBudgetChoice = 0;
    m_uiScopesOrderKey = 0;
    m_uiLeakSelected = plUiInvalidIndex;
    m_CountersHidden.clear();
    m_dCountersSpan = 0.0;
    m_fCountersScroll = 0.0f;
    m_fCountersListScroll = 0.0f;
    for (plUiTableState* table : {&m_ScopesTable, &m_GpuTable, &m_SamplesTable, &m_MarkersTable, &m_HitchesTable, &m_LeaksTable, &m_CompareTable, &m_InspectorTable})
      table->ClearSelection();
    m_ScopesTree = plUiTreeState();
    m_Memory = MemoryUi{};
  }

  void ViewerApp::CloseSession()
  {
    SetSession(nullptr);
    m_Baseline.reset();
  }

  void ViewerApp::OpenFileDialog(bool bBaseline)
  {
    plUiFileDialogDesc desc;
    desc.m_sTitle = bBaseline ? "Open the baseline capture" : "Open a capture";
    static const plUiFileFilter openFilters[] = {{"Profiler captures or offline CPU traces", "*.plprof;*.etl"}, {"Windows CPU trace", "*.etl"}, {"All files", "*.*"}};
    desc.m_Filters = bBaseline ? std::span<const plUiFileFilter>(kCaptureFilter) : std::span<const plUiFileFilter>(openFilters);
    plUiArray<plUiString> paths;
    if (plUiPlatformShell::OpenFileDialog(m_App.GetWindow().GetNativeHandle(), desc, paths) && !paths.empty())
      OpenFile(paths[0].c_str(), bBaseline);
  }

  void ViewerApp::OpenFile(const std::string& path, bool bBaseline)
  {
    if (!bBaseline && _wcsicmp(PathFromUtf8(path).extension().c_str(), L".etl") == 0)
    {
      if (m_Session && m_Session->IsLive())
        m_MessageBox.Open("Offline CPU samples", "Close the live session before opening an ETL.");
      else
        OpenNative(path);
      return;
    }
    std::string error;
    std::unique_ptr<Session> session = Session::Open(PathFromUtf8(path), &error);
    if (!session)
    {
      m_MessageBox.Open("Could not open capture", SV(error + " Choose another .plprof file or drop it here."));
      return;
    }
    AddRecent(path);
    if (bBaseline)
      m_Baseline = std::move(session);
    else
      SetSession(std::move(session));
  }

  void ViewerApp::AddRecent(const std::string& path)
  {
    m_Recent.erase(std::remove(m_Recent.begin(), m_Recent.end(), path), m_Recent.end());
    m_Recent.insert(m_Recent.begin(), path);
    if (m_Recent.size() > kMaxRecent)
      m_Recent.resize(kMaxRecent);
  }

  void ViewerApp::SaveFileDialog(bool compressed)
  {
    if (!m_Session || m_Session->FrameCount() == 0)
      return;
    plUiFileDialogDesc desc;
    desc.m_sTitle = compressed ? "Save compressed capture (PPRF v3)" : "Save the capture";
    desc.m_sDefaultExtension = "plprof";
    desc.m_sDefaultFileName = compressed ? "Capture-compressed.plprof" : "Capture.plprof";
    desc.m_Filters = std::span(kCaptureFilter);
    plUiString path;
    if (!plUiPlatformShell::SaveFileDialog(m_App.GetWindow().GetNativeHandle(), desc, path))
      return;

    std::string error;
    const auto format = compressed ? pprf::FileFormat::V3Zstd : pprf::FileFormat::V2;
    RememberGroupSelection();
    if (m_Session->cap.Save(PathFromUtf8(path.c_str()), &error, format))
    {
      m_Session->unsaved = false;
      m_Session->path = PathFromUtf8(path.c_str());
      AddRecent(path.c_str());
      Toast("Capture saved.", plUiToastKind::Success);
    }
    else
      m_MessageBox.Open("The capture could not be saved", SV(error));
  }

  void ViewerApp::ConnectTo(const std::string& address)
  {
    std::string host = address;
    std::uint16_t port = kDefaultPort;
    if (const std::size_t colon = address.rfind(':'); colon != std::string::npos)
    {
      host = address.substr(0, colon);
      const int parsed = atoi(address.c_str() + colon + 1);
      if (parsed > 0 && parsed < 65536)
        port = static_cast<std::uint16_t>(parsed);
    }
    if (host.empty())
      host = "localhost";

    // The network thread only asks for a frame; the data is decoded on the UI thread in Session::Pump().
    SetSession(Session::Connect(host, port, [this]
      {
        if (!m_bWakePending.exchange(true))
          m_App.PostToUiThread([this]
            {
              m_bWakePending = false;
              m_App.RequestRedraw();
            });
      }));
    m_Page = Page::Timeline;
  }

  void ViewerApp::SelectScope(std::uint32_t nameId, std::optional<pprf::GpuQueue> queue)
  {
    if (!m_Session)
      return;
    m_Session->selName = nameId;
    m_Session->selQueue = queue;
    m_SelInstance = Instance();
  }

  void ViewerApp::SelectFrames(std::size_t first, std::size_t last)
  {
    if (!m_Session)
      return;
    m_Session->Select(first, last);
    m_Session->follow = false;
    m_SelInstance = Instance();
  }

  void ViewerApp::Toast(const std::string& text, plUiToastKind kind)
  {
    m_Toasts.Show(SV(text), kind);
  }

  void ViewerApp::RegisterActions()
  {
    m_Actions.Add("file.open", "Open a capture\xE2\x80\xA6", plUiShortcut(plUiKey::O, true), [this] { OpenFileDialog(false); });
    m_Actions.Add("file.save", "Save the capture\xE2\x80\xA6", plUiShortcut(plUiKey::S, true), [this] { SaveFileDialog(); });
    m_Actions.Add("file.compress", "Save compressed capture (PPRF v3)\xE2\x80\xA6", plUiShortcut(plUiKey::S, true, true), [this] { SaveFileDialog(true); });
    m_Actions.Add("file.demo", "Open the demo capture", plUiShortcut(), [this] { SetSession(Session::Demo()); });
    m_Actions.Add("file.close", "Close the capture", plUiShortcut(plUiKey::W, true), [this] { CloseSession(); });
    m_Actions.Add("live.connect", "Connect to an application\xE2\x80\xA6", plUiShortcut(plUiKey::L, true), [this] { m_ConnectDialog.Open("Connect to an application", "Address of the application (host:port). The default port is 8086.", "localhost:8086"); });
    m_Actions.Add("live.capture", "Stop or start capturing", plUiShortcut(plUiKey::F5), [this]
      {
        if (m_Session && m_Session->IsLive() && m_Session->WhyUnsupported(LiveControl::Capture).empty())
          m_Session->capturing ? m_Session->StopCapture() : m_Session->StartCapture();
      });
    m_Actions.Add("live.pause", "Pause the view or follow the newest frame", plUiShortcut(plUiKey::Space), [this]
      {
        if (m_Session && m_Session->IsLive())
        {
          m_Session->follow = !m_Session->follow;
          if (m_Session->follow)
          {
            m_uiRibbonCount = 0;
            m_Session->SelectLatest();
          }
        }
      });
    m_Actions.Add("live.bookmark", "Add a bookmark", plUiShortcut(plUiKey::B, true), [this]
      {
        if (m_Session && m_Session->State() == LiveState::Connected)
          m_BookmarkDialog.Open("Add a bookmark", "The bookmark is stored in the capture at the current frame.", "");
      });
    m_Actions.Add("view.palette", "Search commands", plUiShortcut(plUiKey::K, true), [this] { m_Palette.Open(); });
    m_Actions.Add("view.fit", "Timeline: fit the selected frames", plUiShortcut(plUiKey::F), [this] { m_fTlSpanUs = 0; });
    m_Actions.Add("view.modules", "Show modules and symbols", plUiShortcut(), [this] { m_bModulesOpen = true; });
    m_Actions.Add("view.budget", "Set a custom frame budget\xE2\x80\xA6", plUiShortcut(), [this]
      {
        if (m_Session)
          m_BudgetDialog.Open("Frame budget", "Budget in milliseconds. It only changes this viewer, not the application.", SV(FmtMsPlain(m_Session->BudgetMs())));
      });
    m_Actions.Add("select.previous", "Select the previous frame", plUiShortcut(plUiKey::Left, false, false, true), [this]
      {
        if (m_Session && m_Session->selFirst > 0)
          SelectFrames(m_Session->selFirst - 1, m_Session->selFirst - 1);
      });
    m_Actions.Add("select.next", "Select the next frame", plUiShortcut(plUiKey::Right, false, false, true), [this]
      {
        if (m_Session && m_Session->selLast + 1 < m_Session->FrameCount())
          SelectFrames(m_Session->selLast + 1, m_Session->selLast + 1);
      });
    m_Actions.Add("select.all", "Select every frame", plUiShortcut(plUiKey::A, true, true), [this]
      {
        if (m_Session && m_Session->FrameCount() > 0)
          SelectFrames(0, m_Session->FrameCount() - 1);
      });

    static const plUiKey kPageKeys[] = {plUiKey::Key1, plUiKey::Key2, plUiKey::Key3, plUiKey::Key4, plUiKey::Key5, plUiKey::Key6, plUiKey::Key7, plUiKey::Key8, plUiKey::Key9, plUiKey::Key0};
    std::string name, label;
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(Page::Count); ++i)
    {
      name = std::format("page.{}", i);
      label = std::format("Go to {}", kPageNames[i]);
      m_Actions.Add(name, label, plUiShortcut(kPageKeys[i]), [this, i] { m_Page = static_cast<Page>(i); });
    }
  }

  // --- frame ---

  void ViewerApp::OnFrame(plUiContext& ref_ui, const plUiRect& client)
  {
    plUiDrawBuilder& b = ref_ui.GetBuilder();
    b.SetGeometryFeather(1.0f);
    m_bHoverCard = false;
    ProcessDrop();

    if (m_Native)
    {
      DrawNative(client);
      if (m_MessageBox.m_bOpen)
        m_Ui.ShowMessageBox(m_MessageBox);
      return;
    }

    if (m_Session)
      m_Session->Pump();

    // Actions that need a capture are greyed out in the palette without one.
    const bool bHasFrames = m_Session && m_Session->FrameCount() > 0;
    const bool bLive = m_Session && m_Session->IsLive();
    m_Actions.Find("file.save")->m_bEnabled = bHasFrames;
    m_Actions.Find("file.compress")->m_bEnabled = bHasFrames;
    m_Actions.Find("file.close")->m_bEnabled = m_Session != nullptr;
    m_Actions.Find("live.capture")->m_bEnabled = bLive && m_Session->State() == LiveState::Connected && m_Session->WhyUnsupported(LiveControl::Capture).empty();
    m_Actions.Find("live.pause")->m_bEnabled = bLive;
    m_Actions.Find("live.bookmark")->m_bEnabled = bLive && m_Session->State() == LiveState::Connected &&
      m_Session->capturing && m_Session->WhyUnsupported(LiveControl::Bookmark).empty();
    m_Actions.Find("view.budget")->m_bEnabled = m_Session != nullptr;
    m_Actions.Find("view.modules")->m_bEnabled = m_Session != nullptr;
    ref_ui.ProcessShortcuts(m_Actions);

    b.AddRect(client, m_Theme.m_Field);
    DrawTitleBar(plUiRect(0, 0, client.width, kTitleHeight));

    float top = kTitleHeight;
    const float bottom = client.height - kStatusHeight;
    if (!m_Session)
      DrawStartPage(plUiRect(0, top, client.width, bottom - top));
    else
    {
      if (m_Session->FrameCount() > 0)
      {
        DrawRibbon(plUiRect(0, top, client.width, kRibbonHeight));
        top += kRibbonHeight;
        DrawLedger(plUiRect(0, top, client.width, kLedgerHeight));
        top += kLedgerHeight;
      }

      DrawRail(plUiRect(0, top, kRailWidth, bottom - top));

      const plUiRect rest(kRailWidth, top, client.width - kRailWidth, bottom - top);
      plUiRect pageRect, inspectorRect;
      float split = rest.width - m_fInspectorWidth;
      ref_ui.Splitter(ref_ui.GetId("InspectorSplit"), rest, true, split, 420.0f, 260.0f, pageRect, inspectorRect, rest.width - 340.0f);
      m_fInspectorWidth = rest.width - split;

      b.PushClip(pageRect);
      DrawPage(pageRect);
      b.PopClip();

      b.PushClip(inspectorRect);
      if (m_Session)
        DrawInspector(inspectorRect);
      b.PopClip();
    }

    DrawStatusBar(plUiRect(0, bottom, client.width, kStatusHeight));
    DrawOverlays(client);

    // A live session keeps drawing while frames arrive; the network thread wakes the loop as well.
    // The session can be closed while this frame draws (the Close button, Ctrl+W or "Back to start"), so check it again.
    if (m_Session && m_Session->IsLive() && m_Session->capturing && m_Session->State() != LiveState::Failed)
      ref_ui.RequestRedraw(0.25f);
  }

  void ViewerApp::DrawPage(const plUiRect& rect)
  {
    if (m_Session->FrameCount() == 0)
    {
      switch (m_Session->State())
      {
        case LiveState::Connecting:
          EmptyState(rect, "Connecting\xE2\x80\xA6", "Looking for an application at " + m_Session->title + ".");
          break;
        case LiveState::Failed:
        case LiveState::Closed:
        {
          EmptyState(rect, "No connection", m_Session->LiveError().empty() ? std::string("The application could not be reached.") : m_Session->LiveError());
          float x = rect.x + rect.width * 0.5f - 110.0f;
          const float y = rect.y + rect.height * 0.42f + 84.0f;
          if (ToolButton(x, y, "Try again", plUiButtonStyle::Primary))
            m_ConnectDialog.Open("Connect to an application", "Address of the application (host:port). The default port is 8086.", "localhost:8086");
          if (ToolButton(x, y, "Back to start"))
            CloseSession();
          break;
        }
        case LiveState::Connected:
          EmptyState(rect, "Connected", "Waiting for the first frame from the application.");
          break;
        default:
          EmptyState(rect, "This capture has no frames", "Recording may have stopped before the first frame finished. Drop another .plprof file here or press Ctrl+O.");
          break;
      }
      return;
    }

    switch (m_Page)
    {
      case Page::Producer:
        DrawGroupPage(rect);
        RememberGroupSelection();
        break;
      case Page::Timeline: DrawTimelinePage(rect); break;
      case Page::Scopes: DrawScopesPage(rect); break;
      case Page::Gpu: DrawGpuPage(rect); break;
      case Page::Counters: DrawCountersPage(rect); break;
      case Page::Samples: DrawSamplesPage(rect); break;
      case Page::Markers: DrawMarkersPage(rect); break;
      case Page::Hitches: DrawHitchesPage(rect); break;
      case Page::Memory: DrawMemoryPage(rect); break;
      case Page::Leaks: DrawLeaksPage(rect); break;
      default: DrawComparePage(rect); break;
    }
  }

  void ViewerApp::DrawTitleBar(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    b.AddRect(rect, T.m_Surface);
    m_Ui.HLine(rect.x, rect.y + rect.height - 1.0f, rect.width, T.m_Line);

    // brand mark: a slanted cyan tile with a frame-time trace
    const plUiRect mark(14.0f, rect.y + 12.0f, 20.0f, 20.0f);
    b.AddRect(mark, T.m_Accent, plUiTheme::Slant(7.0f));
    const plUiVec2 trace[] = {plUiVec2(mark.x + 4.0f, mark.y + 13.0f), plUiVec2(mark.x + 8.0f, mark.y + 13.0f), plUiVec2(mark.x + 10.5f, mark.y + 6.0f), plUiVec2(mark.x + 13.0f, mark.y + 13.0f), plUiVec2(mark.x + 16.0f, mark.y + 13.0f)};
    b.AddPolyline(std::span(trace), T.m_OnAccent, 1.6f);
    Text(plUiRect(42.0f, rect.y, 120.0f, rect.height), "Plasma Profiler", 13.5f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);

    float x = 42.0f + TextWidth("Plasma Profiler", 13.5f, plUiFontSlot::SemiBold) + 14.0f;
    float right = rect.width - 12.0f;
    const float by = rect.y + 8.0f;

    // right side, from the edge inwards
    {
      const float w = m_Ui.MeasureKeyHint("Ctrl+K") + 16.0f;
      const plUiRect hint(right - w, by, w, 28.0f);
      bool hovered = false;
      if (m_Ui.ButtonBehavior(m_Ui.GetId("PaletteHint"), hint, &hovered))
        m_Palette.Open();
      m_Ui.KeyHint(hint.x + 8.0f, hint.y + 14.0f, "Ctrl+K", hovered ? &T.m_Text : nullptr);
      m_Ui.Tooltip(m_Ui.GetId("PaletteHint"), "Search every command");
      right = hint.x - 8.0f;
    }

    if (m_Session)
    {
      if (ToolButtonRight(right, by, "Close", plUiButtonStyle::Quiet))
      {
        CloseSession();
        return;
      }
      if (ToolButtonRight(right, by, "Save\xE2\x80\xA6", plUiButtonStyle::Secondary, m_Session->FrameCount() == 0))
        SaveFileDialog();
      m_Ui.SetTooltip("Save as v2 (Ctrl+S). For a smaller v3 capture, use Ctrl+Shift+S.");
    }
    if (ToolButtonRight(right, by, "Open\xE2\x80\xA6", plUiButtonStyle::Quiet))
      OpenFileDialog(false);
    m_Ui.SetTooltip("Open a capture (Ctrl+O) or drop one .plprof file into this window.");

    if (!m_Session)
    {
      if (ToolButtonRight(right, by, "Sample local CPU"))
        OpenRecorder();
      return;
    }

    Session& s = *m_Session;
    const bool bConnected = s.State() == LiveState::Connected;
    if (s.IsLive())
    {
      m_Ui.Separator(plUiRect(right - 2.0f, by + 4.0f, 1.0f, 20.0f), true);
      right -= 12.0f;

      const float bookmarkRight = right;
      const auto whyBookmark = s.WhyUnsupported(LiveControl::Bookmark);
      if (ToolButtonRight(right, by, "Bookmark", plUiButtonStyle::Quiet, !bConnected || !s.capturing || !whyBookmark.empty()))
        m_Actions.Trigger("live.bookmark");
      if (bConnected)
        ExplainDisabled(LastToolButtonRight(bookmarkRight, right, by), "BookmarkWhy", whyBookmark);

      // Stop capture: the application stops sending and nothing more is stored, but every frame so far stays. An
      // application that would keep sending gets the button greyed out, with the reason as its tooltip.
      const std::string whyCapture = s.WhyUnsupported(LiveControl::Capture);
      const float captureRight = right;
      if (s.capturing)
      {
        if (ToolButtonRight(right, by, "Stop capture", plUiButtonStyle::Secondary, !bConnected || !whyCapture.empty(), plUiIcons::kStop))
        {
          s.StopCapture();
          Toast("Capture stopped. " + FmtCount(s.FrameCount()) + " frames are kept and can still be inspected or saved.");
        }
        m_Ui.SetTooltip("The application stops sending frames, so memory stops growing. The frames so far stay.");
      }
      else if (ToolButtonRight(right, by, "Start capture", plUiButtonStyle::Primary, !bConnected || !whyCapture.empty(), plUiIcons::kPlay))
        s.StartCapture();
      if (bConnected)
        ExplainDisabled(LastToolButtonRight(captureRight, right, by), "CaptureWhy", whyCapture);

      if (s.capturing)
      {
        if (ToolButtonRight(right, by, s.follow ? "Pause view" : "Resume live", s.follow ? plUiButtonStyle::Secondary : plUiButtonStyle::Primary))
          m_Actions.Trigger("live.pause");
        m_Ui.SetTooltip("Pausing only freezes what you look at. Frames keep arriving.");
      }

      std::uint32_t detail = static_cast<std::uint32_t>(s.detail);
      const plUiRect seg(right - 252.0f, by, 252.0f, 28.0f);
      const std::string whyDetail = s.WhyUnsupported(LiveControl::Detail);
      if (!whyDetail.empty())
      {
        // drawn like the segmented control, but faint and inert
        b.AddRect(seg, T.m_Surface, plUiTheme::Slant(8.0f));
        b.AddRectOutline(seg, T.m_Line, 1.0f, plUiTheme::Slant(8.0f));
        const float cellW = seg.width / 4.0f;
        for (int i = 0; i < 4; ++i)
        {
          const plUiRect cell(seg.x + i * cellW, seg.y, cellW, seg.height);
          if (static_cast<std::uint32_t>(i) == detail)
            b.AddRectOutline(plUiRect(cell.x + 3.0f, cell.y + 3.0f, cell.width - 6.0f, cell.height - 6.0f), T.m_LineStrong, 1.0f, plUiTheme::Slant(6.0f));
          Text(cell, kDetailNames[i], 12.5f, T.m_TextFaint, plUiTextHAlign::Center);
        }
        ExplainDisabled(seg, "DetailWhy", whyDetail);
      }
      else if (m_Ui.Segmented(m_Ui.GetId("Detail"), seg, std::span(kDetailNames), detail))
      {
        const std::string whyDeep = s.WhyUnsupported(LiveControl::DeepDetail);
        if (detail == static_cast<std::uint32_t>(pprf::Detail::Deep) && !whyDeep.empty())
        {
          s.SetDetail(pprf::Detail::Full);
          Toast(whyDeep);
        }
        else
          s.SetDetail(static_cast<pprf::Detail>(detail));
      }
      right = seg.x - 12.0f;
    }

    // capture name and what it is
    m_Ui.Separator(plUiRect(x - 7.0f, rect.y + 12.0f, 1.0f, 20.0f), true);
    x += 6.0f;
    if (s.IsLive())
    {
      const Color dot = s.State() == LiveState::Failed ? T.m_Error : s.capturing ? T.m_Success : T.m_Warning;
      b.AddRect(plUiRect(x, rect.y + 18.0f, 8.0f, 8.0f), dot, 4.0f);
      x += 14.0f;
    }

    const float titleW = plUiMath::Min(TextWidth(s.title, 13.0f, plUiFontSlot::SemiBold), plUiMath::Max(40.0f, right - x - 20.0f));
    Text(plUiRect(x, rect.y, titleW, rect.height), s.title, 13.0f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
    x += titleW + 12.0f;

    std::string sub;
    if (s.FrameCount() > 0)
    {
      // A late GPU packet may have created a slot with no Frame timestamps.
      sub = FmtCount(s.FrameCount()) + " frames";
      const auto last = s.FrameCount() - 1;
      if (s.Frames().front().hasFramePacket && s.Frames().back().hasFramePacket && s.FrameBeginUs(last) >= s.FrameBeginUs(0))
        sub += " \xC2\xB7 " + FmtSeconds((static_cast<double>(s.FrameBeginUs(last) - s.FrameBeginUs(0)) + s.FrameSpanUs(last)) / 1'000'000.0);
      if (s.cap.HasHello() && !s.cap.GetHello().platform.empty())
        sub += " \xC2\xB7 " + s.cap.GetHello().platform;
    }
    if (s.IsLive())
    {
      const char* state = s.State() == LiveState::Connecting ? "connecting" : s.State() == LiveState::Failed ? "not connected" : s.State() == LiveState::Closed ? "application closed" : s.capturing ? (s.follow ? "live" : "live, view paused") : "capture stopped";
      sub = sub.empty() ? std::string(state) : std::string(state) + " \xC2\xB7 " + sub;
    }
    if (right - x > 60.0f)
    {
      plUiString elided;
      m_Ui.ElideText(plUiFontSlot::Body, SV(sub), 12.5f, right - x, elided);
      m_Ui.Label(plUiFontSlot::Body, plUiRect(x, rect.y, right - x, rect.height), elided, 12.5f, T.m_TextDim);
    }
  }

  void ViewerApp::DrawRail(const plUiRect& rect)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;
    b.AddRect(rect, T.m_Surface);
    m_Ui.VLine(rect.x + rect.width - 1.0f, rect.y, rect.height, T.m_Line);

    Session& s = *m_Session;
    std::string counts[static_cast<int>(Page::Count)];
    bool alert[static_cast<int>(Page::Count)] = {};
    if (s.FrameCount() > 0)
    {
      const std::size_t hitches = s.Hitches().size();
      if (hitches > 0)
      {
        counts[static_cast<int>(Page::Hitches)] = FmtCount(hitches);
        alert[static_cast<int>(Page::Hitches)] = true;
      }
      if (!s.cap.GetMarkers().empty())
        counts[static_cast<int>(Page::Markers)] = FmtCount(s.cap.GetMarkers().size());
      if (!s.cap.GetLeakReports().empty())
      {
        std::size_t leaks = 0;
        for (const pprf::LeakRow& row : s.cap.GetLeakReports().back().rows)
          leaks += row.verdict == pprf::LeakVerdict::Leak ? 1 : 0;
        if (leaks > 0)
        {
          counts[static_cast<int>(Page::Leaks)] = FmtCount(leaks);
          alert[static_cast<int>(Page::Leaks)] = true;
        }
      }
      if (m_Baseline)
        counts[static_cast<int>(Page::Compare)] = "on";
    }

    const auto& groups = s.cap.GetGroups();
    const float content = 362.0f + (groups.empty() ? 0.0f : 28.0f + 32.0f * static_cast<float>(groups.size()));
    float y = m_Ui.BeginScrollArea(m_Ui.GetId("PageRail"), rect, content, m_RailScroll, false) + 10.0f;
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(Page::Count); ++i)
    {
      // a gap before the pages that are not about frame time
      if (i == static_cast<std::uint32_t>(Page::Memory) || i == static_cast<std::uint32_t>(Page::Compare))
      {
        m_Ui.HLine(rect.x + 14.0f, y + 5.0f, rect.width - 28.0f, T.m_Line);
        y += 11.0f;
      }

      const plUiRect item(rect.x + 8.0f, y, rect.width - 16.0f, 30.0f);
      const bool selected = m_Page == static_cast<Page>(i);
      bool hovered = false;
      if (m_Ui.ButtonBehavior(m_Ui.GetId(kPageNames[i]), item, &hovered))
        m_Page = static_cast<Page>(i);

      if (selected)
      {
        b.AddRect(item, T.m_Raised, plUiTheme::Slant(6.0f));
        b.AddRect(plUiRect(item.x, item.y + 7.0f, 3.0f, item.height - 14.0f), T.m_Accent, 1.5f);
      }
      else if (hovered)
        b.AddRect(item, T.m_RowHover, plUiTheme::Slant(6.0f));

      Text(plUiRect(item.x + 14.0f, item.y, item.width - 20.0f, item.height), kPageNames[i], 13.0f, selected ? T.m_Text : T.m_TextDim, plUiTextHAlign::Left, selected ? plUiFontSlot::SemiBold : plUiFontSlot::Body);
      if (!counts[i].empty())
        Mono(plUiRect(item.x, item.y, item.width - 10.0f, item.height), counts[i], 11.5f, alert[i] ? T.m_Error : T.m_TextFaint, plUiTextHAlign::Right);

      std::string key;
      key = std::format("{}", (i + 1) % 10);
      if (hovered && counts[i].empty())
        m_Ui.KeyHint(item.x + item.width - 26.0f, item.y + 15.0f, key);
      y += 32.0f;
    }
    if (!groups.empty())
    {
      m_Ui.HLine(rect.x + 14, y + 4, rect.width - 28, T.m_Line);
      Text(plUiRect(rect.x + 21, y + 7, rect.width - 34, 19), "PRODUCER", 10.5f, T.m_TextFaint);
      y += 28;
      for (std::size_t i = 0; i < groups.size(); ++i, y += 32)
      {
        const plUiRect item(rect.x + 8, y, rect.width - 18, 30);
        const bool selected = m_Page == Page::Producer && m_Group == i;
        bool hovered = false;
        if (m_Ui.ButtonBehavior(m_Ui.GetId(0x4A000000ull + i), item, &hovered))
          OpenGroup(i);
        if (selected || hovered)
          b.AddRect(item, selected ? T.m_Raised : T.m_RowHover, plUiTheme::Slant(6.0f));
        if (selected)
          b.AddRect(plUiRect(item.x, y + 7, 3, 16), T.m_Accent, 1.5f);
        Text(plUiRect(item.x + 14, y, item.width - 18, 30), groups[i].desc.title, 13, selected ? T.m_Accent : T.m_TextDim);
      }
    }
    m_Ui.EndScrollArea(rect, content, m_RailScroll);
  }

  void ViewerApp::DrawStatusBar(const plUiRect& rect)
  {
    std::string left, frames, memory, symbols, detail, selection;
    plUiSmallArray<plUiStatusSegment, 8> segments;
    std::int32_t modulesIndex = -1;

    if (!m_Session)
      left = "No capture open";
    else
    {
      Session& s = *m_Session;
      switch (s.State())
      {
        case LiveState::None: left = s.path.empty() ? std::string("Demo capture") : PathToUtf8(s.path);
          if (left.size() > 64)
          {
            std::size_t cut = left.size() - 60;
            while (cut < left.size() && (static_cast<unsigned char>(left[cut]) & 0xC0) == 0x80)
              ++cut; // never split a UTF-8 sequence
            left = "\xE2\x80\xA6" + left.substr(cut);
          }
          break;
        case LiveState::Connecting: left = "Connecting to " + s.title; break;
        case LiveState::Connected: left = s.capturing ? "Capturing from " + s.title : "Capture stopped \xC2\xB7 frames kept"; break;
        case LiveState::Failed: left = "Not connected"; break;
        default: left = "The application closed \xC2\xB7 frames kept"; break;
      }
      if (s.FrameCount() > 0)
      {
        if (s.selFirst == s.selLast)
          selection = "Frame " + FmtCount(s.Frames()[s.selFirst].frame.frameIndex);
        else
          selection = "Frames " + FmtCount(s.Frames()[s.selFirst].frame.frameIndex) + " to " + FmtCount(s.Frames()[s.selLast].frame.frameIndex) + " (" + FmtCount(s.SelectedFrames()) + ")";
      }
      if (s.KeptBytes() > 0)
        memory = FmtBytes(s.KeptBytes()) + (s.IsLive() ? " received" : " on disk");
      symbols = FmtCount(s.cap.GetModules().size()) + " modules \xC2\xB7 " + FmtCount(s.cap.GetSymbolCount()) + " symbols";
      detail = std::string("Detail: ") + kDetailNames[static_cast<int>(s.detail) % 4];
    }

    plUiStatusSegment seg;
    seg.m_sText = SV(left);
    seg.m_bAccent = m_Session && m_Session->IsLive() && m_Session->capturing;
    segments.push_back(seg);
    if (!selection.empty())
    {
      seg = plUiStatusSegment();
      seg.m_sText = SV(selection);
      segments.push_back(seg);
    }
    if (m_Session)
    {
      seg = plUiStatusSegment();
      seg.m_bRightAligned = true;
      seg.m_sText = SV(detail);
      segments.push_back(seg);
      seg.m_sText = SV(symbols);
      seg.m_bClickable = true;
      seg.m_sTooltip = "Show the modules and how many addresses have names";
      modulesIndex = static_cast<std::int32_t>(segments.size());
      segments.push_back(seg);
      if (!memory.empty())
      {
        seg = plUiStatusSegment();
        seg.m_bRightAligned = true;
        seg.m_sText = SV(memory);
        segments.push_back(seg);
      }
    }

    const std::int32_t clicked = m_Ui.StatusBar(rect, plUiSpan<const plUiStatusSegment>(segments.data(), segments.size()));
    if (clicked >= 0 && clicked == modulesIndex)
      m_bModulesOpen = true;
  }

  void ViewerApp::DrawOverlays(const plUiRect& client)
  {
    plUiDrawBuilder& b = m_Ui.GetBuilder();
    const plUiTheme& T = m_Theme;

    if (m_bHoverCard && !m_Ui.IsAnyPopupOpen())
    {
      const float w = plUiMath::Max(plUiMath::Max(TextWidth(m_sHoverTitle, 12.5f, plUiFontSlot::SemiBold), TextWidth(m_sHoverLine1, 12.0f)), TextWidth(m_sHoverLine2, 12.0f)) + 22.0f;
      const float h = 12.0f + 18.0f + (m_sHoverLine1.empty() ? 0.0f : 17.0f) + (m_sHoverLine2.empty() ? 0.0f : 17.0f);
      const plUiVec2 mouse = m_Ui.GetInput().m_vMousePos;
      plUiRect card(mouse.x + 14.0f, mouse.y + 18.0f, w, h);
      if (card.x + card.width > client.width - 6.0f)
        card.x = mouse.x - 10.0f - card.width;
      if (card.y + card.height > client.height - 6.0f)
        card.y = mouse.y - 10.0f - card.height;
      card.x = plUiMath::Max(card.x, 6.0f);

      b.AddShadow(card, T.m_Shadow, 14.0f, plUiVec2(0.0f, 4.0f), plUiTheme::Slant(6.0f));
      b.AddRect(card, T.m_Raised, plUiTheme::Slant(6.0f));
      b.AddRectOutline(card, T.m_LineStrong, 1.0f, plUiTheme::Slant(6.0f));
      float y = card.y + 6.0f;
      Text(plUiRect(card.x + 11.0f, y, w, 18.0f), m_sHoverTitle, 12.5f, T.m_Text, plUiTextHAlign::Left, plUiFontSlot::SemiBold);
      y += 18.0f;
      if (!m_sHoverLine1.empty())
      {
        Text(plUiRect(card.x + 11.0f, y, w, 17.0f), m_sHoverLine1, 12.0f, T.m_TextDim);
        y += 17.0f;
      }
      if (!m_sHoverLine2.empty())
        Text(plUiRect(card.x + 11.0f, y, w, 17.0f), m_sHoverLine2, 12.0f, T.m_TextDim);
    }

    m_Toasts.Draw(m_Ui, plUiRect(0, 0, client.width, client.height - kStatusHeight));

    // modules and symbols
    if (m_Session && m_Ui.BeginSideSheet(m_Ui.GetId("ModulesSheet"), "Modules and symbols", 520.0f, &m_bModulesOpen, 0.0f))
    {
      const pprf::Capture& cap = m_Session->cap;
      const plUiRect body = plUiLayout::Inset(m_Ui.GetPopupContentRect(), 16.0f, 12.0f);
      const std::string summary = FmtCount(cap.GetSymbolCount()) + " addresses have names, from " + FmtCount(cap.GetStackCount()) + " call stacks. Names come from the application: it resolves the addresses the viewer asks for.";
      m_Ui.Label(plUiFontSlot::Body, plUiRect(body.x, body.y, body.width, 40.0f), SV(summary), 12.5f, T.m_TextDim, plUiTextHAlign::Left, plUiTextVAlign::Top, true);

      static const plUiTableColumn kColumns[] = {
        {"MODULE", 140.0f, 80.0f, plUiTextHAlign::Left, false, true},
        {"BASE", 112.0f, 80.0f, plUiTextHAlign::Left, false, false},
        {"SIZE", 72.0f, 60.0f, plUiTextHAlign::Right, false, false},
        {"DEBUG FILE", 110.0f, 60.0f, plUiTextHAlign::Left, false, false},
      };
      const auto& modules = cap.GetModules();
      const plUiRect tableRect(body.x, body.y + 48.0f, body.width, body.height - 48.0f);
      plUiTable::Draw(m_Ui, m_Ui.GetId("ModulesTable"), tableRect, std::span(kColumns), static_cast<std::uint32_t>(modules.size()), m_ModulesTable,
        [&](std::uint32_t row, std::uint32_t column, const plUiRect&, plUiTableCellContext& ctx)
        {
          const pprf::Module& m = modules[row];
          char text[48];
          switch (column)
          {
            case 0: ctx.Text(SV(cap.GetString(m.nameId))); break;
            case 1:
              snprintf(text, sizeof(text), "0x%llX", static_cast<unsigned long long>(m.base));
              ctx.TextDim(text);
              break;
            case 2: ctx.TextDim(SV(FmtBytes(m.size))); break;
            default:
              if (m.pdbNameId != 0)
                ctx.TextDim(SV(cap.GetString(m.pdbNameId)));
              else
                ctx.Text("none", T.m_Warning);
              break;
          }
        });
      if (modules.empty())
        Text(plUiRect(tableRect.x, tableRect.y + 40.0f, tableRect.width, 20.0f), "The capture lists no modules.", 12.5f, T.m_TextDim, plUiTextHAlign::Center);
      m_Ui.EndSideSheet();
    }

    plUiCommandPalette::Draw(m_Ui, m_Ui.GetId("Palette"), m_Palette, m_Actions, "Search commands");

    if (m_Ui.ShowInputDialog(m_ConnectDialog) == plUiMessageBoxResult::Ok)
      ConnectTo(m_ConnectDialog.m_sText.c_str());

    if (m_Ui.ShowInputDialog(m_BudgetDialog) == plUiMessageBoxResult::Ok && m_Session)
    {
      const double ms = atof(m_BudgetDialog.m_sText.c_str());
      if (ms >= 0.1 && ms <= 1000.0)
      {
        m_Session->budgetOverrideMs = ms;
        m_uiBudgetChoice = plUiInvalidIndex;
      }
      else
        Toast("The budget has to be between 0.1 and 1000 ms.", plUiToastKind::Warning);
    }

    if (m_Ui.ShowInputDialog(m_BookmarkDialog) == plUiMessageBoxResult::Ok && m_Session && !m_BookmarkDialog.m_sText.empty())
    {
      m_Session->Bookmark(m_BookmarkDialog.m_sText.c_str());
      Toast("Bookmark sent. It appears under Markers when the application stores it.");
    }

    m_Ui.ShowMessageBox(m_MessageBox);
  }
} // namespace ppv
