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
//   machine.hpp/.cpp systemd-machined machines (containers/VMs) over D-Bus;
//                    proxy generated from dbus/org.freedesktop.machine1.xml
//   dbus.hpp/.cpp    shared system bus + asio/cobalt pump (all proxies use it)
//   store.hpp/.cpp   on-disk ring + in-memory recent history
//   http.hpp/.cpp    static files + API
//   www/             dashboard (plain html/js/css, no external assets)

#include "collect.hpp"
#include "dbus.hpp"
#include "feed.hpp"
#include "http.hpp"
#include "machine.hpp"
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
        "Usage: nasmon [--port 8787] [--unix-socket /run/nasmon.sock]\n"
        "              [--web-dir ./www] [--data-dir /var/cache/nasmon]\n"
        "              [--interval 5] [--proc-every 10] [--temp-every 30]\n"
        "              [--zfs-every 30] [--nfs-every 15] [--smart-every 60]\n"
        "              [--machine-every 15]\n"
        "              [--keep-days 30] [--top-n 8]\n"
        "\n"
        "  --port        TCP listen port (default 8787, or none if --unix-socket\n"
        "                is given without --port)\n"
        "  --unix-socket also listen on this unix domain socket path\n"
        "  --interval    cpu/ram/net/disk sampling period in seconds (1..3600)\n"
        "  --proc-every  process top-N period in seconds\n"
        "  --temp-every  hwmon temperature record period in seconds\n"
        "  --zfs-every   `zpool list` period in seconds\n"
        "  --nfs-every   nfsd stats + client list period in seconds\n"
        "  --smart-every smartctl period in seconds (per-disk temp + health)\n"
        "  --machine-every systemd-machined machine state period in seconds\n"
        "  --keep-days   delete data files older than this many days (0 = keep)\n");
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

    bool port_given = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h")
            return std::nullopt;

        long n = 0;
        int rc = 0;
        if ((rc = num_of(i, "--port", n, 1, 65535)) < 0) return std::nullopt;
        if (rc == 0)
        {
            c.hc.port = static_cast<unsigned short>(n);
            port_given = true;
            continue;
        }
        if ((rc = num_of(i, "--interval", n, 1, 3600)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.interval_sec = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--keep-days", n, 0, 36500)) < 0) return std::nullopt;
        if (rc == 0) { c.keep_days = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--top-n", n, 1, 64)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.top_n = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--proc-every", n, 1, 86400)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.proc_sec = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--temp-every", n, 1, 86400)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.temp_sec = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--zfs-every", n, 1, 86400)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.zfs_sec = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--nfs-every", n, 1, 86400)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.nfs_sec = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--smart-every", n, 1, 86400)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.smart_sec = static_cast<int>(n); continue; }
        if ((rc = num_of(i, "--machine-every", n, 1, 86400)) < 0) return std::nullopt;
        if (rc == 0) { c.cc.machine_sec = static_cast<int>(n); continue; }

        if (auto v = value_of(i, "--web-dir"))
        {
            c.hc.web_dir = *std::move(v);
            continue;
        }
        if (auto v = value_of(i, "--unix-socket"))
        {
            c.hc.unix_socket = *std::move(v);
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

    // unix socket alone replaces the implicit default port; an explicit
    // --port always keeps the TCP listener alongside it
    if (!port_given && !c.hc.unix_socket.empty())
        c.hc.tcp_enabled = false;

    return c;
}

