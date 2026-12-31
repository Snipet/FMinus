// tests/loader/OnLoad.cpp: a library that calls the test's function, whose address is in the environment, as it loads:
// where dlopen holds the dynamic loader's lock (tests/library/DeepProgramTest.cpp).
#include <cstdint>
#include <cstdlib>

namespace
{
    struct OnLoad
    {
        OnLoad()
        {
            if (const char* const address = std::getenv("FMINUS_TEST_ON_LOAD"))
                reinterpret_cast<void (*)()>(static_cast<std::uintptr_t>(std::strtoull(address, nullptr, 10)))();
        }
    };

    const OnLoad onLoad;
} // namespace
