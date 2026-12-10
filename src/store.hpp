// nasmon — store.hpp
//
// v3 storage: one append-only file per UTC day (`YYYYMMDD.nm`), holding
// per-entity records written by a single writer coroutine. Producers call
// submit() (synchronous, non-blocking) and the writer drains the queue
// with asio::stream_file / io_uring. Recent records are also kept in an
// in-memory ring so current/history queries never touch disk.
//
// Every record belongs to a series identified by (type, entity, source);
// the store keeps a registry of seen series (with the display name each
// record carried) so the dashboard can enumerate charts from /api/meta.
// History queries downsample PER SERIES and deduplicate duplicate
// temperature sources (hwmon wins over smart for the same disk).
//
// File format: 16-byte header (magic, version=3, reserved) followed by
// 16-byte-aligned records — see sample.hpp. Files of a foreign version are
// disposable monitoring data: they are truncated on the next write and
// ignored on load.

#pragma once

#include "sample.hpp"

#include <boost/asio.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/stream_file.hpp>
#include <boost/cobalt.hpp>

#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

// one known series, as advertised by /api/meta
struct SeriesInfo
{
    SampleType kind = SampleType::cpu;
    std::string entity;
    Source source = Source::procfs;
    std::string display;
    std::string key;  // "io:sda:procfs", "cpu", ...
};

class store
{
public:
    // opens (or creates) today's file and loads recent history from disk
    // into the in-memory ring so the dashboard has history right after a
    // restart; keeps max_ring records in memory
    store(asio::any_io_executor ex, std::string data_dir, int keep_days,
          std::size_t max_ring);

    store(const store &) = delete;
    store &operator=(const store &) = delete;

    // synchronous: publish to the ring + registry + write queue
    void submit(std::vector<TypedSample> batch);

    // drains the write queue; owned by co_main and joined on shutdown
    cobalt::task<void> run_writer();

    // newest record of every series (deduplicated: a disk whose
    // temperature also arrives via hwmon drops its smart_temp records)
    std::vector<TypedSample> latest();

    // every series seen so far, in the same deduplicated view
    std::vector<SeriesInfo> series_list();

    // history over the last `seconds`, downsampled per series to roughly
    // max_points total; in-memory ring first, older day files co_awaited
    // via io_uring; the result keeps records in ts order
    cobalt::task<std::vector<TypedSample>> query(u64 seconds,
                                                 std::size_t max_points);

    std::string hostname() const { return hostname_; }

private:
    void load_history();                   // ring warm-up from disk (startup)
    void prune_old_files();                // keep_days retention
    cobalt::task<bool> open_day_file(u64 ts);  // open the file holding ts
    static u64 day_of(u64 ts) { return ts / 86400; }
    static std::string day_name(u64 day);  // YYYYMMDD.nm

    // entities whose temperature comes from hwmon; smart_temp records of
    // those entities are dropped at query time
    std::unordered_set<std::string> hwmon_temp_entities() const;  // mu_ held
    static bool is_dup_dropped(const TypedSample &s,
                               const std::unordered_set<std::string> &hwmon);

    asio::any_io_executor ex_;
    const std::string dir_;
    const int keep_days_;
    const std::size_t max_ring_;

    std::mutex mu_;
    std::deque<TypedSample> ring_;
    std::deque<TypedSample> write_q_;
    std::unordered_map<std::string, SeriesInfo> series_;
    asio::steady_timer wake_;
    std::optional<asio::stream_file> file_;
    u64 fd_day_ = 0;

    std::string hostname_;
};

}  // namespace nasmon
