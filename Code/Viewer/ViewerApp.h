#pragma once
// The viewer application: one window with the frame ribbon and budget ledger on top, the page rail on the left, the
// current page in the middle and the inspector on the right.
#include <Foundation/Basics.h>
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
  using Color = plColorGammaUB;

  enum class Page : plUInt32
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
    Count
  };

  struct Options
  {
    std::string snapshotPath; ///< render one frame offscreen to this .bmp and exit
    std::string openPath;
    std::string scope;        ///< select this scope name
    std::string host;         ///< connect to this address on start
    bool demo = false;
    bool compareDemo = false; ///< also load a second demo capture as the baseline
    plUInt32 page = 0;
    plInt32 selFirst = -1;
    plInt32 selLast = -1;
    plInt32 tab = -1;         ///< sub-tab of the page or the inspector
    float mouseX = -1.0f;     ///< snapshot only: where the mouse rests
    float mouseY = -1.0f;
    plSizeU32 size = plSizeU32(1440, 900);
    struct Gesture
    {
      plVec2 from = plVec2::MakeZero();
      plVec2 to = plVec2::MakeZero(); ///< equal to 'from' for a click
      bool doubleClick = false;
      float wheel = 0.0f;  ///< non-zero: a wheel turn at 'from' instead of a click
      bool ctrl = false;
      bool shift = false;
    };
    std::vector<Gesture> gestures; ///< snapshot only: clicks and drags played before the picture is taken
    plUInt32 waitMs = 0;      ///< snapshot only: receive live data this long before drawing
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

  private:
    // --- ViewerApp.cpp: frame, chrome, commands ---
    void OnFrame(plUiContext& ref_ui, const plRectFloat& client);
    void RegisterActions();
    void DrawTitleBar(const plRectFloat& rect);
    void DrawRail(const plRectFloat& rect);
    void DrawStatusBar(const plRectFloat& rect);
    void DrawOverlays(const plRectFloat& client);
    void DrawPage(const plRectFloat& rect);
    void SetSession(std::unique_ptr<Session> session);
    void OpenFileDialog(bool bBaseline);
    void OpenFile(const std::string& path, bool bBaseline);
    void SaveFileDialog();
    void ConnectTo(const std::string& address);
    void CloseSession();
    void SelectScope(std::uint32_t nameId);
    void SelectFrames(std::size_t first, std::size_t last);
    void Toast(const std::string& text, plUiToastKind kind = plUiToastKind::Info);
    void AddRecent(const std::string& path);

    // --- drawing helpers ---
    void Text(const plRectFloat& rect, std::string_view text, float fSize, const Color& color, plUiTextHAlign::Enum align = plUiTextHAlign::Left, plUiFontSlot slot = plUiFontSlot::Body);
    void Mono(const plRectFloat& rect, std::string_view text, float fSize, const Color& color, plUiTextHAlign::Enum align = plUiTextHAlign::Left);
    float TextWidth(std::string_view text, float fSize, plUiFontSlot slot = plUiFontSlot::Body);
    /// A button as wide as its label at x, y (28 high). Returns whether it was clicked and moves x past it.
    bool ToolButton(float& ref_x, float y, std::string_view label, plUiButtonStyle style = plUiButtonStyle::Secondary, bool bDisabled = false, const char* szIcon = nullptr);
    /// The same, placed leftwards from ref_right.
    bool ToolButtonRight(float& ref_right, float y, std::string_view label, plUiButtonStyle style = plUiButtonStyle::Secondary, bool bDisabled = false, const char* szIcon = nullptr);
    void Panel(const plRectFloat& rect);
    void EmptyState(const plRectFloat& rect, std::string_view title, std::string_view body);
    /// A small card that follows the mouse, for hover read-outs with more than one line.
    void HoverCard(std::string_view title, std::string_view line1, std::string_view line2 = {});
    /// A grey for a scope name: the same name always gets the same shade.
    Color NameShade(std::uint32_t nameId) const;
    std::string ThreadLabel(std::uint64_t threadId) const;
    std::string SymbolLabel(std::uint64_t address, bool bWithFile) const;

    // --- Spine.cpp: frame ribbon and budget ledger ---
    void DrawRibbon(const plRectFloat& rect);
    void DrawLedger(const plRectFloat& rect);
    void RibbonWindow(std::size_t& out_first, std::size_t& out_count) const;

    // --- StartPage.cpp ---
    void DrawStartPage(const plRectFloat& rect);

    // --- TimelinePage.cpp ---
    void DrawTimelinePage(const plRectFloat& rect);
    void FitTimeline();

    // --- Inspector.cpp ---
    void DrawInspector(const plRectFloat& rect);

    // --- pages ---
    void DrawScopesPage(const plRectFloat& rect);
    void DrawGpuPage(const plRectFloat& rect);
    void DrawCountersPage(const plRectFloat& rect);
    void DrawSamplesPage(const plRectFloat& rect);
    void DrawMarkersPage(const plRectFloat& rect);
    void DrawHitchesPage(const plRectFloat& rect);
    void DrawMemoryPage(const plRectFloat& rect);
    void DrawLeaksPage(const plRectFloat& rect);
    void DrawComparePage(const plRectFloat& rect);
    /// Draws series over the slots [first, first + count) with a value axis, the selection band and a hover read-out.
    /// Clicking or dragging selects frames. Returns the hovered slot or -1.
    plInt64 DrawPlot(plUiId id, const plRectFloat& rect, std::string_view title, const std::vector<PlotSeries>& series, std::size_t first, std::size_t count, std::string_view unit, bool bFromZero);

    plUiApp& m_App;
    plUiContext& m_Ui;
    plUiTheme m_Theme;
    plUiActionRegistry m_Actions;
    plUiCommandPaletteState m_Palette;
    plUiToastStack m_Toasts;
    plUiInputState m_SnapshotInput;
    plUiSwapChainId m_SwapChain = plUiInvalidSwapChainId;
    plSizeU32 m_Size = plSizeU32(1440, 900);
    bool m_bHeadless = false;
    std::atomic<bool> m_bWakePending{false};

    std::unique_ptr<Session> m_Session;
    std::unique_ptr<Session> m_Baseline; ///< the capture the Compare page measures against
    Page m_Page = Page::Timeline;
    float m_fInspectorWidth = 340.0f;
    std::vector<std::string> m_Recent;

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
    plUInt32 m_uiBudgetChoice = 0;

    // timeline
    double m_fTlStartUs = 0;  ///< left edge, relative to the begin of the first selected frame
    double m_fTlSpanUs = 0;   ///< 0: fit the selection on the next draw
    float m_fTlScrollY = 0;
    std::size_t m_uiTlFitFirst = ~std::size_t(0);
    std::size_t m_uiTlFitLast = ~std::size_t(0);
    plUInt32 m_uiTlShade = 0; ///< 0 by name, 1 by slowness
    std::set<std::uint64_t> m_TlFolded;
    plVec2 m_vTlPress = plVec2::MakeZero();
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

    // inspector
    plUInt32 m_uiInspectorTab = 0;
    plUiTableState m_InspectorTable;

    // scopes page
    plUInt32 m_uiScopesMode = 0;  ///< 0 flat list, 1 call tree
    plUInt32 m_uiScopesRange = 0; ///< 0 selected frames, 1 whole capture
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
    plUInt32 m_uiCountersNavMode = 0; ///< 1 left edge, 2 right edge, 3 the window
    plUInt32 m_uiSamplesMode = 0;
    plUiTableState m_SamplesTable;
    plUiTableState m_MarkersTable;
    plUInt32 m_uiMarkerFilter = 0; ///< 0 all, else category + 1
    plUiTableState m_HitchesTable;
    plUiTreeState m_MemoryTree;
    plUiTableState m_LeaksTable;
    plUInt32 m_uiLeakFilter = 0;   ///< 0 all, else verdict + 1
    plUInt32 m_uiLeakSelected = plInvalidIndex;
    plUInt32 m_uiCompareKind = 0;   ///< 0 CPU scopes, 1 GPU passes
    plUInt32 m_uiCompareFilter = 0; ///< 0 all, 1 slower, 2 faster, 3 new or removed
    float m_fCompareNoiseMs = 0.05f;
    plUiTableState m_CompareTable;
  };
} // namespace ppv