namespace {

cobalt::task<void> sleep_secs(int sec)
{
    asio::steady_timer timer(co_await cobalt::this_coro::executor);
    timer.expires_after(std::chrono::seconds(std::max(sec, 1)));
    co_await timer.async_wait(cobalt::use_op);
}

// One independent sampler: fetch -> push to websocket sinks -> queue for
// the disk writer -> sleep. Slow sources (smartctl/zpool) therefore never
// delay the fast procfs group.
template <typename Fetch>
cobalt::task<void> sampler_loop(int period_sec, store &st, feed &fd,
                                Fetch fetch)
{
    for (;;)
    {
        try
        {
            auto batch = co_await fetch();
            fd.publish(batch);
            st.submit(std::move(batch));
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
        co_await sleep_secs(period_sec);
    }
}

// systemd-machined machines (containers/VMs). The shared bus and its
// connector/pump live in dbus_bus; this loop waits for the connection first.
cobalt::task<void> machine_loop(dbus_bus &bus, int period_sec, store &st,
                                feed &fd)
{
    sdbus::IConnection *conn = nullptr;
    try
    {
        // polled every 10ms until the background connector is ready
        conn = co_await bus.connection();
    }
    catch (const boost::system::system_error &e)
    {
        if (e.code() != asio::error::operation_aborted)
            std::cerr << std::format("nasmon: machine1: {}\n", e.what());
        co_return;
    }

    machine_source src(conn);
    if (!src.available())
        co_return;

    for (;;)
    {
        try
        {
            auto batch = co_await src.collect();
            if (!batch.empty())
            {
                fd.publish(batch);
                st.submit(std::move(batch));
            }
        }
        catch (const boost::system::system_error &e)
        {
            if (e.code() == asio::error::operation_aborted)
                co_return;
            std::cerr << std::format("nasmon: machine collect failed: {}\n",
                                     e.what());
        }
        catch (const std::exception &e)
        {
            std::cerr << std::format("nasmon: machine collect failed: {}\n",
                                     e.what());
        }
        co_await sleep_secs(period_sec);
    }
}

}  // namespace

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

    // keep roughly the last 12h of records in memory; each interval emits
    // one record per entity (cpu, ram, every NIC, every disk), so scale
    // the ring generously by the expected entity count
    const std::size_t ring_capacity =
        std::max<std::size_t>(8192,
            static_cast<std::size_t>(43200 / std::max(c.cc.interval_sec, 1)) * 32);

    const auto ex = co_await nasmon::cobalt::this_coro::executor;
    auto st = std::make_shared<nasmon::store>(ex, c.data_dir, c.keep_days,
                                             ring_capacity);
    auto fd = std::make_shared<nasmon::feed>();
    // shared system bus: the connector thread retries in the background and
    // every sdbus-c++ client waits for it via bus.connection()
    nasmon::dbus_bus bus;
    c.hc.interval_sec = c.cc.interval_sec;

    nasmon::collector col(c.cc);
    auto fast_fetch = [&col]() -> nasmon::cobalt::task<std::vector<nasmon::TypedSample>> {
        co_return col.collect_fast();
    };
    auto proc_fetch = [&col]() -> nasmon::cobalt::task<std::vector<nasmon::TypedSample>> {
        std::vector<nasmon::TypedSample> batch;
        batch.push_back(col.collect_proc());
        co_return batch;
    };
    auto temp_fetch = [&col]() -> nasmon::cobalt::task<std::vector<nasmon::TypedSample>> {
        co_return col.collect_temp();
    };
    auto zfs_fetch = [&col]() -> nasmon::cobalt::task<std::vector<nasmon::TypedSample>> {
        co_return co_await col.collect_zfs();
    };
    auto nfs_fetch = [&col]() -> nasmon::cobalt::task<std::vector<nasmon::TypedSample>> {
        std::vector<nasmon::TypedSample> batch;
        if (auto rec = col.collect_nfs())
            batch.push_back(std::move(*rec));
        co_return batch;
    };
    auto smart_fetch = [&col]() -> nasmon::cobalt::task<std::vector<nasmon::TypedSample>> {
        co_return co_await col.collect_smart();
    };

    // Everything stays owned by co_main: on SIGTERM/SIGINT cobalt cancels
    // co_main, gather forwards the cancellation and joins all children
    // before the shared store/feed are released.
    co_await nasmon::cobalt::gather(
        nasmon::sampler_loop(c.cc.interval_sec, *st, *fd, fast_fetch),
        nasmon::sampler_loop(c.cc.proc_sec, *st, *fd, proc_fetch),
        nasmon::sampler_loop(c.cc.temp_sec, *st, *fd, temp_fetch),
        nasmon::sampler_loop(c.cc.zfs_sec, *st, *fd, zfs_fetch),
        nasmon::sampler_loop(c.cc.nfs_sec, *st, *fd, nfs_fetch),
        nasmon::sampler_loop(c.cc.smart_sec, *st, *fd, smart_fetch),
        nasmon::machine_loop(bus, c.cc.machine_sec, *st, *fd),
        bus.pump(),
        st->run_writer(), nasmon::serve_http(c.hc, st, fd));
    co_return 0;
}
catch (const std::exception &e)
{
    std::cerr << std::format("nasmon: fatal: {}\n", e.what());
    co_return 1;
}
