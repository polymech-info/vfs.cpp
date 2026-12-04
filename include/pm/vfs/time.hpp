#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>

namespace pm::vfs::time {

/// One instant in Unix nanoseconds, plus the precision the backend actually
/// reported. Raw filesystem-clock ticks never leave the local backend.
struct Timestamp {
    std::int64_t unix_ns = 0;
    std::uint32_t resolution_ns = 0;
    bool known = false;
};

inline bool scale_to_ns(std::int64_t value, std::int64_t unit_ns, Timestamp& out)
{
    out = {};
    if (unit_ns <= 0 || unit_ns > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()))
        return false;
    if (value > 0 && value > std::numeric_limits<std::int64_t>::max() / unit_ns)
        return false;
    if (value < 0 && value < std::numeric_limits<std::int64_t>::min() / unit_ns)
        return false;
    out.unix_ns = value * unit_ns;
    out.resolution_ns = static_cast<std::uint32_t>(unit_ns);
    out.known = true;
    return true;
}

inline Timestamp from_unix_seconds(std::int64_t value)
{
    Timestamp out;
    scale_to_ns(value, 1'000'000'000LL, out);
    return out;
}

inline Timestamp from_unix_millis(std::int64_t value)
{
    Timestamp out;
    scale_to_ns(value, 1'000'000LL, out);
    return out;
}

inline Timestamp from_unix_nanos(std::int64_t value)
{
    Timestamp out;
    out.unix_ns = value;
    out.resolution_ns = 1;
    out.known = true;
    return out;
}

/// FILETIME: 100 ns ticks since 1601-01-01 UTC. Unknown when the value is
/// before the Unix epoch or does not fit in signed nanoseconds.
inline Timestamp from_filetime(std::uint64_t ticks)
{
    constexpr std::uint64_t k_epoch = 116444736000000000ULL;
    Timestamp out;
    if (ticks < k_epoch)
        return out;
    const std::uint64_t since = ticks - k_epoch;
    if (since > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / 100))
        return out;
    out.unix_ns = static_cast<std::int64_t>(since * 100ULL);
    out.resolution_ns = 100;
    out.known = true;
    return out;
}

/// Convert a filesystem timestamp to Unix time. MSVC's file clock exposes
/// `to_utc`, so the conversion goes through `clock_cast`. The Android NDK
/// clock exposes `to_sys` and has no `clock_cast`. Neither path samples
/// `system_clock::now()` against `file_clock::now()`.
inline Timestamp from_file_time(std::filesystem::file_time_type stamp)
{
    Timestamp out;
#if defined(_MSC_VER)
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(stamp);
#else
    using clock = std::filesystem::file_time_type::clock;
    const auto sys = clock::to_sys(stamp);
#endif
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(sys.time_since_epoch());
    if (ns.count() > std::numeric_limits<std::int64_t>::max())
        return out;
    out.unix_ns = static_cast<std::int64_t>(ns.count());
    out.known = true;
    using tick = std::filesystem::file_time_type::duration;
    const auto tick_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(tick{1});
    if (tick_ns.count() > 0 && tick_ns.count() <= static_cast<std::chrono::nanoseconds::rep>(
            std::numeric_limits<std::uint32_t>::max()))
        out.resolution_ns = static_cast<std::uint32_t>(tick_ns.count());
    else
        out.resolution_ns = 1;
    return out;
}

inline std::optional<std::int64_t> to_unix_millis(const Timestamp& stamp)
{
    if (!stamp.known)
        return std::nullopt;
    return stamp.unix_ns / 1'000'000LL;
}

inline std::optional<std::int64_t> to_unix_seconds(const Timestamp& stamp)
{
    if (!stamp.known)
        return std::nullopt;
    return stamp.unix_ns / 1'000'000'000LL;
}

/// Floor both instants to the coarser reported precision and compare those.
/// A zero resolution means the stored nanoseconds are exact. This is not a
/// clock-offset tolerance.
inline std::int64_t quantize_ns(std::int64_t ns, std::uint32_t resolution_ns)
{
    if (resolution_ns <= 1)
        return ns;
    const std::int64_t step = static_cast<std::int64_t>(resolution_ns);
    if (ns >= 0)
        return (ns / step) * step;
    std::int64_t quot = ns / step;
    if (ns % step != 0)
        --quot;
    return quot * step;
}

inline bool timestamps_compatible(const Timestamp& left, const Timestamp& right)
{
    if (!left.known || !right.known)
        return false;
    const std::uint32_t coarse = left.resolution_ns > right.resolution_ns
        ? left.resolution_ns
        : right.resolution_ns;
    if (coarse == 0)
        return left.unix_ns == right.unix_ns;
    return quantize_ns(left.unix_ns, coarse) == quantize_ns(right.unix_ns, coarse);
}

inline bool self_test(std::string& err)
{
    const Timestamp epoch = from_filetime(116444736000000000ULL);
    if (!epoch.known || epoch.unix_ns != 0 || epoch.resolution_ns != 100) {
        err = "FILETIME epoch is not Unix zero";
        return false;
    }
    if (from_filetime(116444736000000000ULL - 1).known) {
        err = "a FILETIME before Unix was accepted";
        return false;
    }
    const Timestamp millis = from_unix_millis(1796395205123LL);
    const Timestamp nanos = from_unix_nanos(1796395205123LL * 1'000'000LL);
    if (!millis.known || !nanos.known || millis.unix_ns != nanos.unix_ns
        || millis.resolution_ns != 1'000'000u) {
        err = "unix milliseconds did not become nanoseconds";
        return false;
    }
    if (from_unix_seconds(std::numeric_limits<std::int64_t>::max()).known) {
        err = "an overflowing unix second was accepted";
        return false;
    }
    const auto back = to_unix_millis(millis);
    if (!back || *back != 1796395205123LL) {
        err = "nanoseconds did not return the same unix milliseconds";
        return false;
    }
    Timestamp fine = from_unix_nanos(5'123'456'789LL);
    Timestamp coarse = from_unix_millis(5LL);
    coarse.unix_ns = 5'123'000'000LL;
    if (!timestamps_compatible(fine, coarse)) {
        err = "a nanosecond and a millisecond of the same instant disagreed";
        return false;
    }
    Timestamp later = from_unix_millis(10'000LL);
    if (timestamps_compatible(coarse, later)) {
        err = "five seconds apart was treated as the same instant";
        return false;
    }
    const auto sys = std::chrono::system_clock::time_point{}
        + std::chrono::seconds(1'700'000'000);
#if defined(_MSC_VER)
    const auto as_file = std::chrono::clock_cast<std::filesystem::file_time_type::clock>(sys);
#else
    using file_clock = std::filesystem::file_time_type::clock;
    const auto as_file = file_clock::from_sys(sys);
#endif
    const Timestamp via_file = from_file_time(as_file);
    if (!via_file.known || !timestamps_compatible(via_file, from_unix_seconds(1'700'000'000LL))) {
        err = "file clock conversion did not match unix seconds";
        return false;
    }
    return true;
}

} // namespace pm::vfs::time
