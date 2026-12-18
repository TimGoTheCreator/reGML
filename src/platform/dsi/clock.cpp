// High-resolution std::chrono clocks for DSi builds.
//
// libnds' clock_gettime() is only a stub that fails with EINVAL, so libstdc++'s
// steady_clock::now() (which calls it) does not advance. That breaks GameMaker's
// get_timer()/delta_current_time and the frame profiler. These definitions replace
// libstdc++'s (they live alone in chrono.o, so that object is never pulled in).
#if REGML_DSI
#include <chrono>
#include <cstdint>
#include <ctime>
#include <nds.h>

namespace {

constexpr std::uint64_t kBusClockHz = 33513982u; // ARM9 timer clock (BUS_CLOCK)
constexpr std::uint64_t kTicksDivider = 1024u;   // TIMER_DIV_1024: ~30.5 us per tick

bool g_timer_started = false;
std::uint32_t g_last_ticks = 0;
std::uint64_t g_wrap_ticks = 0;

std::uint64_t elapsed_ticks() noexcept {
    if (!g_timer_started) {
        // Timers 2 and 3 cascaded: a 32-bit counter of 1/32728 s ticks (wraps after ~36 hours).
        TIMER_CR(2) = 0;
        TIMER_CR(3) = 0;
        TIMER_DATA(2) = 0;
        TIMER_DATA(3) = 0;
        TIMER_CR(3) = TIMER_ENABLE | TIMER_CASCADE;
        TIMER_CR(2) = TIMER_ENABLE | TIMER_DIV_1024;
        g_timer_started = true;
    }
    std::uint32_t hi = TIMER_DATA(3);
    std::uint32_t lo = TIMER_DATA(2);
    const std::uint32_t hi2 = TIMER_DATA(3);
    if (hi != hi2) {
        hi = hi2;
        lo = TIMER_DATA(2);
    }
    const std::uint32_t ticks = (hi << 16) | lo;
    if (ticks < g_last_ticks) {
        g_wrap_ticks += std::uint64_t{1} << 32;
    }
    g_last_ticks = ticks;
    return g_wrap_ticks + ticks;
}

std::int64_t elapsed_ns() noexcept {
    const std::uint64_t scaled = elapsed_ticks() * kTicksDivider;
    const std::uint64_t seconds = scaled / kBusClockHz;
    const std::uint64_t remainder = scaled % kBusClockHz;
    return static_cast<std::int64_t>(seconds * 1000000000u + remainder * 1000000000u / kBusClockHz);
}

} // namespace

namespace regml {
// Ticks of 1024 bus cycles (~30.5 us) since the first call; the sound code counts samples with it.
std::uint64_t dsi_timer_ticks() noexcept {
    return elapsed_ticks();
}
} // namespace regml

namespace std::chrono {
inline namespace _V2 {

steady_clock::time_point steady_clock::now() noexcept {
    return time_point(duration(elapsed_ns()));
}

system_clock::time_point system_clock::now() noexcept {
    static bool based = false;
    static std::int64_t base_unix_ns = 0;
    static std::int64_t base_steady_ns = 0;
    const std::int64_t steady = elapsed_ns();
    if (!based) {
        base_unix_ns = static_cast<std::int64_t>(std::time(nullptr)) * 1000000000;
        base_steady_ns = steady;
        based = true;
    }
    return time_point(duration_cast<system_clock::duration>(nanoseconds(base_unix_ns + (steady - base_steady_ns))));
}

} // namespace _V2
} // namespace std::chrono
#endif
