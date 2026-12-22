#include <Viewer/LiveClient.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")

namespace ppv
{
  namespace
  {
    constexpr std::uintptr_t kNoSocket = ~std::uintptr_t(0);
    constexpr int kConnectTimeoutSeconds = 3;

    struct WinsockScope
    {
      WinsockScope()
      {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
      }
      ~WinsockScope() { WSACleanup(); }
    };
  } // namespace

  LiveClient::LiveClient(std::string host, std::uint16_t port, std::function<void()> wake)
    : m_host(std::move(host))
    , m_port(port)
    , m_wake(std::move(wake))
  {
    m_thread = std::thread([this] { Run(); });
  }

  LiveClient::~LiveClient()
  {
    m_quit = true;
    const std::uintptr_t s = m_socket.exchange(kNoSocket);
    if (s != kNoSocket)
      closesocket(static_cast<SOCKET>(s));
    if (m_thread.joinable())
      m_thread.join();
  }

  std::string LiveClient::GetError()
  {
    std::lock_guard lock(m_mutex);
    return m_error;
  }

  void LiveClient::SetError(const char* what)
  {
    std::lock_guard lock(m_mutex);
    m_error = what;
  }

  bool LiveClient::Take(std::vector<std::uint8_t>& out)
  {
    std::lock_guard lock(m_mutex);
    if (m_received.empty())
      return false;
    out.insert(out.end(), m_received.begin(), m_received.end());
    m_received.clear();
    return true;
  }

  bool LiveClient::Send(const std::uint8_t* data, std::size_t size)
  {
    const std::uintptr_t s = m_socket.load();
    if (s == kNoSocket || m_state.load() != State::Connected)
      return false;

    std::size_t sent = 0;
    while (sent < size)
    {
      const int n = send(static_cast<SOCKET>(s), reinterpret_cast<const char*>(data) + sent, static_cast<int>(size - sent), 0);
      if (n <= 0)
        return false;
      sent += static_cast<std::size_t>(n);
    }
    return true;
  }

  void LiveClient::Run()
  {
    WinsockScope winsock;

    addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* addresses = nullptr;
    const std::string port = std::to_string(m_port);
    if (getaddrinfo(m_host.c_str(), port.c_str(), &hints, &addresses) != 0 || addresses == nullptr)
    {
      SetError("The address could not be resolved.");
      m_state = State::Failed;
      m_wake();
      return;
    }

    // The SDK listens on IPv4, and "localhost" usually resolves to ::1 first, so IPv4 addresses are tried before the rest.
    std::vector<const addrinfo*> order;
    for (const addrinfo* a = addresses; a != nullptr; a = a->ai_next)
    {
      if (a->ai_family == AF_INET)
        order.push_back(a);
    }
    for (const addrinfo* a = addresses; a != nullptr; a = a->ai_next)
    {
      if (a->ai_family != AF_INET)
        order.push_back(a);
    }

    SOCKET sock = INVALID_SOCKET;
    for (const addrinfo* a : order)
    {
      if (sock != INVALID_SOCKET || m_quit)
        break;
      SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (s == INVALID_SOCKET)
        continue;

      // connect without blocking, so a host that does not answer gives up after the timeout
      u_long nonBlocking = 1;
      ioctlsocket(s, FIONBIO, &nonBlocking);
      connect(s, a->ai_addr, static_cast<int>(a->ai_addrlen));

      fd_set writable;
      FD_ZERO(&writable);
      FD_SET(s, &writable);
      fd_set failed;
      FD_ZERO(&failed);
      FD_SET(s, &failed);
      timeval timeout = {kConnectTimeoutSeconds, 0};
      bool connected = select(0, nullptr, &writable, &failed, &timeout) > 0 && FD_ISSET(s, &writable) && !FD_ISSET(s, &failed);
      if (connected)
      {
        // writable alone is not proof: the socket's own error is what says whether the connect went through
        int error = 0;
        int errorSize = sizeof(error);
        connected = getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &errorSize) == 0 && error == 0;
      }

      if (connected)
      {
        nonBlocking = 0;
        ioctlsocket(s, FIONBIO, &nonBlocking);
        const int on = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
        sock = s;
      }
      else
        closesocket(s);
    }
    freeaddrinfo(addresses);

    if (sock == INVALID_SOCKET)
    {
      SetError("Nothing is listening at that address. Start the application first, then connect.");
      m_state = State::Failed;
      m_wake();
      return;
    }

    m_socket = static_cast<std::uintptr_t>(sock);
    m_state = State::Connected;
    m_wake();

    std::vector<char> buffer(256 * 1024);
    bool overflow = false;
    while (!m_quit)
    {
      const int n = recv(sock, buffer.data(), static_cast<int>(buffer.size()), 0);
      if (n <= 0)
        break;
      {
        std::lock_guard lock(m_mutex);
        if (m_received.size() + n > 32u * 1024 * 1024)
        {
          overflow = true;
          break;
        }
        m_received.insert(m_received.end(), buffer.begin(), buffer.begin() + n);
      }
      m_wake();
    }

    if (!m_quit)
    {
      SetError(overflow ? "Live receive buffer exceeded 32 MiB." : "The application closed the connection.");
      m_state = State::Closed;
      const std::uintptr_t s = m_socket.exchange(kNoSocket);
      if (s != kNoSocket)
        closesocket(static_cast<SOCKET>(s));
      m_wake();
    }
  }
} // namespace ppv
