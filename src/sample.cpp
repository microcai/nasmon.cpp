// nasmon — sample.cpp : typed record codec (v2) + JSON rendering
#include "sample.hpp"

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

bool get_bytes(std::string_view &in, char *dst, std::size_t n)
{
    if (in.size() < n)
        return false;
    std::memcpy(dst, in.data(), n);
    in.remove_prefix(n);
    return true;
}

template <std::size_t N>
void put_chars(std::string &out, const char (&src)[N])
{
    out.append(src, N);
}

std::size_t align16(std::size_t n)
{
    return (n + record_alignment - 1) & ~(record_alignment - 1);
}

u16 clamp_count(std::size_t n)
{
    return static_cast<u16>(std::min<std::size_t>(n, 0xFFFF));
}

}  // namespace

const char *type_name(SampleType t)
{
    switch (t)
    {
    case SampleType::cpu: return "cpu";
    case SampleType::ram: return "ram";
    case SampleType::net: return "net";
    case SampleType::disk: return "disk";
    case SampleType::temp: return "temp";
    case SampleType::zfs: return "zfs";
    case SampleType::proc: return "proc";
    case SampleType::nfs: return "nfs";
    }
    return "unknown";
}

std::optional<SampleType> type_from_name(std::string_view name)
{
    for (const auto t : {SampleType::cpu, SampleType::ram, SampleType::net,
                         SampleType::disk, SampleType::temp, SampleType::zfs,
                         SampleType::proc, SampleType::nfs})
        if (name == type_name(t))
            return t;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// encode
// ---------------------------------------------------------------------------

std::string encode_record(const TypedSample &s)
{
    std::string data;
    switch (s.type)
    {
    case SampleType::cpu:
    {
        const auto &d = std::get<CpuRecord>(s.data);
        for (const auto v : d.cpu)
            put(data, v);
        put(data, d.load1);
        put(data, d.load5);
        put(data, d.load15);
        put(data, d.procs_running);
        put(data, d.procs_blocked);
        put(data, d.uptime);
        break;
    }
    case SampleType::ram:
    {
        const auto &d = std::get<RamRecord>(s.data);
        put(data, d.total);
        put(data, d.avail);
        put(data, d.buffers);
        put(data, d.cached);
        put(data, d.swap_total);
        put(data, d.swap_free);
        break;
    }
    case SampleType::net:
    {
        const auto &d = std::get<NetRecord>(s.data);
        const u16 n = clamp_count(d.devices.size());
        put(data, n);
        for (u16 i = 0; i < n; ++i)
        {
            const auto &e = d.devices[i];
            put_chars(data, e.name);
            put(data, e.rx);
            put(data, e.tx);
        }
        break;
    }
    case SampleType::disk:
    {
        const auto &d = std::get<DiskRecord>(s.data);
        const u16 n = clamp_count(d.devices.size());
        put(data, n);
        for (u16 i = 0; i < n; ++i)
        {
            const auto &e = d.devices[i];
            put_chars(data, e.name);
            put(data, e.rd_sec);
            put(data, e.wr_sec);
            put(data, e.io_ticks_ms);
        }
        break;
    }
    case SampleType::temp:
    {
        const auto &d = std::get<TempRecord>(s.data);
        const u16 n = clamp_count(d.sensors.size());
        put(data, n);
        for (u16 i = 0; i < n; ++i)
        {
            const auto &e = d.sensors[i];
            put_chars(data, e.label);
            put(data, e.mcelsius);
        }
        break;
    }
    case SampleType::zfs:
    {
        const auto &d = std::get<ZfsRecord>(s.data);
        const u16 n = clamp_count(d.pools.size());
        put(data, n);
        for (u16 i = 0; i < n; ++i)
        {
            const auto &e = d.pools[i];
            put_chars(data, e.name);
            put(data, e.size);
            put(data, e.alloc);
            put(data, e.frag_pct);
            put(data, e.cap_pct);
            put_chars(data, e.health);
        }
        break;
    }
    case SampleType::proc:
    {
        const auto &d = std::get<ProcRecord>(s.data);
        const u16 n = clamp_count(d.procs.size());
        put(data, n);
        for (u16 i = 0; i < n; ++i)
        {
            const auto &e = d.procs[i];
            put_chars(data, e.comm);
            put(data, e.pid);
            put(data, e.rss);
            put(data, e.cpu_pct);
        }
        break;
    }
    case SampleType::nfs:
    {
        const auto &d = std::get<NfsRecord>(s.data);
        put(data, d.present);
        put(data, d.threads);
        put(data, d.full_cnt);
        for (const auto v : d.th_hist)
            put(data, v);
        put(data, d.rc_hits);
        put(data, d.rc_misses);
        put(data, d.rc_nocache);
        put(data, d.fh_stale);
        put(data, d.fh_lookups);
        put(data, d.fh_anon);
        put(data, d.fh_dir_nocache);
        put(data, d.fh_file_nocache);
        put(data, d.io_read);
        put(data, d.io_write);
        put(data, d.rpc_calls);
        put(data, d.rpc_badcalls);
        put(data, d.rpc_badfmt);
        put(data, d.rpc_badauth);
        put(data, d.rpc_badclnt);
        put(data, d.v3_calls);
        put(data, d.v4_calls);

        const u16 np = clamp_count(d.pools.size());
        put(data, np);
        for (u16 i = 0; i < np; ++i)
        {
            const auto &e = d.pools[i];
            put(data, e.pool);
            put(data, e.arrived);
            put(data, e.enqueued);
            put(data, e.woken);
            put(data, e.timedout);
        }

        const u16 nc = clamp_count(d.clients.size());
        put(data, nc);
        for (u16 i = 0; i < nc; ++i)
        {
            const auto &e = d.clients[i];
            put_chars(data, e.addr);
            put_chars(data, e.name);
            put(data, e.minor);
            put(data, e.last_renew);
            put(data, e.courtesy);
        }
        break;
    }
    }

    std::string out;
    out.reserve(record_header_size + data.size() + record_alignment);
    put(out, record_magic);
    put(out, u32{0});  // length placeholder
    put(out, static_cast<u16>(s.type));
    put(out, u16{0});
    put(out, s.ts);
    out += data;
    out.resize(align16(out.size()), '\0');

    const u32 len = static_cast<u32>(out.size());
    std::memcpy(out.data() + sizeof(u32), &len, sizeof(len));
    return out;
}

// ---------------------------------------------------------------------------
// decode
// ---------------------------------------------------------------------------

bool decode_record(std::string_view buf, std::size_t &pos,
                   std::optional<TypedSample> &out)
{
    out.reset();
    if (pos + record_header_size > buf.size())
        return false;

    std::string_view head = buf.substr(pos);
    u32 magic = 0, len = 0;
    u16 type = 0, reserved = 0;
    u64 ts = 0;
    if (!get(head, magic) || !get(head, len) || !get(head, type) ||
        !get(head, reserved) || !get(head, ts))
        return false;
    if (magic != record_magic || len < record_header_size ||
        len % record_alignment != 0 || pos + len > buf.size())
        return false;

    std::string_view data =
        buf.substr(pos + record_header_size, len - record_header_size);

    TypedSample s;
    s.type = static_cast<SampleType>(type);
    s.ts = ts;
    bool known = true;

    switch (s.type)
    {
    case SampleType::cpu:
    {
        CpuRecord d;
        for (auto &c : d.cpu)
            if (!get(data, c))
                return false;
        if (!get(data, d.load1) || !get(data, d.load5) ||
            !get(data, d.load15) || !get(data, d.procs_running) ||
            !get(data, d.procs_blocked) || !get(data, d.uptime))
            return false;
        s.data = std::move(d);
        break;
    }
    case SampleType::ram:
    {
        RamRecord d;
        if (!get(data, d.total) || !get(data, d.avail) ||
            !get(data, d.buffers) || !get(data, d.cached) ||
            !get(data, d.swap_total) || !get(data, d.swap_free))
            return false;
        s.data = std::move(d);
        break;
    }
    case SampleType::net:
    {
        u16 n = 0;
        if (!get(data, n) || n > data.size() / 32)
            return false;
        NetRecord d;
        d.devices.resize(n);
        for (auto &e : d.devices)
        {
            if (!get_bytes(data, e.name, sizeof(e.name)) ||
                !get(data, e.rx) || !get(data, e.tx))
                return false;
            e.name[sizeof(e.name) - 1] = '\0';
        }
        s.data = std::move(d);
        break;
    }
    case SampleType::disk:
    {
        u16 n = 0;
        if (!get(data, n) || n > data.size() / 40)
            return false;
        DiskRecord d;
        d.devices.resize(n);
        for (auto &e : d.devices)
        {
            if (!get_bytes(data, e.name, sizeof(e.name)) ||
                !get(data, e.rd_sec) || !get(data, e.wr_sec) ||
                !get(data, e.io_ticks_ms))
                return false;
            e.name[sizeof(e.name) - 1] = '\0';
        }
        s.data = std::move(d);
        break;
    }
    case SampleType::temp:
    {
        u16 n = 0;
        if (!get(data, n) || n > data.size() / 44)
            return false;
        TempRecord d;
        d.sensors.resize(n);
        for (auto &e : d.sensors)
        {
            if (!get_bytes(data, e.label, sizeof(e.label)) ||
                !get(data, e.mcelsius))
                return false;
            e.label[sizeof(e.label) - 1] = '\0';
        }
        s.data = std::move(d);
        break;
    }
    case SampleType::zfs:
    {
        u16 n = 0;
        if (!get(data, n) || n > data.size() / 104)
            return false;
        ZfsRecord d;
        d.pools.resize(n);
        for (auto &e : d.pools)
        {
            if (!get_bytes(data, e.name, sizeof(e.name)) ||
                !get(data, e.size) || !get(data, e.alloc) ||
                !get(data, e.frag_pct) || !get(data, e.cap_pct) ||
                !get_bytes(data, e.health, sizeof(e.health)))
                return false;
            e.name[sizeof(e.name) - 1] = '\0';
            e.health[sizeof(e.health) - 1] = '\0';
        }
        s.data = std::move(d);
        break;
    }
    case SampleType::proc:
    {
        u16 n = 0;
        if (!get(data, n) || n > data.size() / 32)
            return false;
        ProcRecord d;
        d.procs.resize(n);
        for (auto &e : d.procs)
        {
            if (!get_bytes(data, e.comm, sizeof(e.comm)) ||
                !get(data, e.pid) || !get(data, e.rss) ||
                !get(data, e.cpu_pct))
                return false;
            e.comm[sizeof(e.comm) - 1] = '\0';
        }
        s.data = std::move(d);
        break;
    }
    case SampleType::nfs:
    {
        NfsRecord d;
        if (!get(data, d.present) || !get(data, d.threads) ||
            !get(data, d.full_cnt))
            return false;
        for (auto &v : d.th_hist)
            if (!get(data, v))
                return false;
        if (!get(data, d.rc_hits) || !get(data, d.rc_misses) ||
            !get(data, d.rc_nocache) || !get(data, d.fh_stale) ||
            !get(data, d.fh_lookups) || !get(data, d.fh_anon) ||
            !get(data, d.fh_dir_nocache) || !get(data, d.fh_file_nocache) ||
            !get(data, d.io_read) || !get(data, d.io_write) ||
            !get(data, d.rpc_calls) || !get(data, d.rpc_badcalls) ||
            !get(data, d.rpc_badfmt) || !get(data, d.rpc_badauth) ||
            !get(data, d.rpc_badclnt) || !get(data, d.v3_calls) ||
            !get(data, d.v4_calls))
            return false;

        u16 np = 0;
        if (!get(data, np) || np > data.size() / 36)
            return false;
        d.pools.resize(np);
        for (auto &e : d.pools)
        {
            if (!get(data, e.pool) || !get(data, e.arrived) ||
                !get(data, e.enqueued) || !get(data, e.woken) ||
                !get(data, e.timedout))
                return false;
        }

        u16 nc = 0;
        if (!get(data, nc) || nc > data.size() / 128)
            return false;
        d.clients.resize(nc);
        for (auto &e : d.clients)
        {
            if (!get_bytes(data, e.addr, sizeof(e.addr)) ||
                !get_bytes(data, e.name, sizeof(e.name)) ||
                !get(data, e.minor) || !get(data, e.last_renew) ||
                !get(data, e.courtesy))
                return false;
            e.addr[sizeof(e.addr) - 1] = '\0';
            e.name[sizeof(e.name) - 1] = '\0';
        }
        s.data = std::move(d);
        break;
    }
    default:
        known = false;  // forward compatibility: skip by length
        break;
    }

    if (known)
        out = std::move(s);
    pos += len;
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

void sample_to_json(std::string &out, const TypedSample &s)
{
    out += "{\"type\":\"";
    out += type_name(s.type);
    out += "\",\"ts\":";
    out += std::to_string(s.ts);
    out += ",\"data\":{";

    switch (s.type)
    {
    case SampleType::cpu:
    {
        const auto &d = std::get<CpuRecord>(s.data);
        out += "\"cpu\":[";
        for (int i = 0; i < 8; ++i)
        {
            if (i)
                out += ',';
            out += std::to_string(d.cpu[i]);
        }
        out += std::format("],\"load\":[{:.2f},{:.2f},{:.2f}]",
                           d.load1, d.load5, d.load15);
        out += ",\"procs_running\":";
        out += std::to_string(d.procs_running);
        out += ",\"procs_blocked\":";
        out += std::to_string(d.procs_blocked);
        out += ",\"uptime\":";
        out += std::to_string(d.uptime);
        break;
    }
    case SampleType::ram:
    {
        const auto &d = std::get<RamRecord>(s.data);
        out += "\"total\":";
        out += std::to_string(d.total);
        out += ",\"avail\":";
        out += std::to_string(d.avail);
        out += ",\"buffers\":";
        out += std::to_string(d.buffers);
        out += ",\"cached\":";
        out += std::to_string(d.cached);
        out += ",\"swap_total\":";
        out += std::to_string(d.swap_total);
        out += ",\"swap_free\":";
        out += std::to_string(d.swap_free);
        break;
    }
    case SampleType::net:
    {
        const auto &d = std::get<NetRecord>(s.data);
        out += "\"devices\":[";
        for (std::size_t i = 0; i < d.devices.size(); ++i)
        {
            const auto &e = d.devices[i];
            if (i)
                out += ',';
            out += "{\"name\":\"";
            json_escape(out, field(e.name));
            out += "\",\"rx\":";
            out += std::to_string(e.rx);
            out += ",\"tx\":";
            out += std::to_string(e.tx);
            out += '}';
        }
        out += ']';
        break;
    }
    case SampleType::disk:
    {
        const auto &d = std::get<DiskRecord>(s.data);
        out += "\"devices\":[";
        for (std::size_t i = 0; i < d.devices.size(); ++i)
        {
            const auto &e = d.devices[i];
            if (i)
                out += ',';
            out += "{\"name\":\"";
            json_escape(out, field(e.name));
            out += "\",\"rd\":";
            out += std::to_string(e.rd_sec);
            out += ",\"wr\":";
            out += std::to_string(e.wr_sec);
            out += ",\"io_ticks\":";
            out += std::to_string(e.io_ticks_ms);
            out += '}';
        }
        out += ']';
        break;
    }
    case SampleType::temp:
    {
        const auto &d = std::get<TempRecord>(s.data);
        out += "\"sensors\":[";
        for (std::size_t i = 0; i < d.sensors.size(); ++i)
        {
            const auto &e = d.sensors[i];
            if (i)
                out += ',';
            out += "{\"label\":\"";
            json_escape(out, field(e.label));
            out += std::format("\",\"c\":{:.1f}}}", e.mcelsius / 1000.0);
        }
        out += ']';
        break;
    }
    case SampleType::zfs:
    {
        const auto &d = std::get<ZfsRecord>(s.data);
        out += "\"pools\":[";
        for (std::size_t i = 0; i < d.pools.size(); ++i)
        {
            const auto &e = d.pools[i];
            if (i)
                out += ',';
            out += "{\"name\":\"";
            json_escape(out, field(e.name));
            out += "\",\"size\":";
            out += std::to_string(e.size);
            out += ",\"alloc\":";
            out += std::to_string(e.alloc);
            out += ",\"frag\":";
            out += std::to_string(e.frag_pct);
            out += ",\"cap\":";
            out += std::to_string(e.cap_pct);
            out += ",\"health\":\"";
            json_escape(out, field(e.health));
            out += "\"}";
        }
        out += ']';
        break;
    }
    case SampleType::proc:
    {
        const auto &d = std::get<ProcRecord>(s.data);
        out += "\"procs\":[";
        for (std::size_t i = 0; i < d.procs.size(); ++i)
        {
            const auto &e = d.procs[i];
            if (i)
                out += ',';
            out += "{\"comm\":\"";
            json_escape(out, field(e.comm));
            out += "\",\"pid\":";
            out += std::to_string(e.pid);
            out += ",\"rss\":";
            out += std::to_string(e.rss);
            out += std::format(",\"cpu\":{:.1f}}}", e.cpu_pct);
        }
        out += ']';
        break;
    }
    case SampleType::nfs:
    {
        const auto &d = std::get<NfsRecord>(s.data);
        out += "\"present\":";
        out += std::to_string(d.present);
        out += ",\"threads\":";
        out += std::to_string(d.threads);
        out += ",\"full_cnt\":";
        out += std::to_string(d.full_cnt);
        out += ",\"hist\":[";
        for (int i = 0; i < 10; ++i)
        {
            if (i)
                out += ',';
            out += std::to_string(d.th_hist[i]);
        }
        out += ']';
        out += std::format(
            ",\"rc\":{{\"hits\":{},\"misses\":{},\"nocache\":{}}}", d.rc_hits,
            d.rc_misses, d.rc_nocache);
        out += std::format(
            ",\"fh\":{{\"stale\":{},\"lookups\":{},\"anon\":{},"
            "\"dir_nocache\":{},\"file_nocache\":{}}}",
            d.fh_stale, d.fh_lookups, d.fh_anon, d.fh_dir_nocache,
            d.fh_file_nocache);
        out += std::format(",\"io\":{{\"read\":{},\"write\":{}}}", d.io_read,
                           d.io_write);
        out += std::format(
            ",\"rpc\":{{\"calls\":{},\"badcalls\":{},\"badfmt\":{},"
            "\"badauth\":{},\"badclnt\":{}}}",
            d.rpc_calls, d.rpc_badcalls, d.rpc_badfmt, d.rpc_badauth,
            d.rpc_badclnt);
        out += ",\"v3\":";
        out += std::to_string(d.v3_calls);
        out += ",\"v4\":";
        out += std::to_string(d.v4_calls);

        out += ",\"pools\":[";
        for (std::size_t i = 0; i < d.pools.size(); ++i)
        {
            const auto &e = d.pools[i];
            if (i)
                out += ',';
            out += std::format(
                "{{\"pool\":{},\"arrived\":{},\"enqueued\":{},\"woken\":{},"
                "\"timedout\":{}}}",
                e.pool, e.arrived, e.enqueued, e.woken, e.timedout);
        }
        out += ']';

        out += ",\"clients\":[";
        for (std::size_t i = 0; i < d.clients.size(); ++i)
        {
            const auto &e = d.clients[i];
            if (i)
                out += ',';
            out += "{\"addr\":\"";
            json_escape(out, field(e.addr));
            out += "\",\"name\":\"";
            json_escape(out, field(e.name));
            out += "\",\"minor\":";
            out += std::to_string(e.minor);
            out += ",\"last_renew\":";
            out += std::to_string(e.last_renew);
            out += ",\"courtesy\":";
            out += std::to_string(e.courtesy);
            out += '}';
        }
        out += ']';
        break;
    }
    }

    out += "}}";
}

}  // namespace nasmon
