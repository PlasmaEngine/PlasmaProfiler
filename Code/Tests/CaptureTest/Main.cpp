#include "TestMain.h"

#include <cstring>

// Runs every registered test, or the ones whose name contains argv[1].
int main(int argc, char** argv)
{
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int run = 0;

  for (const pprftest::TestCase& test : pprftest::Registry())
  {
    if (filter && std::strstr(test.name, filter) == nullptr)
      continue;

    const int before = pprftest::FailureCount();
    std::printf("[ RUN  ] %s\n", test.name);
    test.function();
    std::printf("[ %s ] %s\n", pprftest::FailureCount() == before ? " OK " : "FAIL", test.name);
    ++run;
  }

  std::printf("\n%d tests, %d failed checks\n", run, pprftest::FailureCount());
  return pprftest::FailureCount() == 0 && run > 0 ? 0 : 1;
}
