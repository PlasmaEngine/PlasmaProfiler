#pragma once

// Minimal test registry: TEST(Name) { CHECK(...); } and a main that runs them all.

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace pprftest
{
  struct TestCase
  {
    const char* name;
    void (*function)();
  };

  inline std::vector<TestCase>& Registry()
  {
    static std::vector<TestCase> tests;
    return tests;
  }

  inline int& FailureCount()
  {
    static int failures = 0;
    return failures;
  }

  struct Registrar
  {
    Registrar(const char* name, void (*function)()) { Registry().push_back({name, function}); }
  };

  inline void Fail(const char* file, int line, const std::string& what)
  {
    ++FailureCount();
    std::printf("  FAILED %s(%d): %s\n", file, line, what.c_str());
  }
} // namespace pprftest

#define TEST(Name)                                                           \
  static void Name();                                                        \
  static ::pprftest::Registrar Name##_registrar(#Name, &Name);               \
  static void Name()

#define CHECK(Condition)                                                     \
  do                                                                         \
  {                                                                          \
    if (!(Condition))                                                        \
      ::pprftest::Fail(__FILE__, __LINE__, #Condition);                      \
  } while (0)

#define CHECK_EQ(A, B)                                                       \
  do                                                                         \
  {                                                                          \
    if (!((A) == (B)))                                                       \
      ::pprftest::Fail(__FILE__, __LINE__, #A " == " #B);                    \
  } while (0)

#define CHECK_NEAR(A, B, Epsilon)                                            \
  do                                                                         \
  {                                                                          \
    const double pprf_a_ = (A), pprf_b_ = (B);                               \
    if (!(pprf_a_ - pprf_b_ <= (Epsilon) && pprf_b_ - pprf_a_ <= (Epsilon))) \
      ::pprftest::Fail(__FILE__, __LINE__, #A " ~= " #B " (" + std::to_string(pprf_a_) + " vs " + std::to_string(pprf_b_) + ")"); \
  } while (0)
