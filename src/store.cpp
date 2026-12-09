// nasmon — store.cpp : per-day binary ring files + in-memory ring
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
#include <unistd.h>
#include <boost/asio/stream_file.hpp>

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

bool read_all(int fd, std::string &out, std::size_t n)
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

// parse records out of a fully-read day file body (after the 8-byte header)
void parse_records(std::string_view body, u64 from, bool clamp_to_mem_oldest,
                   u64 mem_oldest, std::vector<Sample> &out)
{
    std::size_t pos = 0;
    while (pos + 4 <= body.size())
    {
        u32 len = 0;
        std::memcpy(&len, body.data() + pos, 4);
        pos += 4;
        if (len == 0 || len > (1u << 24) || pos + len > body.size())
            break;  // corrupt tail: stop reading this file
        Sample s;
        if (decode_payload(body.substr(pos, len), s) && s.ts >= from &&
            (!clamp_to_mem_oldest || s.ts < mem_oldest))
            out.push_back(std::move(s));
        pos += len;
    }
}

// co_await the full content of one day file — asio::stream_file rides the
// io_uring backend (cobalt built from source with BOOST_ASIO_HAS_IO_URING),
// so history reads never block the event loop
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

}  // namespace

store::store(asio::any_io_executor ex, std::string data_dir, int keep_days,
             std::size_t max_ring)
    : ex_(std::move(ex)), dir_(std::move(data_dir)), keep_days_(keep_days),
      max_ring_(max_ring), hostname_(read_hostname())
{
    std::filesystem::create_directories(dir_);
    prune_old_files();
    load_history();
}

store::~store()
{
    if (fd_ >= 0)
        ::close(fd_);
}

std::string store::day_name(u64 day)
{
    const std::time_t t = static_cast<std::time_t>(day * 86400);
    std::tm tm{};
    gmtime_r(&t, &tm);
    return std::format("{:04}{:02}{:02}.nm", tm.tm_year + 1900, tm.tm_mon + 1,
                       tm.tm_mday);
}

int store::open_day_file(u64 ts)
{
    const u64 day = day_of(ts);
    if (fd_ >= 0 && fd_day_ == day)
        return fd_;

    // day rollover: also the natural point to enforce retention
    if (fd_ >= 0)
        prune_old_files();
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = -1;

    const std::string path = dir_ + "/" + day_name(day);
    bool need_header = true;
    if (int exist = ::open(path.c_str(), O_RDONLY | O_CLOEXEC); exist >= 0)
    {
        u32 magic = 0, ver = 0;
        std::string head;
        if (read_all(exist, head, 8) && head.size() == 8)
        {
            std::memcpy(&magic, head.data(), 4);
            std::memcpy(&ver, head.data() + 4, 4);
            need_header = !(magic == file_magic && ver == format_version);
        }
        ::close(exist);
    }

    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        std::cerr << std::format("nasmon: cannot open {}: {}\n", path,
                                 std::strerror(errno));
        return -1;
    }
    if (need_header)
    {
        const std::string head = [&] {
            std::string h;
            const u32 m = file_magic, v = format_version;
            h.append(reinterpret_cast<const char *>(&m), 4);
            h.append(reinterpret_cast<const char *>(&v), 4);
            return h;
        }();
        if (::write(fd, head.data(), head.size()) != static_cast<ssize_t>(head.size()))
        {
            std::cerr << std::format("nasmon: short header write on {}\n", path);
            ::close(fd);
            return -1;
        }
    }
    fd_ = fd;
    fd_day_ = day;
    return fd_;
}

void store::append(const Sample &s)
{
    const std::string payload = encode_payload(s);
    std::string rec;
    const u32 len = static_cast<u32>(payload.size());
    rec.append(reinterpret_cast<const char *>(&len), 4);
    rec += payload;

    std::lock_guard lk(mu_);
    ring_.push_back(s);
    while (ring_.size() > max_ring_)
        ring_.pop_front();

    const int fd = open_day_file(s.ts);
    if (fd >= 0 && ::write(fd, rec.data(), rec.size()) < 0)
        std::cerr << std::format("nasmon: append failed: {}\n", std::strerror(errno));
}

