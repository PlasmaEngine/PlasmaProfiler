#define NOMINMAX
#include <windows.h>
#include <evntrace.h>
#include <tlhelp32.h>
#include <sampling/Recorder.h>
#include <sampling/Events.h>
#include <algorithm>
#include <format>

namespace sampling
{
  ULONG Consume(EVENT_TRACE_LOGFILEW&, Events&, std::promise<TRACEHANDLE>&);
  namespace
  {
    struct Handle
    {
      HANDLE value = nullptr;
      ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
      Handle(const Handle&) = delete;
      explicit Handle(HANDLE h = nullptr) : value(h) {}
    };

    std::string Utf8(const std::wstring& name)
    {
      const int size = WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, nullptr, 0, nullptr, nullptr);
      if (!size) return {};
      std::string s(size, '\0');
      WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, s.data(), size, nullptr, nullptr);
      s.pop_back();
      return s;
    }

    bool Inspect(HANDLE h, Target& t)
    {
      FILETIME start{}, exit{}, kernel{}, user{};
      USHORT machine{}, native{};
      wchar_t path[32768];
      DWORD length = ARRAYSIZE(path);
      if (!h || WaitForSingleObject(h, 0) != WAIT_TIMEOUT ||
          !IsWow64Process2(h, &machine, &native) || machine || native != IMAGE_FILE_MACHINE_AMD64 ||
          !GetProcessTimes(h, &start, &exit, &kernel, &user) ||
          !QueryFullProcessImageNameW(h, 0, path, &length)) return false;
      const auto name = Utf8(std::filesystem::path(path).filename().wstring());
      const Tick created = (Tick(start.dwHighDateTime) << 32) | start.dwLowDateTime;
      if (name != t.name || !created || (t.created && created != t.created)) return false;
      t.created = created;
      return true;
    }

    // Read only PE metadata for the selected executable. Never follow embedded
    // PDB paths or inspect application data. Unreadable headers leave offsets.
    Image Executable(const Target& target)
    {
      Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, target.pid));
      MODULEENTRY32W module{};
      module.dwSize = sizeof(module);
      if (!Module32FirstW(snap.value, &module) || Utf8(module.szModule) != target.name) return {};
      Image image{reinterpret_cast<Tick>(module.modBaseAddr), module.modBaseSize, 0, UINT64_MAX, target.name};
      Handle h(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, target.pid));
      Target check = target;
      if (!Inspect(h.value, check)) return image;
      auto read = [&](Tick offset, auto& value) {
        return offset <= image.size && sizeof(value) <= image.size - offset &&
          ReadProcessMemory(h.value, reinterpret_cast<void*>(image.base + offset), &value, sizeof(value), nullptr);
      };
      IMAGE_DOS_HEADER dos{};
      IMAGE_NT_HEADERS64 nt{};
      if (!read(0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
          !read(dos.e_lfanew, nt) || nt.Signature != IMAGE_NT_SIGNATURE ||
          nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
          nt.OptionalHeader.SizeOfImage != image.size ||
          nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG) return image;
      const auto dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
      if (!dir.VirtualAddress || dir.Size > 64 * sizeof(IMAGE_DEBUG_DIRECTORY)) return image;
      for (size_t i = 0; i + sizeof(IMAGE_DEBUG_DIRECTORY) <= dir.Size; i += sizeof(IMAGE_DEBUG_DIRECTORY))
      {
        IMAGE_DEBUG_DIRECTORY entry{};
        struct CodeView { DWORD signature; Build build; } cv{};
        static_assert(sizeof(cv) == 24);
        if (!read(dir.VirtualAddress + i, entry) || entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW ||
            entry.SizeOfData < sizeof(cv) || !entry.AddressOfRawData ||
            !read(entry.AddressOfRawData, cv) || cv.signature != 0x53445352 || !cv.build.Valid()) continue;
        if (image.build.Valid() && image.build != cv.build) { image.build = {}; break; }
        image.build = cv.build;
      }
      return image;
    }

    // https://learn.microsoft.com/windows/win32/etw/configuring-and-starting-a-systemtraceprovider-session
    constexpr GUID sessionId{0xf19763ab,0x7d42,0x4f8e,{0xa8,0x91,0x3e,0xb6,0x24,0xc1,0x14,0x52}};
    constexpr wchar_t logger[] = L"PlasmaProfiler.LocalCpu";
    struct Properties
    {
      EVENT_TRACE_PROPERTIES data{};
      wchar_t name[1025]{}, file[1025]{};
      Properties()
      {
        data.Wnode.BufferSize = sizeof(*this);
        data.LoggerNameOffset = offsetof(Properties, name);
        data.LogFileNameOffset = offsetof(Properties, file);
      }
    };

    struct Session
    {
      TRACEHANDLE owned = 0;
      Tick lost = 0;
      ULONG Start()
      {
        Properties p;
        p.data.LogFileNameOffset = 0;
        p.data.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p.data.Wnode.Guid = sessionId;
        p.data.Wnode.ClientContext = 1; // QPC
        p.data.LogFileMode = EVENT_TRACE_SYSTEM_LOGGER_MODE | EVENT_TRACE_REAL_TIME_MODE;
        p.data.BufferSize = 64;
        p.data.MinimumBuffers = 16;
        p.data.MaximumBuffers = 256;
        p.data.FlushTimer = 1;
        p.data.EnableFlags = EVENT_TRACE_FLAG_PROFILE;
        TRACEHANDLE handle{};
        const ULONG rc = StartTraceW(&handle, logger, &p.data);
        if (rc == ERROR_SUCCESS) owned = handle;
        return rc;
      }
      ULONG Stop()
      {
        if (!owned) return ERROR_SUCCESS;
        Properties p;
        p.data.Wnode.Guid = sessionId;
        // Handle only. Never stop by name, adopt a collision, or stop the NT Kernel Logger.
        const ULONG rc = ControlTraceW(owned, nullptr, &p.data, EVENT_TRACE_CONTROL_STOP);
        if (!rc || rc == ERROR_WMI_INSTANCE_NOT_FOUND || rc == ERROR_MORE_DATA) owned = 0;
        lost = Tick(p.data.EventsLost) + p.data.RealTimeBuffersLost;
        return rc;
      }
      ~Session() { Stop(); }
    };

    // Enable only a privilege already assigned to this worker's impersonation
    // token. No process token changes, UAC, service, shell or child recorder.
    struct ProfileScope
    {
      bool active = false;
      bool Enable()
      {
        if (!ImpersonateSelf(SecurityImpersonation)) return false;
        active = true;
        Handle token;
        TOKEN_PRIVILEGES p{};
        p.PrivilegeCount = 1;
        p.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        return OpenThreadToken(GetCurrentThread(), TOKEN_ADJUST_PRIVILEGES, TRUE, &token.value) &&
          LookupPrivilegeValueW(nullptr, L"SeSystemProfilePrivilege", &p.Privileges[0].Luid) &&
          AdjustTokenPrivileges(token.value, FALSE, &p, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
      }
      ~ProfileScope() { if (active) RevertToSelf(); }
    };
  }

  std::string Availability()
  {
    SYSTEM_INFO sys{};
    GetNativeSystemInfo(&sys);
    if (sys.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_AMD64 || sizeof(void*) != 8)
      return "Requires native Windows x64.";
    Handle token;
    LUID id{};
    DWORD length{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value) ||
        !LookupPrivilegeValueW(nullptr, L"SeSystemProfilePrivilege", &id))
      return "Cannot check Windows profiling rights.";
    GetTokenInformation(token.value, TokenPrivileges, nullptr, 0, &length);
    std::vector<unsigned char> data(length);
    if (!GetTokenInformation(token.value, TokenPrivileges, data.data(), length, &length))
      return "Cannot inspect this token.";
    auto* privileges = reinterpret_cast<TOKEN_PRIVILEGES*>(data.data());
    bool allowed = false;
    for (DWORD i = 0; i < privileges->PrivilegeCount; ++i)
    {
      auto l = privileges->Privileges[i].Luid;
      if (l.LowPart == id.LowPart && l.HighPart == id.HighPart) allowed = true;
    }
    if (!allowed) return "Unavailable: Windows has not assigned Profile system performance to this token. Offline ETL still works.";
    std::vector<Properties> props(128);
    std::vector<EVENT_TRACE_PROPERTIES*> ptrs;
    for (auto& p : props) ptrs.push_back(&p.data);
    ULONG count{};
    if (QueryAllTracesW(ptrs.data(), static_cast<ULONG>(ptrs.size()), &count))
      return "Cannot check for competing ETW sessions. Check trace permissions.";
    for (ULONG i = 0; i < count; ++i)
      if (props[i].data.Wnode.Guid == sessionId || (props[i].data.EnableFlags & EVENT_TRACE_FLAG_PROFILE))
        return "Another profiling session is active. Wait for its owner to finish.";
    return {};
  }

  std::vector<Target> Candidates()
  {
    DWORD current{};
    std::vector<Target> result;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &current) || !Process32FirstW(snapshot.value, &e)) return {};
    do
    {
      DWORD session{};
      if (e.th32ProcessID && e.th32ProcessID != GetCurrentProcessId() &&
          ProcessIdToSessionId(e.th32ProcessID, &session) && session == current)
        result.push_back({e.th32ProcessID, 0, Utf8(e.szExeFile)});
    } while (Process32NextW(snapshot.value, &e));
    std::sort(result.begin(), result.end(), [](const Target& a, const Target& b) { return a.name < b.name; });
    return result;
  }

  bool Identify(Target& target)
  {
    if (!target.pid || target.pid == GetCurrentProcessId()) return false;
    Handle h(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, target.pid));
    return Inspect(h.value, target);
  }

  bool Current(const Target& target)
  {
    Target copy = target;
    return target.created && Identify(copy);
  }

  Image InspectExecutable(const Target& target)
  {
    if (!Current(target)) return {};
    auto image = Executable(target);
    return Current(target) ? image : Image{};
  }

  Trace TargetResult(Trace trace, const Target& target)
  {
    if (!target.created || trace.processes.size() != 1 || trace.processes.front().pid != target.pid ||
        trace.processes.front().hits.empty())
      return {.error = "No verified target stacks. Check sampled stack support and run a CPU workload."};
    auto& p = trace.processes.front();
    p.name = target.name;
    trace.begin = p.hits.front().time;
    trace.end = p.hits.back().time + 1;
    trace.skipped = 0; // pre-filter counters include other processes
    return trace;
  }

  Trace Record(const Target& target, Control& control)
  {
    using namespace std::chrono;
    if (control.cancel || control.stop) return {.error = "Cancelled before recording."};
    if (!target.created || !Current(target)) return {.error = "Target exited or changed. Select again."};
    if (auto reason = Availability(); !reason.empty()) return {.error = reason};
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, target.pid));
    auto check = target;
    if (!Inspect(process.value, check)) return {.error = "Process lifetime changed."};
    const Image exe = InspectExecutable(target);
    ProfileScope privilege;
    if (!privilege.Enable()) return {.error = "Cannot enable the assigned system profiling privilege."};
    if (control.cancel || control.stop || !Current(target)) return {.error = "Start cancelled or target exited."};

    Session session;
    Events events(target.pid);
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    EVENT_TRACE_LOGFILEW log{};
    wchar_t name[] = L"PlasmaProfiler.LocalCpu";
    log.LoggerName = name;
    std::promise<TRACEHANDLE> opened;
    auto ready = opened.get_future();
    const auto started = steady_clock::now();
    if (auto rc = session.Start())
      return {.error = std::format("ETW StartTrace failed ({}). Check system logger rights and other sessions.", rc)};
    CLASSIC_EVENT_ID profile{};
    profile.EventGuid = {0xce1dbfb4,0x137e,0x4da6,{0x87,0xb0,0x3f,0x59,0xaa,0x10,0x2c,0xbc}};
    profile.Type = 46;
    if (auto rc = TraceSetInformation(session.owned, TraceStackTracingInfo, &profile, sizeof(profile)))
    {
      const auto stopped = session.Stop();
      return {.error = std::format("ETW stack tracing failed ({}). Session stop status {}.", rc, stopped)};
    }

    auto consumer = std::async(std::launch::async, [&] { return Consume(log, events, opened); });
    // Include consumer setup in the collection budget. Stop the producer
    // before waiting for a slow consumer to return on cancellation.
    while (ready.wait_for(40ms) != std::future_status::ready)
    {
      if (!control.cancel && !control.stop && steady_clock::now() - started < seconds(MaxSeconds) &&
          WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT) continue;
      control.phase = Phase::Processing;
      const auto stopped = session.Stop();
      const auto late = ready.get();
      if (late != INVALID_PROCESSTRACE_HANDLE) CloseTrace(late);
      consumer.get();
      if (stopped) return {.error = std::format("Could not confirm recorder shutdown ({}).", stopped)};
      return {.error = "Recorder startup cancelled, timed out or lost the target. Samples discarded."};
    }
    const TRACEHANDLE handle = ready.get();
    const bool valid = handle != INVALID_PROCESSTRACE_HANDLE;
    if (valid) control.phase = Phase::Recording;
    while (valid && !control.stop && !control.cancel && consumer.wait_for(0ms) != std::future_status::ready)
    {
      const auto ms = duration_cast<milliseconds>(steady_clock::now() - started).count();
      control.elapsedMs = static_cast<unsigned>(ms);
      if (ms >= MaxSeconds * 1000 || WaitForSingleObject(process.value, 40) != WAIT_TIMEOUT) break;
    }
    control.phase = Phase::Processing;
    const auto stopped = session.Stop();
    if (valid && stopped) CloseTrace(handle);
    const auto result = consumer.get();
    if (valid && !stopped) CloseTrace(handle);
    if (stopped)
      return {.error = std::format("Cannot confirm PlasmaProfiler.LocalCpu stopped ({}). Check ETW session status.", stopped)};
    if (control.cancel) return {.error = "Cancelled. Discarded the recording."};
    if (!Current(target) || WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT)
      return {.error = "Target exited or changed. Recording discarded."};
    if (events.Full()) return {.error = "Recording reached its memory limit. Stop sooner or use a quieter host."};
    if (result || !valid) return {.error = std::format("ETW consumer failed ({}). Check real-time trace permissions.", result)};
    events.Executable(exe);
    return TargetResult(events.Finish(frequency.QuadPart, session.lost), target);
  }
}
