// nasmon — store.hpp
//
// v2 storage: one append-only file per UTC day (`YYYYMMDD.nm`), holding
// typed records written by a single writer coroutine. Producers call
// submit() (synchronous, non-blocking) and the writer drains the queue
// with asio::stream_file / io_uring. Recent records are also kept in an
// in-memory ring so current/history queries never touch disk.
//
// File format: 16-byte header (magic, version, reserved) followed by
// 16-byte-aligned records — see sample.hpp.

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
#include <vector>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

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

    // synchronous: publish to the ring + queue for the writer
    void submit(std::vector<TypedSample> batch);

    // drains the write queue; owned by co_main and joined on shutdown
    cobalt::task<void> run_writer();

    // newest record of every type (may be empty before the first sample)
    std::vector<TypedSample> latest();

    // history over the last `seconds`, downsampled per type to max_points;
    // in-memory ring first, older day files co_awaited via io_uring
    cobalt::task<std::vector<TypedSample>> query(u64 seconds,
                                                 std::size_t max_points);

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
    std::deque<TypedSample> ring_;
    std::deque<TypedSample> write_q_;
    asio::steady_timer wake_;
    std::optional<asio::stream_file> file_;
    u64 fd_day_ = 0;

    std::string hostname_;
};

}  // namespace nasmon
