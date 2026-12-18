#pragma once
// The viewer application: one window with the frame ribbon and budget ledger on top, the page rail on the left, the
// current page in the middle and the inspector on the right.
#include <UiBase/UiTypes.h>
#include <UiApp/UiApp.h>
#include <UiWidgets/UiCommandPalette.h>
#include <UiWidgets/UiTable.h>
#include <UiWidgets/UiTextEdit.h>
#include <UiWidgets/UiToast.h>
#include <UiWidgets/UiTree.h>
#include <Viewer/Session.h>

#include <atomic>
#include <set>
#include <string>
#include <vector>

namespace ppv
{
  using Color = plUiColor8;

  enum class Page : std::uint32_t
  {
    Timeline,
    Scopes,
    Gpu,
    Counters,
    Samples,
    Markers,
    Hitches,
    Memory,
    Leaks,
    Compare,
    Count,
    Producer
  };

  struct Options
  {
    bool sampleDemo = false; ///< synthetic offline CPU samples, no collection
    std::string group;
    std::string saveSnapshotCapture;
    bool resumeCapture = false;
    std::string snapshotPath; ///< render one frame offscreen to this .bmp and exit
    std::string openPath;
    std::string dropPath;     ///< snapshot test of the Win32 drop handler
    std::string scope;        ///< select this scope name
    std::string host;         ///< connect to this address on start
    bool demo = false;
    bool noSettings = false; ///< isolated desktop smoke runs
    bool compareDemo = false; ///< also load a second demo capture as the baseline
    std::uint32_t page = 0;
    std::int32_t selFirst = -1;
    std::int32_t selLast = -1;
    std::int32_t tab = -1;         ///< sub-tab of the page or the inspector
    float mouseX = -1.0f;     ///< snapshot only: where the mouse rests
    float mouseY = -1.0f;
    plUiSizeU32 size = plUiSizeU32(1440, 900);
    struct Gesture
    {
      plUiVec2 from = plUiVec2::MakeZero();
      plUiVec2 to = plUiVec2::MakeZero(); ///< equal to 'from' for a click
      bool doubleClick = false;
      float wheel = 0.0f;  ///< non-zero: a wheel turn at 'from' instead of a click
      bool ctrl = false;
      bool shift = false;
    };
    std::vector<Gesture> gestures; ///< snapshot only: clicks and drags played before the picture is taken
    std::uint32_t waitMs = 0;      ///< snapshot only: receive live data this long before drawing
    bool stopCapture = false; ///< snapshot only: stop capturing after the wait, then wait again
  };

  // --- formatting (Format.cpp) ---
  std::string FmtMs(double ms);              ///< "4.21 ms", "812 us"
  std::string FmtMsPlain(double ms);         ///< "4.21"
  std::string FmtBytes(std::uint64_t bytes); ///< "38.2 MB"
  std::string FmtCount(std::uint64_t n);     ///< "12,345"
  std::string FmtPct(double fraction);       ///< "12.5%"
  std::string FmtSeconds(double seconds);    ///< "15.0 s", "2 min 05 s"
  bool ContainsNoCase(std::string_view text, std::string_view needle);

  /// A line or area chart over frame slots, shared by the Counters and Memory pages.
  struct PlotSeries
  {
    std::string label;
    std::vector<float> values; ///< one per slot of the plotted range
    Color color;
  };

  class ViewerApp
  {
  public:
    explicit ViewerApp(plUiApp& ref_app);
    ~ViewerApp();

    void Initialize(const Options& options);
    int RunInteractive();
    int RunSnapshot(const Options& options);
    void QueueDrop(std::filesystem::path path);

  private:
    struct NativeSamples;
    std::shared_ptr<NativeSamples> m_Native;
    void OpenNative(const std::string& path);
    void OpenRecorder();
    bool RecordingCpu() const;
    void DrawRecorder(const plUiRect& client);
    void DrawNative(const plUiRect& client);
    bool NativeOpened() const;

    // --- ViewerApp.cpp: frame, chrome, commands ---
    void OnFrame(plUiContext& ref_ui, const plUiRect& client);
    void RegisterActions();
    void DrawTitleBar(const plUiRect& rect);
    void DrawRail(const plUiRect& rect);
    void DrawStatusBar(const plUiRect& rect);
    void DrawOverlays(const plUiRect& client);
    void DrawPage(const plUiRect& rect);
    void SetSession(std::unique_ptr<Session> session);
    void OpenFileDialog(bool bBaseline);
    void OpenFile(const std::string& path, bool bBaseline);
    void EnableDrops(bool enable);
    bool TestDrop(const std::filesystem::path& path);
    void ProcessDrop();
    void SaveFileDialog(bool compressed = false);
    void ConnectTo(const std::string& address);
    void CloseSession();
    void SelectScope(std::uint32_t nameId, std::optional<pprf::GpuQueue> queue = {});
    void SelectFrames(std::size_t first, std::size_t last);
    void Toast(const std::string& text, plUiToastKind kind = plUiToastKind::Info);
    void AddRecent(const std::string& path);

