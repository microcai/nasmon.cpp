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
// IO model: append() does a small O_APPEND write on the collector thread
// (blocking is fine there, it never touches the event loop). History
// reads happen on the cobalt event loop and go through
// asio::stream_file, which uses the io_uring backend
// (-DBOOST_ASIO_HAS_IO_URING) — so query() co_awaits its file IO and
// never stalls other HTTP clients.

#pragma once

#include "sample.hpp"

#include <boost/asio.hpp>
#include <boost/cobalt.hpp>

#include <deque>
#include <mutex>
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
    ~store();

    store(const store &) = delete;
    store &operator=(const store &) = delete;

    void append(const Sample &s);  // collector thread, small sync append
    Sample latest();               // newest sample (may be empty)

    // history over the last `seconds`, downsampled to max_points entries;
    // in-memory ring first, older day files co_awaited via io_uring
    cobalt::task<std::vector<Sample>> query(u64 seconds, std::size_t max_points);

    std::string hostname() const { return hostname_; }

private:
    void load_history();                   // ring warm-up from disk (startup)
    void prune_old_files();                // keep_days retention
    int open_day_file(u64 ts);             // fd for the file holding ts
    static u64 day_of(u64 ts) { return ts / 86400; }
    static std::string day_name(u64 day);  // YYYYMMDD.nm

    asio::any_io_executor ex_;
    const std::string dir_;
    const int keep_days_;
    const std::size_t max_ring_;

    std::mutex mu_;
    std::deque<Sample> ring_;
    int fd_ = -1;
    u64 fd_day_ = 0;

    std::string hostname_;
};

}  // namespace nasmon
