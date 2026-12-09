// nasmon — store.hpp
//
// Self-made on-disk ring: one file per UTC-day (`YYYYMMDD.nm`) inside the
// data dir, samples appended as length-prefixed binary payloads. Files
// older than keep_days are deleted. The most recent samples are also kept
// in an in-memory ring so "current + recent" queries never touch disk.
//
// File format: u32 magic ('NMON'), u32 format version, then records:
//   u32 payload_len | payload (see sample.hpp layout)
//
// IO model: both append() and query() run on the cobalt event loop and
// use asio::stream_file backed by io_uring
// (-DBOOST_ASIO_HAS_IO_URING), so file IO is co_awaited instead of
// blocking HTTP clients or the collector timer.

#pragma once

#include "sample.hpp"

#include <boost/asio.hpp>
#include <boost/asio/stream_file.hpp>
#include <boost/cobalt.hpp>

#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

class store
{
public:
    // opens (or creates) today's file and loads recent history from disk
    // into the in-memory ring so the dashboard has history right after a
    // restart; keeps max_ring samples in memory
    store(asio::any_io_executor ex, std::string data_dir, int keep_days,
          std::size_t max_ring);

    store(const store &) = delete;
    store &operator=(const store &) = delete;

    cobalt::task<void> append(const Sample &s);  // co_awaited async append
    Sample latest();                             // newest sample (may be empty)

    // history over the last `seconds`, downsampled to max_points entries;
    // in-memory ring first, older day files co_awaited via io_uring
    cobalt::task<std::vector<Sample>> query(u64 seconds, std::size_t max_points);

    std::string hostname() const { return hostname_; }

private:
    void load_history();                   // ring warm-up from disk (startup)
    void prune_old_files();                // keep_days retention
    cobalt::task<bool> open_day_file(u64 ts);  // open the file holding ts
    static u64 day_of(u64 ts) { return ts / 86400; }
    static std::string day_name(u64 day);  // YYYYMMDD.nm

    asio::any_io_executor ex_;
    const std::string dir_;
    const int keep_days_;
    const std::size_t max_ring_;

    std::mutex mu_;
    std::deque<Sample> ring_;
    std::optional<asio::stream_file> file_;
    u64 fd_day_ = 0;

    std::string hostname_;
};

}  // namespace nasmon