    // --- drawing helpers ---
    void Text(const plUiRect& rect, std::string_view text, float fSize, const Color& color, plUiTextHAlign::Enum align = plUiTextHAlign::Left, plUiFontSlot slot = plUiFontSlot::Body);
    void Mono(const plUiRect& rect, std::string_view text, float fSize, const Color& color, plUiTextHAlign::Enum align = plUiTextHAlign::Left);
    float TextWidth(std::string_view text, float fSize, plUiFontSlot slot = plUiFontSlot::Body);
    /// A button as wide as its label at x, y (28 high). Returns whether it was clicked and moves x past it.
    bool ToolButton(float& ref_x, float y, std::string_view label, plUiButtonStyle style = plUiButtonStyle::Secondary, bool bDisabled = false, const char* szIcon = nullptr);
    /// The same, placed leftwards from ref_right.
    bool ToolButtonRight(float& ref_right, float y, std::string_view label, plUiButtonStyle style = plUiButtonStyle::Secondary, bool bDisabled = false, const char* szIcon = nullptr);
    void Panel(const plUiRect& rect);
    void EmptyState(const plUiRect& rect, std::string_view title, std::string_view body);
    /// Shows 'why' as the tooltip of a control drawn disabled at 'rect' (disabled widgets take no hover of their own).
    void ExplainDisabled(const plUiRect& rect, std::string_view key, std::string_view why);
    /// The rectangle of the button ToolButtonRight just drew, given 'right' from before and after the call.
    static plUiRect LastToolButtonRight(float rightBefore, float rightAfter, float y);
    /// A small card that follows the mouse, for hover read-outs with more than one line.
    void HoverCard(std::string_view title, std::string_view line1, std::string_view line2 = {});
    /// A grey for a scope name: the same name always gets the same shade.
    Color NameShade(std::uint32_t nameId) const;
    std::string ThreadLabel(std::uint64_t threadId) const;
    std::string SymbolLabel(std::uint64_t address, bool bWithFile) const;

    // --- Spine.cpp: frame ribbon and budget ledger ---
    void DrawRibbon(const plUiRect& rect);
    void DrawLedger(const plUiRect& rect);
    void RibbonWindow(std::size_t& out_first, std::size_t& out_count) const;

    // --- StartPage.cpp ---
    void DrawStartPage(const plUiRect& rect);

    // --- TimelinePage.cpp ---
    void DrawTimelinePage(const plUiRect& rect);
    void FitTimeline();

    // --- Inspector.cpp ---
    void DrawInspector(const plUiRect& rect);

    // --- pages ---
    void DrawScopesPage(const plUiRect& rect);
    void DrawGpuPage(const plUiRect& rect);
    void DrawCountersPage(const plUiRect& rect);
    void DrawGroupPage(const plUiRect& rect);
    void DrawGroupBands(const plUiRect& rect, const pprf::Group& group, std::size_t start, std::size_t count, bool lanes);
    static Color GroupKeyColor(std::size_t index);
    void OpenGroup(std::size_t index);
    void RememberGroupSelection();
    void DrawSamplesPage(const plUiRect& rect);
    void DrawMarkersPage(const plUiRect& rect);
    void DrawHitchesPage(const plUiRect& rect);
    void DrawMemoryPage(const plUiRect& rect);
    void DrawLeaksPage(const plUiRect& rect);
    void DrawComparePage(const plUiRect& rect);
    /// Draws series over the slots [first, first + count) with a value axis, the selection band and a hover read-out.
    /// Clicking or dragging selects frames. Returns the hovered slot or -1.
    std::int64_t DrawPlot(plUiId id, const plUiRect& rect, std::string_view title, const std::vector<PlotSeries>& series, std::size_t first, std::size_t count, std::string_view unit, bool bFromZero);

    plUiApp& m_App;
    plUiContext& m_Ui;
    plUiTheme m_Theme;
    plUiActionRegistry m_Actions;
    plUiCommandPaletteState m_Palette;
    plUiToastStack m_Toasts;
    plUiInputState m_SnapshotInput;
    plUiSwapChainId m_SwapChain = plUiInvalidSwapChainId;
    plUiSizeU32 m_Size = plUiSizeU32(1440, 900);
    bool m_bHeadless = false;
    std::atomic<bool> m_bWakePending{false};

    std::unique_ptr<Session> m_Session;
    std::unique_ptr<Session> m_Baseline; ///< the capture the Compare page measures against
    Page m_Page = Page::Timeline;
    std::size_t m_Group = 0, m_Metric = 0, m_Row = 0;
    float m_RailScroll = 0, m_GroupScroll = 0;
    std::array<plUiTextEditState, 8> m_GroupFilters;
    std::array<bool, 8> m_Nonzero{};
    std::array<pprf::ValueFilter, 8> m_ValueFilters{};
    std::array<pprf::ViewOptions, 8> m_ViewOptions{};
    bool m_RevealGroupRow = false;
    float m_fInspectorWidth = 340.0f;
    std::vector<std::string> m_Recent;
    std::optional<std::filesystem::path> m_Drop;

