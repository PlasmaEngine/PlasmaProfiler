#pragma once

#include <pprf/Packets.h>

#include <unordered_map>
#include <vector>

namespace pprf
{
  /// Tracks continuous scope slices in capture order. Start a fresh instance for each selected frame range.
  /// A missing predecessor, a gap in time or a different thread, depth, object or name starts a new observed call.
  class ScopeCalls
  {
  public:
    /// Duration already counted for this call, or zero for its first observed segment.
    std::uint64_t PreviousUs(const Frame& frame, std::uint64_t threadId, const Scope& scope)
    {
      const bool fromPrevious = (scope.flags & ScopeFlags::Straddle) != 0 && scope.beginDeltaUs == 0;
      const bool reachesEnd = static_cast<std::uint64_t>(scope.beginDeltaUs) + scope.durationUs == frame.cpuUs;
      if (!fromPrevious && !reachesEnd)
        return 0;

      auto& stack = m_ends[threadId];
      if (stack.size() <= scope.depth)
        stack.resize(scope.depth + 1);
      End& end = stack[scope.depth];
      const bool same = fromPrevious && end.frameIndex + 1 == frame.frameIndex && end.timeUs == frame.beginUs &&
                        end.nameId == scope.nameId && end.objectId == scope.objectId;
      const std::uint64_t previous = same ? end.durationUs : 0;
      if (reachesEnd)
        end = {frame.frameIndex, frame.beginUs + frame.cpuUs, previous + scope.durationUs, scope.nameId, scope.objectId};
      else
        end = {};
      return previous;
    }

  private:
    struct End
    {
      std::uint64_t frameIndex = 0, timeUs = 0, durationUs = 0;
      std::uint32_t nameId = 0, objectId = 0;
    };
    std::unordered_map<std::uint64_t, std::vector<End>> m_ends;
  };
} // namespace pprf
