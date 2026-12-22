#pragma once
// One open capture (a .plprof file, the built-in demo or a live connection) and everything the views derive from it:
// the frame selection, per-scope statistics, the call tree, GPU pass statistics and the hitch list.
#include <pprf/Analysis.h>
#include <pprf/Capture.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ppv
{
  class LiveClient;

  /// One scope name aggregated over a frame range, all threads together.
  struct ScopeRow
  {
    std::uint32_t nameId = 0;
    std::uint64_t calls = 0;
    double totalMs = 0; ///< inclusive
    double selfMs = 0;  ///< without direct children
    double maxMs = 0;   ///< longest single call
    std::uint32_t frames = 0;
  };

  /// A node of the merged call tree. Node 0 is the root, its children are the threads.
  struct TreeNode
  {
    std::uint32_t nameId = 0;
    std::uint64_t threadId = 0; ///< set on thread nodes only
    std::int32_t parent = -1;
    bool isThread = false;
    std::uint64_t calls = 0;
    double totalMs = 0;
    double selfMs = 0;
    std::vector<std::uint32_t> children;
  };

  struct GpuRow
  {
    std::uint32_t nameId = 0;
    pprf::GpuQueue queue = pprf::GpuQueue::Graphics;
    std::uint64_t calls = 0;
    double totalMs = 0;
    double maxMs = 0; ///< longest single pass
    double p95Ms = 0; ///< of the per-frame time
    double cpuRecordMs = 0;
    std::uint64_t draws = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t barriers = 0;
  };

  /// One top-level block of the main thread, averaged per frame, for the budget ledger.
  struct LedgerBlock
  {
    std::uint32_t nameId = 0;
    double ms = 0;
  };

  struct RangeStats
  {
    std::size_t first = 0;
    std::size_t last = 0;
    std::size_t frames = 0;
    std::uint64_t version = 0;
    bool valid = false;
    double cpuMs = 0; ///< average frame time
    double gpuMs = 0;
    std::vector<ScopeRow> rows;
    std::unordered_map<std::uint32_t, std::uint32_t> rowIndex;
    std::vector<TreeNode> tree;
    std::vector<GpuRow> gpu;
    std::vector<LedgerBlock> ledger;

    const ScopeRow* Find(std::uint32_t nameId) const
    {
      const auto it = rowIndex.find(nameId);
      return it == rowIndex.end() ? nullptr : &rows[it->second];
    }
  };

  struct FrameSummary
  {
    std::size_t frames = 0;
    double medianMs = 0;
    double p95Ms = 0;
    double p99Ms = 0;
    double avgMs = 0;
    double maxMs = 0;
    std::size_t overBudget = 0;
    std::size_t hitches = 0;
  };

  struct HitchCulprit
  {
    std::uint32_t nameId = 0;
    float ms = 0;
    float medianMs = 0;
  };

  struct HitchRow
  {
    std::size_t slot = 0;
    std::uint64_t frameIndex = 0;
    float frameMs = 0;
    HitchCulprit culprits[3];
    std::uint32_t stallStackId = 0;
  };

  /// Live controls that need the application's cooperation.
  enum class LiveControl
  {
    Capture,    ///< Stop and Start capture (Unsubscribe and Subscribe)
    Detail,     ///< the detail level (Subscribe)
    DeepDetail, ///< the Deep detail level in particular
    Bookmark,
    LeakMark,
    LeakCycle,
  };

  enum class LiveState
  {
    None,       ///< a file or the demo
    Connecting,
    Connected,
    Failed,
    Closed,     ///< the application went away; the frames stay
  };

  class Session
  {
  public:
    Session();
    ~Session();

    static std::unique_ptr<Session> Open(const std::filesystem::path& path, std::string* out_error);
    static std::unique_ptr<Session> Demo(std::uint32_t seed = 1, double slowdown = 1.0);
    /// Starts connecting in the background. 'wake' is called from the network thread whenever data arrived.
    static std::unique_ptr<Session> Connect(const std::string& host, std::uint16_t port, std::function<void()> wake);

    /// Decodes what the connection received since the last call. Returns whether anything changed.
    bool Pump();

    // --- frames ---
    const std::vector<pprf::FrameRecord>& Frames() const { return cap.GetFrames(); }
    std::size_t FrameCount() const { return cap.GetFrames().size(); }
    double FrameMs(std::size_t slot) const { return Frames()[slot].frame.cpuUs / 1000.0; }
    double GpuMs(std::size_t slot) const { return Frames()[slot].frame.gpuUs / 1000.0; }
    /// The frame's begin and its length up to the next frame's begin, in microseconds.
    std::uint64_t FrameBeginUs(std::size_t slot) const { return Frames()[slot].frame.beginUs; }
    std::uint64_t FrameSpanUs(std::size_t slot) const;
    std::size_t SlotOfFrame(std::uint64_t frameIndex) const;

    double AppBudgetMs() const { return cap.HasHello() && cap.GetHello().frameBudgetMs > 0 ? cap.GetHello().frameBudgetMs : 16.67; }
    double BudgetMs() const { return budgetOverrideMs > 0 ? budgetOverrideMs : AppBudgetMs(); }

    std::string_view Name(std::uint32_t id) const { return cap.GetString(id); }
    /// The main thread's id: the first thread of kind Main, else the first thread with scopes.
    std::uint64_t MainThread() const;

    // --- selection ---
    void Select(std::size_t first, std::size_t last);
    void SelectLatest();
    void SelectSlowest(); ///< the slowest frame that has scopes, the selection a capture opens with
    std::size_t SelectedFrames() const { return FrameCount() == 0 ? 0 : selLast - selFirst + 1; }

    // --- derived data, cached until the capture or the selection changes ---
    const RangeStats& Selection();
    const RangeStats& Whole();
    const FrameSummary& Summary();
    const std::vector<HitchRow>& Hitches();
    /// Median self time of one call of the scope, over a sample of the capture's frames. 0 when unknown.
    float MedianSelfMs(std::uint32_t nameId);

    // --- live ---
    LiveState State() const;
    bool IsLive() const { return m_client != nullptr; }
    /// Stops taking frames: tells the application to stop sending and ignores frame data that still arrives. The frames
    /// collected so far stay and every view keeps working.
    void StopCapture();
    void StartCapture();
    void Bookmark(const std::string& text);
    void SetDetail(pprf::Detail detail);
    /// Leak hunting: remember what is allocated now, or let the application run play/stop cycles and report what grew.
    void LeakMark(const std::string& label);
    void LeakCycle(std::uint8_t cycles);
    /// Prefer the explicit Hello mask, with producer inference only for legacy peers.
    std::string WhyUnsupported(LiveControl control) const;
    std::uint64_t KeptBytes() const { return m_keptBytes; }
    /// Every byte the application sent, kept or not; after Stop capture it should stay flat.
    std::uint64_t ReceivedBytes() const { return m_receivedBytes; }
    const std::string& LiveError() const { return m_liveError; }

    pprf::Capture cap;
    std::string title;          ///< file name, "Demo capture" or the application's name
    std::filesystem::path path; ///< empty unless opened from or saved to a file
    bool capturing = false;     ///< live and taking frames
    bool follow = true;         ///< live: the selection follows the newest frame
    bool unsaved = false;
    double budgetOverrideMs = 0; ///< viewer-side budget; 0 uses the application's
    std::size_t selFirst = 0;
    std::size_t selLast = 0;
    std::uint32_t selName = 0; ///< the selected scope or GPU pass name
    std::optional<pprf::GpuQueue> selQueue;
    bool MatchesGpu(std::uint32_t name, pprf::GpuQueue queue) const
    {
      return selName == name && (!selQueue || *selQueue == queue);
    }
    std::uint64_t version = 1; ///< goes up whenever the capture's data changes
    pprf::Detail detail = pprf::Detail::Frame;

  private:
    void Compute(RangeStats& out, std::size_t first, std::size_t last);
    void ComputeMedians();
    void Send(const std::vector<std::uint8_t>& packets);
    bool Throttled(std::chrono::steady_clock::time_point& stamp, double seconds) const;

    RangeStats m_selection;
    RangeStats m_whole;
    FrameSummary m_summary;
    std::uint64_t m_summaryVersion = 0;
    double m_summaryBudget = 0;
    std::vector<HitchRow> m_hitches;
    std::uint64_t m_hitchVersion = 0;
    double m_hitchBudget = 0;
    std::unordered_map<std::uint32_t, float> m_medians;
    std::uint64_t m_medianVersion = 0;
    std::chrono::steady_clock::time_point m_wholeStamp;
    std::chrono::steady_clock::time_point m_medianStamp;
    std::chrono::steady_clock::time_point m_summaryStamp;

    std::unique_ptr<LiveClient> m_client;
    std::vector<std::uint8_t> m_stream; ///< received bytes not decoded yet (a partial packet)
    std::size_t m_discardRemaining = 0;
    std::uint64_t m_keptBytes = 0;
    std::uint64_t m_receivedBytes = 0;
    std::string m_liveError;
    bool m_sawHello = false;
    bool m_resumeFollow = true;
  };

  /// Self time in microseconds of every scope of a packet (scopes are in call order with their depth).
  void ComputeSelfUs(const pprf::ScopesPacket& packet, std::vector<std::uint32_t>& out_selfUs, std::vector<std::int32_t>* out_parents = nullptr);
} // namespace ppv
