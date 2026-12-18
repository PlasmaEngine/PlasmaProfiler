// Keep shell messages out of PlasmaUI. A drop only queues a path. The next UI
// frame uses the same opener as Ctrl+O, outside any nested window message loop.
#include <Viewer/ViewerApp.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>

namespace ppv
{
  namespace
  {
    LRESULT CALLBACK DropProc(HWND window, UINT message, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data)
    {
      if (message == WM_DROPFILES)
      {
        const auto drop = reinterpret_cast<HDROP>(w);
        std::wstring path;
        if (DragQueryFileW(drop, 0xffffffff, nullptr, 0) == 1)
        {
          const UINT length = DragQueryFileW(drop, 0, nullptr, 0);
          path.resize(length + 1);
          path.resize(DragQueryFileW(drop, 0, path.data(), length + 1));
        }
        DragFinish(drop);
        reinterpret_cast<ViewerApp*>(data)->QueueDrop(std::move(path));
        return 0;
      }
      if (message == WM_NCDESTROY)
        RemoveWindowSubclass(window, DropProc, id);
      return DefSubclassProc(window, message, w, l);
    }
  }

  // Exercise the native shell payload and subclass on a private, invisible test
  // window. No input injection or interaction with other desktop windows.
  bool ViewerApp::TestDrop(const std::filesystem::path& path)
  {
    const auto bytes = (path.native().size() + 2) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GHND, sizeof(DROPFILES) + bytes);
    if (!memory)
      return false;
    auto* files = static_cast<DROPFILES*>(GlobalLock(memory));
    if (!files)
    {
      GlobalFree(memory);
      return false;
    }
    files->pFiles = sizeof(DROPFILES);
    files->fWide = TRUE;
    memcpy(files + 1, path.c_str(), bytes - 2 * sizeof(wchar_t));
    GlobalUnlock(memory);
    HWND window = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
    const bool ready = window && SetWindowSubclass(window, DropProc, 1, reinterpret_cast<DWORD_PTR>(this));
    if (ready)
      SendMessageW(window, WM_DROPFILES, reinterpret_cast<WPARAM>(memory), 0);
    else
      GlobalFree(memory);
    if (window)
      DestroyWindow(window);
    return ready && m_Drop == path;
  }

  void ViewerApp::EnableDrops(bool enable)
  {
    auto window = static_cast<HWND>(m_App.GetWindow().GetNativeHandle());
    if (!window)
      return;
    if (enable)
    {
      if (SetWindowSubclass(window, DropProc, 1, reinterpret_cast<DWORD_PTR>(this)))
        DragAcceptFiles(window, TRUE);
      else
        Toast("File drop unavailable. Use Ctrl+O to open a capture.", plUiToastKind::Warning);
    }
    else
    {
      DragAcceptFiles(window, FALSE);
      RemoveWindowSubclass(window, DropProc, 1);
    }
  }

  void ViewerApp::QueueDrop(std::filesystem::path path)
  {
    m_Drop = std::move(path);
    m_App.RequestRedraw();
  }

  void ViewerApp::ProcessDrop()
  {
    if (!m_Drop || m_MessageBox.m_bOpen || m_BudgetDialog.m_bOpen || m_BookmarkDialog.m_bOpen || m_ConnectDialog.m_bOpen)
      return;
    const auto path = std::move(*m_Drop);
    m_Drop.reset();
    if (RecordingCpu())
    {
      m_MessageBox.Open("CPU recording active", "Stop or cancel CPU sampling before opening a capture.");
      return;
    }
    if (path.empty() || _wcsicmp(path.extension().c_str(), L".plprof") != 0)
    {
      m_MessageBox.Open("Drop one capture at a time", "Choose a single .plprof file. You can also open a capture with Ctrl+O.");
      return;
    }
    if (m_Session && m_Session->IsLive())
    {
      m_MessageBox.Open("Live session still open", "Save any frames you want to keep, then close the live session and drop the capture again.");
      return;
    }
    const auto utf8 = path.u8string();
    OpenFile(std::string(utf8.begin(), utf8.end()), false);
  }
} // namespace ppv
