#pragma once
// TCP connection to an instrumented application (Spec/PPRF.md, "Live transport"). A background thread connects and
// receives; the UI thread takes the received bytes and sends control packets.
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ppv
{
  class LiveClient
  {
  public:
    enum class State
    {
      Connecting,
      Connected,
      Failed,
      Closed,
    };

    LiveClient(std::string host, std::uint16_t port, std::function<void()> wake);
    ~LiveClient();

    State GetState() const { return m_state.load(); }
    /// Why the connection failed or closed. Read it on the UI thread once the state is Failed or Closed.
    std::string GetError();
    /// Appends the bytes received since the last call to 'out'. Returns whether there were any.
    bool Take(std::vector<std::uint8_t>& out);
    bool Send(const std::uint8_t* data, std::size_t size);

  private:
    void Run();
    void SetError(const char* what);

    std::string m_host;
    std::uint16_t m_port = 0;
    std::function<void()> m_wake;
    std::atomic<State> m_state{State::Connecting};
    std::atomic<bool> m_quit{false};
    std::atomic<std::uintptr_t> m_socket{~std::uintptr_t(0)};
    std::mutex m_mutex;
    std::vector<std::uint8_t> m_received;
    std::string m_error;
    std::thread m_thread;
  };
} // namespace ppv
