// nasmon — store.cpp : per-day typed-record files + in-memory ring
#include "store.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/system_error.hpp>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

namespace {

std::string read_hostname()
{
    char buf[256] = {};
    if (::gethostname(buf, sizeof(buf) - 1) != 0)
        return "unknown";
    return buf;
}

bool read_exact(int fd, std::string &out, std::size_t n)
{
    out.clear();
    out.reserve(n);
    char buf[8192];
    while (out.size() < n)
    {
        const ssize_t r = ::read(fd, buf, std::min(sizeof(buf), n - out.size()));
        if (r <= 0)
            return false;
        out.append(buf, static_cast<std::size_t>(r));
    }
    return true;
}

bool read_whole(int fd, std::string &out)
{
    out.clear();
    char buf[65536];
    for (;;)
    {
        const ssize_t r = ::read(fd, buf, sizeof(buf));
        if (r < 0)
            return false;
        if (r == 0)
            return true;
        out.append(buf, static_cast<std::size_t>(r));
    }
}

// scan records out of a file body (header already stripped)
void parse_records(std::string_view body, u64 from, u64 to,
                   std::vector<TypedSample> &out)
{
    std::size_t pos = 0;
    while (pos + record_header_size <= body.size())
    {
        const std::size_t before = pos;
        std::optional<TypedSample> rec;
        if (!decode_record(body, pos, rec) || pos <= before)
            break;  // corrupt tail: stop reading this file
        if (rec && rec->ts >= from && rec->ts < to)
            out.push_back(std::move(*rec));
    }
}

// co_await the full content of one day file — asio::stream_file rides the
// io_uring backend, so history reads never block the event loop
cobalt::task<std::string> read_file_async(const asio::any_io_executor &ex,
                                          const std::string &path)
{
    std::string out;
    boost::system::error_code ec;
    asio::stream_file f(ex);
    f.open(path, asio::file_base::read_only, ec);
    if (ec)
        co_return out;
    char buf[64 * 1024];
    for (;;)
    {
        auto [r_ec, n] = co_await f.async_read_some(
            asio::buffer(buf), asio::as_tuple(cobalt::use_op));
        if (r_ec || n == 0)
            break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    co_return out;
}

std::string file_header_bytes()
{
    std::string head;
    const u32 m = file_magic, v = format_version;
    const u64 reserved = 0;
    head.append(reinterpret_cast<const char *>(&m), sizeof(m));
    head.append(reinterpret_cast<const char *>(&v), sizeof(v));
    head.append(reinterpret_cast<const char *>(&reserved), sizeof(reserved));
    return head;
}

bool header_ok(std::string_view head)
{
    if (head.size() < file_header_size)
        return false;
    u32 magic = 0, version = 0;
    std::memcpy(&magic, head.data(), 4);
    std::memcpy(&version, head.data() + 4, 4);
    return magic == file_magic && version == format_version;
}

}  // namespace

store::store(asio::any_io_executor ex, std::string data_dir, int keep_days,
             std::size_t max_ring)
    : ex_(std::move(ex)), dir_(std::move(data_dir)), keep_days_(keep_days),
      max_ring_(max_ring), wake_(ex_), hostname_(read_hostname())
{
    std::filesystem::create_directories(dir_);
    prune_old_files();
    load_history();
}

std::string store::day_name(u64 day)
{
    const std::time_t t = static_cast<std::time_t>(day * 86400);
    std::tm tm{};
    gmtime_r(&t, &tm);
    return std::format("{:04}{:02}{:02}.nm", tm.tm_year + 1900, tm.tm_mon + 1,
                       tm.tm_mday);
}

cobalt::task<bool> store::open_day_file(u64 ts)
{
    const u64 day = day_of(ts);
    if (file_ && fd_day_ == day)
        co_return true;

    // day rollover: close the previous file first, then enforce retention
    const bool had_file = file_.has_value();
    file_.reset();
    fd_day_ = 0;
    if (had_file)
        prune_old_files();

    const std::string path = dir_ + "/" + day_name(day);

    bool need_header = true;
    bool existing = false;
    {
        asio::stream_file probe(ex_);
        boost::system::error_code oec;
        probe.open(path, asio::file_base::read_only, oec);
        if (!oec)
        {
            existing = true;
            char head[file_header_size];
            auto [ec, n] = co_await probe.async_read_some(
                asio::buffer(head), asio::as_tuple(cobalt::use_op));
            if (!ec && n == file_header_size && header_ok(std::string_view(head, n)))
                need_header = false;
        }
    }

    // An existing file with a foreign/corrupt header is disposable
    // monitoring data: truncate it instead of appending a second header
    // in the middle of the stream.
    asio::file_base::flags flags =
        asio::file_base::write_only | asio::file_base::create;
    flags = flags | (existing && need_header ? asio::file_base::truncate
                                            : asio::file_base::append);

    asio::stream_file f(ex_);
    boost::system::error_code oec;
    f.open(path, flags, oec);
    if (oec)
    {
        std::cerr << std::format("nasmon: cannot open {}: {}\n", path,
                                 oec.message());
        co_return false;
    }
    ::fchmod(f.native_handle(), 0644);

    if (need_header)
    {
        const std::string head = file_header_bytes();
        auto [ec, n] = co_await asio::async_write(
            f, asio::buffer(head), asio::as_tuple(cobalt::use_op));
        if (ec || n != head.size())
        {
            std::cerr << std::format("nasmon: short header write on {}\n", path);
            co_return false;
        }
    }

    file_ = std::move(f);
    fd_day_ = day;
    co_return true;
}

void store::submit(std::vector<TypedSample> batch)
{
    if (batch.empty())
        return;

    {
        std::lock_guard lk(mu_);
        for (auto &rec : batch)
        {
            ring_.push_back(rec);
            write_q_.push_back(std::move(rec));
        }
        while (ring_.size() > max_ring_)
            ring_.pop_front();
        while (write_q_.size() > max_ring_)
            write_q_.pop_front();
    }

    wake_.cancel();
}

cobalt::task<void> store::run_writer()
{
    try
    {
        for (;;)
        {
            std::optional<TypedSample> rec;
            {
                std::lock_guard lk(mu_);
                if (!write_q_.empty())
                {
                    rec = std::move(write_q_.front());
                    write_q_.pop_front();
                }
            }

            if (rec)
            {
                if (!(co_await open_day_file(rec->ts)))
                    continue;

                std::string buf = encode_record(*rec);
                auto [ec, n] = co_await asio::async_write(
                    *file_, asio::buffer(buf), asio::as_tuple(cobalt::use_op));
                if (ec == asio::error::operation_aborted)
                    co_return;
                if (ec)
                    std::cerr << std::format("nasmon: write failed: {}\n",
                                             ec.message());
                else if (n != buf.size())
                    std::cerr << std::format("nasmon: short write: {} of {}\n",
                                             n, buf.size());
                continue;
            }

            wake_.expires_at(std::chrono::steady_clock::time_point::max());
            (void)co_await wake_.async_wait(asio::as_tuple(cobalt::use_op));
        }
    }
    catch (const boost::system::system_error &e)
    {
        if (e.code() != asio::error::operation_aborted)
            throw;
    }
}

std::vector<TypedSample> store::latest()
{
    std::lock_guard lk(mu_);

    bool seen[8] = {};
    std::vector<TypedSample> out;
    out.reserve(7);
    for (auto it = ring_.rbegin(); it != ring_.rend() && out.size() < 7; ++it)
    {
        const auto t = static_cast<std::size_t>(it->type);
        if (t < 8 && !seen[t])
        {
            seen[t] = true;
            out.push_back(*it);
        }
    }

    std::sort(out.begin(), out.end(), [](const TypedSample &a,
                                         const TypedSample &b) {
        return a.ts < b.ts;
    });
    return out;
}

void store::load_history()
{
    // warm the ring with whatever recent data the day files still hold,
    // so charts are not empty right after a restart
    const u64 now = static_cast<u64>(::time(nullptr));
    const u64 want_from = now >= 86400 ? now - 86400 : 0;

    std::vector<TypedSample> loaded;
    for (u64 day = day_of(want_from); day <= day_of(now); ++day)
    {
        const std::string path = dir_ + "/" + day_name(day);
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;

        std::string head;
        if (!read_exact(fd, head, file_header_size) ||
            !header_ok(std::string_view(head)))
        {
            ::close(fd);
            continue;
        }

        std::string body;
        if (read_whole(fd, body))
            parse_records(std::string_view(body).substr(file_header_size),
                          want_from, now + 1, loaded);
        ::close(fd);
    }

    std::lock_guard lk(mu_);
    for (auto &rec : loaded)
    {
        ring_.push_back(std::move(rec));
        while (ring_.size() > max_ring_)
            ring_.pop_front();
    }
    if (!ring_.empty())
        std::cout << std::format("nasmon: warmed history with {} records\n",
                                 ring_.size());
}

void store::prune_old_files()
{
    const u64 today = day_of(static_cast<u64>(::time(nullptr)));
    const u64 oldest_keep =
        keep_days_ > 0 ? today - static_cast<u64>(keep_days_) + 1 : 0;

    DIR *d = ::opendir(dir_.c_str());
    if (d == nullptr)
        return;
    while (const dirent *e = ::readdir(d))
    {
        const std::string name = e->d_name;
        if (name.size() != 11 || !name.ends_with(".nm"))
            continue;
        u64 day = 0;
        {
            unsigned y = 0, m = 0, d = 0;
            if (::sscanf(name.c_str(), "%4u%2u%2u.nm", &y, &m, &d) != 3)
                continue;
            std::tm tm{};
            tm.tm_year = static_cast<int>(y) - 1900;
            tm.tm_mon = static_cast<int>(m) - 1;
            tm.tm_mday = static_cast<int>(d);
            tm.tm_isdst = -1;
            day = day_of(static_cast<u64>(::timegm(&tm)));
        }
        if (day != 0 && day < oldest_keep)
        {
            const std::string path = dir_ + "/" + name;
            std::cout << std::format("nasmon: pruning old data file {}\n", path);
            ::unlink(path.c_str());
        }
    }
    ::closedir(d);
}

cobalt::task<std::vector<TypedSample>> store::query(u64 seconds,
                                                    std::size_t max_points)
{
    const u64 now = static_cast<u64>(::time(nullptr));
    // never scan more than the retention window, even if asked to
    seconds = std::min<u64>(seconds, 30 * 86400);
    const u64 from = now > seconds ? now - seconds : 0;

    std::deque<TypedSample> mem;
    {
        std::lock_guard lk(mu_);
        mem = ring_;
    }

    std::vector<TypedSample> out;
    const u64 mem_end = mem.empty() ? now + 1 : mem.front().ts;

    // disk part: records older than the in-memory ring
    if (from < mem_end)
    {
        const u64 start_day = day_of(from);
        const u64 end_day = day_of(mem_end - 1);
        for (u64 day = start_day; day <= end_day; ++day)
        {
            const std::string body =
                co_await read_file_async(ex_, dir_ + "/" + day_name(day));
            if (body.size() <= file_header_size ||
                !header_ok(std::string_view(body).substr(0, file_header_size)))
                continue;
            parse_records(std::string_view(body).substr(file_header_size),
                          from, mem_end, out);
        }
    }

    for (auto &rec : mem)
        if (rec.ts >= from)
            out.push_back(std::move(rec));

    // downsample per record type: keep every stride-th record and always
    // the newest one of each type
    if (max_points > 0 && out.size() > max_points)
    {
        std::unordered_map<u16, std::size_t> total;
        for (const auto &rec : out)
            ++total[static_cast<u16>(rec.type)];

        std::unordered_map<u16, std::size_t> stride, seen;
        const std::size_t per_type =
            std::max<std::size_t>(1, max_points / std::max<std::size_t>(1, total.size()));
        for (const auto &[type, n] : total)
            stride[type] = std::max<std::size_t>(1, (n + per_type - 1) / per_type);

        std::vector<TypedSample> thinned;
        thinned.reserve(out.size() / 4 + 16);
        for (auto &rec : out)
        {
            const u16 type = static_cast<u16>(rec.type);
            const std::size_t i = seen[type]++;
            if (i % stride[type] == 0 || i + 1 == total[type])
                thinned.push_back(std::move(rec));
        }
        out = std::move(thinned);
    }

    std::sort(out.begin(), out.end(),
              [](const TypedSample &a, const TypedSample &b) {
                  if (a.ts != b.ts)
                      return a.ts < b.ts;
                  return static_cast<u16>(a.type) < static_cast<u16>(b.type);
              });
    co_return out;
}

}  // namespace nasmon