Sample store::latest()
{
    std::lock_guard lk(mu_);
    return ring_.empty() ? Sample{} : ring_.back();
}

void store::load_history()
{
    // warm the ring with whatever recent data the day files still hold,
    // so charts are not empty right after a restart
    const u64 now = static_cast<u64>(::time(nullptr));
    const u64 want_from = now >= 86400 ? now - 86400 : 0;  // ring ≈ last day

    std::vector<Sample> loaded;
    for (u64 day = day_of(want_from); day <= day_of(now); ++day)
    {
        const std::string path = dir_ + "/" + day_name(day);
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        std::string head;
        if (!read_all(fd, head, 8))
        {
            ::close(fd);
            continue;
        }
        u32 magic = 0, ver = 0;
        std::memcpy(&magic, head.data(), 4);
        std::memcpy(&ver, head.data() + 4, 4);
        if (magic != file_magic || ver != format_version)
        {
            ::close(fd);
            continue;
        }
        for (;;)
        {
            std::string lenbuf;
            if (!read_all(fd, lenbuf, 4))
                break;
            u32 len = 0;
            std::memcpy(&len, lenbuf.data(), 4);
            if (len == 0 || len > (1u << 24))
                break;  // corrupt tail: stop reading this file
            std::string payload;
            if (!read_all(fd, payload, len))
                break;
            Sample s;
            if (decode_payload(payload, s) && s.ts >= want_from)
                loaded.push_back(std::move(s));
        }
        ::close(fd);
    }

    std::lock_guard lk(mu_);
    for (auto &s : loaded)
    {
        ring_.push_back(std::move(s));
        while (ring_.size() > max_ring_)
            ring_.pop_front();
    }
    if (!ring_.empty())
        std::cout << std::format("nasmon: warmed history with {} samples\n",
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

cobalt::task<std::vector<Sample>> store::query(u64 seconds, std::size_t max_points)
{
    const u64 now = static_cast<u64>(::time(nullptr));
    const u64 from = now > seconds ? now - seconds : 0;

    std::deque<Sample> mem;
    {
        std::lock_guard lk(mu_);
        mem = ring_;
    }

    std::vector<Sample> out;
    u64 mem_oldest = now + 1;
    if (!mem.empty())
        mem_oldest = mem.front().ts;

    // disk part: read files covering [from, mem_oldest) — file IO is
    // co_awaited through io_uring so the loop keeps serving other clients
    if (from < mem_oldest)
    {
        for (u64 day = day_of(from); day < day_of(std::max(mem_oldest, from)); ++day)
        {
            const std::string body =
                co_await read_file_async(ex_, dir_ + "/" + day_name(day));
            if (body.size() <= 8)
                continue;
            u32 magic = 0, ver = 0;
            std::memcpy(&magic, body.data(), 4);
            std::memcpy(&ver, body.data() + 4, 4);
            if (magic != file_magic || ver != format_version)
                continue;
            parse_records(std::string_view(body).substr(8), from, !mem.empty(),
                          mem_oldest, out);
        }
    }

    for (auto &s : mem)
        if (s.ts >= from)
            out.push_back(std::move(s));

    // downsample: stride so the client gets at most max_points
    if (max_points > 0 && out.size() > max_points)
    {
        const std::size_t stride = (out.size() + max_points - 1) / max_points;
        std::vector<Sample> thinned;
        thinned.reserve(out.size() / stride + 2);
        for (std::size_t i = 0; i < out.size(); i += stride)
            thinned.push_back(std::move(out[i]));
        // always keep the very last sample
        if (thinned.back().ts != out.back().ts)
            thinned.push_back(std::move(out.back()));
        out = std::move(thinned);
    }
    co_return out;
}

}  // namespace nasmon
