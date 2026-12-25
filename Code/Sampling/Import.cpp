#define NOMINMAX
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <sampling/Events.h>
#include <format>
#include <future>

namespace sampling
{
  namespace
  {
    // Classic provider task GUIDs, not the system logger's control GUID.
    constexpr GUID perf{0xce1dbfb4,0x137e,0x4da6,{0x87,0xb0,0x3f,0x59,0xaa,0x10,0x2c,0xbc}};
    constexpr GUID walk{0xdef2fe46,0x7bd6,0x4b80,{0xbd,0x94,0xf5,0x7f,0xe2,0x0d,0x0c,0xe3}};
    constexpr GUID image{0x2cb15d1d,0x5fc1,0x11d2,{0xab,0xe1,0x00,0xa0,0xc9,0x11,0xf5,0x18}};
    constexpr GUID process{0x3d6fa8d0,0xfe05,0x11d0,{0x9d,0xda,0x00,0xc0,0x4f,0xd7,0xba,0x7c}};
    constexpr GUID thread{0x3d6fa8d1,0xfe05,0x11d0,{0x9d,0xda,0x00,0xc0,0x4f,0xd7,0xba,0x7c}};
    constexpr GUID debug{0xb3e675d7,0x2554,0x4f18,{0x83,0x0b,0x27,0x62,0x73,0x25,0x60,0xde}};

    struct Reader
    {
      Events events;
      bool failed = false;

      static void WINAPI Record(EVENT_RECORD* r) noexcept
      {
        auto& self = *static_cast<Reader*>(r->UserContext);
        const auto& h = r->EventHeader;
        if (self.failed || (h.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER)) return;
        Provider type;
        if (h.ProviderId == perf) type = Provider::Perf;
        else if (h.ProviderId == walk) type = Provider::Walk;
        else if (h.ProviderId == process) type = Provider::Process;
        else if (h.ProviderId == thread) type = Provider::Thread;
        else if (h.ProviderId == image) type = Provider::Image;
        else if (h.ProviderId == debug) type = Provider::Debug;
        else return;
        try
        {
          self.events.Add(type, h.EventDescriptor.Opcode, h.EventDescriptor.Version, h.TimeStamp.QuadPart,
            {static_cast<const unsigned char*>(r->UserData), r->UserDataLength});
        }
        catch (...) { self.failed = true; }
      }

      static ULONG WINAPI Buffer(EVENT_TRACE_LOGFILEW* log)
      {
        auto& self = *static_cast<Reader*>(log->Context);
        return !self.failed && !self.events.Full();
      }
    };
  }

  // Consumers never control the session. The controller closes the consumer handle.
  ULONG Consume(EVENT_TRACE_LOGFILEW& log, Events& events, std::promise<TRACEHANDLE>& opened)
  {
    Reader reader{std::move(events)};
    log.Context = &reader;
    log.ProcessTraceMode = PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP | PROCESS_TRACE_MODE_REAL_TIME;
    log.EventRecordCallback = Reader::Record;
    log.BufferCallback = Reader::Buffer;
    TRACEHANDLE handle = OpenTraceW(&log);
    const auto error = GetLastError();
    opened.set_value(handle);
    if (handle == INVALID_PROCESSTRACE_HANDLE) return error;
    const auto status = ProcessTrace(&handle, 1, nullptr, nullptr);
    events = std::move(reader.events);
    return reader.failed ? ERROR_OUTOFMEMORY : status;
  }

  Trace Import(const std::filesystem::path& etl)
  {
    if (!LocalFile(etl, 2ull << 30)) return {.error = "Choose a local ETL (fixed disk, no links, maximum 2 GiB)."};
    Reader reader;
    EVENT_TRACE_LOGFILEW log{};
    auto name = std::filesystem::absolute(etl).wstring();
    log.LogFileName = name.data();
    log.Context = &reader;
    log.ProcessTraceMode = PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    log.EventRecordCallback = Reader::Record;
    log.BufferCallback = Reader::Buffer;
    TRACEHANDLE handle = OpenTraceW(&log);
    if (handle == INVALID_PROCESSTRACE_HANDLE)
      return {.error = std::format("OpenTrace failed (Windows error {}). Check the local ETL.", GetLastError())};
    const auto& header = log.LogfileHeader;
    const ULONG clock = header.ReservedFlags & 3;
    const Tick freq = clock == 1 ? header.PerfFreq.QuadPart : clock == 2 ? 10000000 : 0;
    if (!freq || header.PointerSize != 8)
    {
      CloseTrace(handle);
      return {.error = "Requires a native x64 ETL with a QPC or system-time clock."};
    }
    const auto status = ProcessTrace(&handle, 1, nullptr, nullptr);
    CloseTrace(handle);
    if (reader.failed || (status != ERROR_SUCCESS && !reader.events.Full()))
      return {.error = std::format("ETL decoding failed (Windows error {}).", status)};
    return reader.events.Finish(freq, Tick(header.EventsLost) + header.BuffersLost);
  }
}