    // hover card, drawn at the end of the frame
    bool m_bHoverCard = false;
    std::string m_sHoverTitle, m_sHoverLine1, m_sHoverLine2;

    // dialogs
    plUiInputDialog m_ConnectDialog;
    plUiInputDialog m_BudgetDialog;
    plUiInputDialog m_BookmarkDialog;
    plUiMessageBox m_MessageBox;
    plUiTextEditState m_ConnectAddress;
    bool m_bModulesOpen = false;
    plUiTableState m_ModulesTable;

    // ribbon
    std::size_t m_uiRibbonFirst = 0;
    std::size_t m_uiRibbonCount = 0; ///< 0: the whole capture, or the newest frames while following a live session
    std::size_t m_uiRibbonAnchor = 0;
    std::uint32_t m_uiBudgetChoice = 0;

    // timeline
    double m_fTlStartUs = 0;  ///< left edge, relative to the begin of the first selected frame
    double m_fTlSpanUs = 0;   ///< 0: fit the selection on the next draw
    float m_fTlScrollY = 0;
    std::size_t m_uiTlFitFirst = ~std::size_t(0);
    std::size_t m_uiTlFitLast = ~std::size_t(0);
    std::uint32_t m_uiTlShade = 0; ///< 0 by name, 1 by slowness
    std::set<std::uint64_t> m_TlFolded;
    plUiVec2 m_vTlPress = plUiVec2::MakeZero();
    bool m_bTlDragging = false;
    struct Instance
    {
      std::size_t slot = ~std::size_t(0);
      std::uint64_t threadId = 0;
      std::uint32_t index = 0;
      bool gpu = false;
      bool IsValid() const { return slot != ~std::size_t(0); }
    } m_SelInstance;
    Instance m_TlPressInstance;        ///< what the mouse went down on in the timeline; nothing is hovered while it is held
    std::uint32_t m_uiTlPressName = 0;
    std::optional<pprf::GpuQueue> m_TlPressQueue;

    // inspector
    std::uint32_t m_uiInspectorTab = 0;
    plUiTableState m_InspectorTable;

    // scopes page
    std::uint32_t m_uiScopesMode = 0;  ///< 0 flat list, 1 call tree
    std::uint32_t m_uiScopesRange = 0; ///< 0 selected frames, 1 whole capture
    plUiTextEditState m_ScopesFilter;
    plUiTableState m_ScopesTable;
    plUiTreeState m_ScopesTree;
    std::vector<std::uint32_t> m_ScopesOrder;
    std::uint64_t m_uiScopesOrderKey = 0;

    // other pages
    plUiTableState m_GpuTable;
    std::vector<std::uint32_t> m_GpuOrder;
    std::set<std::uint32_t> m_CountersHidden;
    float m_fCountersScroll = 0.0f;
    float m_fCountersListScroll = 0.0f;
    plUiTextEditState m_CountersFilter;
    double m_dCountersStart = 0.0;  ///< first frame slot the counter charts show
    double m_dCountersSpan = 0.0;   ///< frames the user zoomed to; 0 follows the ribbon
    double m_dCountersView = 0.0;   ///< frames shown this frame
    double m_dCountersGrab = 0.0;   ///< where in the window the navigator was grabbed
    std::uint32_t m_uiCountersNavMode = 0; ///< 1 left edge, 2 right edge, 3 the window
    std::uint32_t m_uiSamplesMode = 0;
    plUiTableState m_SamplesTable;
    plUiTableState m_MarkersTable;
    std::uint32_t m_uiMarkerFilter = 0; ///< 0 all, else category + 1
    plUiTableState m_HitchesTable;
    struct MemoryUi
    {
      std::uint32_t track = 0, mode = 0;
      bool unnamed = false, allocators = false;
      std::string prefix, selected;
      std::unordered_map<std::string, bool> folded;
      plUiTextEditState search;
      float scroll = 0;
      unsigned prefixPage = 0;
    } m_Memory;
    plUiTableState m_LeaksTable;
    std::uint32_t m_uiLeakFilter = 0;   ///< 0 all, else verdict + 1
    std::uint32_t m_uiLeakSelected = plUiInvalidIndex;
    std::uint32_t m_uiCompareKind = 0;   ///< 0 CPU scopes, 1 GPU passes
    std::uint32_t m_uiCompareFilter = 0; ///< 0 all, 1 slower, 2 faster, 3 new or removed
    float m_fCompareNoiseMs = 0.05f;
    plUiTableState m_CompareTable;
  };
} // namespace ppv
