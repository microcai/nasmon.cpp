// nasmon — sample.cpp : binary payload codec + JSON rendering
#include "sample.hpp"

#include <algorithm>
#include <format>

namespace nasmon {

namespace {

template <typename T>
void put(std::string &out, const T &v)
{
    out.append(reinterpret_cast<const char *>(&v), sizeof(T));
}

template <typename T>
bool get(std::string_view &in, T &v)
{
    if (in.size() < sizeof(T))
        return false;
    std::memcpy(&v, in.data(), sizeof(T));
    in.remove_prefix(sizeof(T));
    return true;
}

void put_u16_vec_len(std::string &out, std::size_t n)
{
    const u16 c = static_cast<u16>(std::min<std::size_t>(n, 0xFFFF));
    put(out, c);
}

}  // namespace

std::string encode_payload(const Sample &s)
{
    std::string out;
    out.reserve(512 + s.net.size() * 32 + s.disks.size() * 40 +
                s.pools.size() * 104 + s.temps.size() * 36 + s.procs.size() * 32);

    put(out, s.seq);
    put(out, s.ts);
    for (const auto c : s.cpu)
        put(out, c);
    put(out, s.mem_total);
    put(out, s.mem_avail);
    put(out, s.buffers);
    put(out, s.cached);
    put(out, s.swap_total);
    put(out, s.swap_free);
    put(out, s.uptime);
    put(out, s.load1);
    put(out, s.load5);
    put(out, s.load15);
    put(out, s.procs_running);
    put(out, s.procs_blocked);

    put_u16_vec_len(out, s.net.size());
    for (const auto &e : s.net)
        put(out, e);

    put_u16_vec_len(out, s.disks.size());
    for (const auto &e : s.disks)
        put(out, e);

    put_u16_vec_len(out, s.pools.size());
    for (const auto &e : s.pools)
        put(out, e);

    put_u16_vec_len(out, s.temps.size());
    for (const auto &e : s.temps)
        put(out, e);

    put_u16_vec_len(out, s.procs.size());
    for (const auto &e : s.procs)
        put(out, e);

    return out;
}

bool decode_payload(std::string_view buf, Sample &out)
{
    Sample s;
    if (!get(buf, s.seq) || !get(buf, s.ts))
        return false;
    for (auto &c : s.cpu)
        if (!get(buf, c))
            return false;
    if (!get(buf, s.mem_total) || !get(buf, s.mem_avail) || !get(buf, s.buffers) ||
        !get(buf, s.cached) || !get(buf, s.swap_total) || !get(buf, s.swap_free) ||
        !get(buf, s.uptime) || !get(buf, s.load1) || !get(buf, s.load5) ||
        !get(buf, s.load15) || !get(buf, s.procs_running) || !get(buf, s.procs_blocked))
        return false;

    const auto read_vec = [&](auto &vec) -> bool {
        u16 n = 0;
        if (!get(buf, n))
            return false;
        vec.resize(n);
        for (auto &e : vec)
            if (!get(buf, e))
                return false;
        return true;
    };

    if (!read_vec(s.net) || !read_vec(s.disks) || !read_vec(s.pools) ||
        !read_vec(s.temps) || !read_vec(s.procs))
        return false;

    out = std::move(s);
    return true;
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

void json_escape(std::string &out, std::string_view s)
{
    for (const char c : s)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
                out += std::format("\\u{:04x}", c);
            else
                out += c;
        }
    }
}

void sample_to_json(std::string &out, const Sample &s)
{
    out += std::format("{{\"seq\":{},\"ts\":{},\"cpu\":[{},{},{},{},{},{},{},{}]",
                       s.seq, s.ts,
                       s.cpu[0], s.cpu[1], s.cpu[2], s.cpu[3],
                       s.cpu[4], s.cpu[5], s.cpu[6], s.cpu[7]);
    out += std::format(
        ",\"mem\":{{\"total\":{},\"avail\":{},\"buffers\":{},\"cached\":{},"
        "\"swap_total\":{},\"swap_free\":{}}},\"uptime\":{}",
        s.mem_total, s.mem_avail, s.buffers, s.cached, s.swap_total, s.swap_free,
        s.uptime);
    out += std::format(",\"load\":[{:.2f},{:.2f},{:.2f}],\"procs_running\":{},"
                       "\"procs_blocked\":{}",
                       s.load1, s.load5, s.load15, s.procs_running, s.procs_blocked);

    out += ",\"net\":[";
    for (std::size_t i = 0; i < s.net.size(); ++i)
    {
        out += std::format("{}{{\"name\":\"", i ? "," : "");
        json_escape(out, field(s.net[i].name));
        out += std::format("\",\"rx\":{},\"tx\":{}}}", s.net[i].rx, s.net[i].tx);
    }

    out += "],\"disks\":[";
    for (std::size_t i = 0; i < s.disks.size(); ++i)
    {
        out += std::format("{}{{\"name\":\"", i ? "," : "");
        json_escape(out, field(s.disks[i].name));
        out += std::format("\",\"rd\":{},\"wr\":{},\"io_ticks\":{}}}",
                           s.disks[i].rd_sec, s.disks[i].wr_sec, s.disks[i].io_ticks_ms);
    }

    out += "],\"pools\":[";
    for (std::size_t i = 0; i < s.pools.size(); ++i)
    {
        out += std::format("{}{{\"name\":\"", i ? "," : "");
        json_escape(out, field(s.pools[i].name));
        out += std::format("\",\"size\":{},\"alloc\":{},\"frag\":{},\"cap\":{},\"health\":\"",
                           s.pools[i].size, s.pools[i].alloc, s.pools[i].frag_pct,
                           s.pools[i].cap_pct);
        json_escape(out, field(s.pools[i].health));
        out += "\"}";
    }

    out += "],\"temps\":[";
    for (std::size_t i = 0; i < s.temps.size(); ++i)
    {
        out += std::format("{}{{\"label\":\"", i ? "," : "");
        json_escape(out, field(s.temps[i].label));
        out += std::format("\",\"c\":{:.1f}}}", s.temps[i].mcelsius / 1000.0);
    }

    out += "],\"procs\":[";
    for (std::size_t i = 0; i < s.procs.size(); ++i)
    {
        out += std::format("{}{{\"comm\":\"", i ? "," : "");
        json_escape(out, field(s.procs[i].comm));
        out += std::format("\",\"pid\":{},\"rss\":{},\"cpu\":{:.1f}}}",
                           s.procs[i].pid, s.procs[i].rss, s.procs[i].cpu_pct);
    }

    out += "]}";
}

}  // namespace nasmon
