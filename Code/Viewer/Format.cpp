#include <Viewer/ViewerApp.h>

#include <cctype>
#include <cstdio>

namespace ppv
{
  std::string FmtMs(double ms)
  {
    char text[48];
    const double a = ms < 0 ? -ms : ms;
    if (a >= 1000.0)
      snprintf(text, sizeof(text), "%.2f s", ms / 1000.0);
    else if (a >= 100.0)
      snprintf(text, sizeof(text), "%.0f ms", ms);
    else if (a >= 10.0)
      snprintf(text, sizeof(text), "%.1f ms", ms);
    else if (a >= 1.0)
      snprintf(text, sizeof(text), "%.2f ms", ms);
    else if (a >= 0.001)
      snprintf(text, sizeof(text), "%.0f \xC2\xB5s", ms * 1000.0);
    else
      snprintf(text, sizeof(text), "0 ms");
    return text;
  }

  std::string FmtMsPlain(double ms)
  {
    char text[48];
    const double a = ms < 0 ? -ms : ms;
    snprintf(text, sizeof(text), a >= 100.0 ? "%.0f" : a >= 10.0 ? "%.1f" : a >= 0.1 ? "%.2f" : "%.3f", ms);
    return text;
  }

  std::string FmtBytes(std::uint64_t bytes)
  {
    char text[48];
    const double b = static_cast<double>(bytes);
    if (b >= 1024.0 * 1024.0 * 1024.0)
      snprintf(text, sizeof(text), "%.2f GB", b / (1024.0 * 1024.0 * 1024.0));
    else if (b >= 1024.0 * 1024.0)
      snprintf(text, sizeof(text), "%.1f MB", b / (1024.0 * 1024.0));
    else if (b >= 1024.0)
      snprintf(text, sizeof(text), "%.1f KB", b / 1024.0);
    else
      snprintf(text, sizeof(text), "%llu B", static_cast<unsigned long long>(bytes));
    return text;
  }

  std::string FmtCount(std::uint64_t n)
  {
    std::string digits = std::to_string(n);
    for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3)
      digits.insert(static_cast<std::size_t>(i), ",");
    return digits;
  }

  std::string FmtPct(double fraction)
  {
    char text[32];
    const double pct = fraction * 100.0;
    snprintf(text, sizeof(text), (pct >= 10.0 || pct <= -10.0 || pct == 0.0) ? "%.0f%%" : "%.1f%%", pct);
    return text;
  }

  std::string FmtSeconds(double seconds)
  {
    char text[48];
    if (seconds >= 60.0)
      snprintf(text, sizeof(text), "%lld min %02lld s", static_cast<long long>(seconds) / 60, static_cast<long long>(seconds) % 60);
    else
      snprintf(text, sizeof(text), "%.1f s", seconds);
    return text;
  }

  bool ContainsNoCase(std::string_view text, std::string_view needle)
  {
    if (needle.empty())
      return true;
    if (needle.size() > text.size())
      return false;
    for (std::size_t i = 0; i + needle.size() <= text.size(); ++i)
    {
      std::size_t k = 0;
      while (k < needle.size() && std::tolower(static_cast<unsigned char>(text[i + k])) == std::tolower(static_cast<unsigned char>(needle[k])))
        ++k;
      if (k == needle.size())
        return true;
    }
    return false;
  }
} // namespace ppv
