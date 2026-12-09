// nasmon — main.cpp
//
// A tiny replacement for the netdata agent: collects system metrics from
// procfs/sysfs (plus zpool/smartctl, exec'd directly without a shell),
// appends them to self-made per-day binary ring files, and serves a
// zero-dependency dashboard + JSON API over a Beast HTTP server.
//
// Everything runs on one single-threaded cobalt event loop — co_main has
// no use for extra threads: the collector is just another task woken by a
// steady_timer, sharing the loop with the HTTP server.
//
// Layout:
//   sample.hpp/.cpp  data model + binary payload codec + JSON
//   collect.hpp/.cpp metric collection (blocking bits: procfs scraping,
//                    fork/exec of zpool/smartctl — brief stalls of the
//                    loop are accepted on a home NAS)
//   store.hpp/.cpp   on-disk ring + in-memory recent history
//   http.hpp/.cpp    static files + API
//   www/             dashboard (plain html/js/css, no external assets)

#include "collect.hpp"
#include "feed.hpp"
#include "http.hpp"
#include "store.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <boost/asio/steady_timer.hpp>
#include <boost/system/system_error.hpp>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

struct nasmon_config
{
    collector_config cc;
    http_config hc;
    std::string data_dir = "/var/cache/nasmon";
    int keep_days = 30;
};

void print_usage(std::ostream &os)
{
    os << std::format(
        "Usage: nasmon [--port 8787] [--web-dir ./www] [--data-dir /var/cache/nasmon]\n"
        "              [--interval 5] [--keep-days 30] [--top-n 8]\n"
        "              [--zfs-every 6] [--smart-every 12]\n"
        "\n"
        "  --interval    sampling period in seconds (1..3600)\n"
        "  --keep-days   delete data files older than this many days (0 = keep)\n"
        "  --zfs-every   run `zpool list` every N samples (cached in between)\n"
        "  --smart-every run smartctl fallback every N samples (cached in between)\n");
}

bool parse_long(std::string_view s, long &out)
{
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && p == s.data() + s.size();
}

std::optional<nasmon_config> parse_options(int argc, char *argv[])
{
    nasmon_config c;

    // returns the flag's value when it matches (--flag value or --flag=value)
    const auto value_of = [&](int &i, std::string_view flag) -> std::optional<std::string> {
        const std::string_view arg = argv[i];
        if (arg == flag)
        {
            if (i + 1 >= argc)
                return std::nullopt;
            return std::string(argv[++i]);
        }
        const std::string prefix = std::format("{}=", flag);
        if (arg.starts_with(prefix))
            return std::string(arg.substr(prefix.size()));
        return std::nullopt;
    };

    // 1 = not present, 0 = ok, -1 = error
    const auto num_of = [&](int &i, std::string_view flag, long &dst,
                            long lo, long hi) -> int {
        auto v = value_of(i, flag);
        if (!v.has_value())
            return 1;
        long n = 0;
        if (!parse_long(v.value(), n) || n < lo || n > hi)
        {
            std::cerr << std::format("nasmon: invalid value for {}: '{}' "
                                     "(expected {}..{})\n",
                                     flag, v.value(), lo, hi);
            return -1;
        }
        dst = n;
        return 0;
    };

    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h")
            return std::nullopt;

        long n = 0;
        int rc = 0;
        if ((rc = num_of(i, "--port", n, 1, 65535)) < 0) return std::nullopt;
        if (rc == 0) { c.hc.port = static_cast<unsigned short>(n); continue; }
        if ((rc = num_of(i, "--interval", n, 1, 3600)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.interval_sec = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--keep-days", n, 0, 36500)) < 0) return std::nullopt;
        if (rc == 0) { c.keep_days = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--top-n", n, 1, 64)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.top_n = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--zfs-every", n, 1, 100000)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.zfs_every = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--smart-every", n, 1, 100000)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.smart_every = static_cast<int>(n); continue; }

        if (auto v = value_of(i, "--web-dir"))
        {
            c.hc.web_dir = *std::move(v);
            continue;
        }
        if (auto v = value_of(i, "--data-dir"))
        {
            c.data_dir = *std::move(v);
            continue;
        }

        std::cerr << std::format("nasmon: unknown or incomplete argument: {}\n", arg);
        return std::nullopt;
    }
    return c;
}

// sampling loop on the shared event loop: collect, publish to websocket
// subscribers, append to storage, then sleep
cobalt::task<void> collector_loop(collector_config cc, store &st, feed &fd)
{
    collector col(cc);
    for (;;)
    {
        try
        {
            Sample s = co_await col.collect();
            fd.publish(s);
            co_await st.append(s);
        }
        catch (const boost::system::system_error &e)
        {
            if (e.code() == asio::error::operation_aborted)
                co_return;  // SIGTERM/SIGINT: cancellation, stop quietly
            std::cerr << std::format("nasmon: collect failed: {}\n", e.what());
        }
        catch (const std::exception &e)
        {
            std::cerr << std::format("nasmon: collect failed: {}\n", e.what());
        }
        asio::steady_timer timer(co_await cobalt::this_coro::executor);
        timer.expires_after(std::chrono::seconds(std::max(cc.interval_sec, 1)));
        co_await timer.async_wait(cobalt::use_op);
    }
}

}  // namespace nasmon

boost::cobalt::main co_main(int argc, char *argv[])
try
{
    auto cfg = nasmon::parse_options(argc, argv);
    if (!cfg.has_value())
    {
        nasmon::print_usage(std::cerr);
        co_return argc > 1 ? 1 : 0;
    }
    nasmon::nasmon_config &c = *cfg;

    // keep roughly the last 12h in memory for instant API answers
    const std::size_t ring_capacity =
        std::max<std::size_t>(600, static_cast<std::size_t>(43200 / c.cc.interval_sec));

    const auto ex = co_await nasmon::cobalt::this_coro::executor;
    auto st = std::make_shared<nasmon::store>(ex, c.data_dir, c.keep_days,
                                             ring_capacity);
    auto fd = std::make_shared<nasmon::feed>();
    c.hc.interval_sec = c.cc.interval_sec;

    // Both tasks stay owned by co_main: on SIGTERM/SIGINT cobalt cancels
    // co_main, gather forwards the cancellation and joins both children
    // before the shared store/feed are released. Detaching the collector
    // would leave it running after store is destroyed (use-after-free).
    co_await nasmon::cobalt::gather(nasmon::collector_loop(c.cc, *st, *fd),
                                    nasmon::serve_http(c.hc, st, fd));
    co_return 0;
}
catch (const std::exception &e)
{
    std::cerr << std::format("nasmon: fatal: {}\n", e.what());
    co_return 1;
}
