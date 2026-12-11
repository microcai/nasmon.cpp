// nasmon — sample.cpp : v3 single-entity record codec + JSON rendering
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

// entity name into its fixed 32-byte field; the string may be shorter
void put_entity(std::string &out, std::string_view entity)
{
    char name[entity_field_size] = {};
    copy_field(name, entity);
    out.append(name, entity_field_size);
}

std::string read_entity(std::string_view &in)
{
    char name[entity_field_size];
    if (!get_bytes(in, name, entity_field_size))
        return {};
    return std::string(name, strnlen(name, entity_field_size));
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
    case SampleType::io: return "io";
    case SampleType::temp: return "temp";
    case SampleType::zfs: return "zfs";
    case SampleType::proc: return "proc";
    case SampleType::nfs: return "nfs";
    case SampleType::smart_temp: return "smart_temp";
    case SampleType::smart_health: return "smart_health";
    case SampleType::machine: return "machine";
    }
    return "unknown";
}

const char *source_name(Source s)
{
    switch (s)
    {
    case Source::procfs: return "procfs";
    case Source::hwmon: return "hwmon";
    case Source::smart: return "smart";
    case Source::zpool: return "zpool";
    case Source::machined: return "machined";
    }
    return "unknown";
}

std::optional<SampleType> type_from_name(std::string_view name)
{
    for (const auto t : {SampleType::cpu, SampleType::ram, SampleType::net,
                         SampleType::io, SampleType::temp, SampleType::zfs,
                         SampleType::proc, SampleType::nfs,
                         SampleType::smart_temp, SampleType::smart_health,
                         SampleType::machine})
        if (name == type_name(t))
            return t;
    return std::nullopt;
}

bool has_entity(SampleType t)
{
    switch (t)
    {
    case SampleType::net:
    case SampleType::io:
    case SampleType::temp:
    case SampleType::zfs:
    case SampleType::smart_temp:
    case SampleType::smart_health:
    case SampleType::machine:
        return true;
    default:
        return false;
    }
}

std::string TypedSample::series_key() const
{
    std::string k = type_name(type);
    if (!entity.empty())
    {
        k += ':';
        k += entity;
        k += ':';
        k += source_name(source);
    }
    return k;
}

// ---------------------------------------------------------------------------
// encode
// ---------------------------------------------------------------------------

std::string encode_record(const TypedSample &s)
{
    std::string data;
    if (has_entity(s.type))
        put_entity(data, s.entity);

    switch (s.type)
    {
    case SampleType::cpu:
    {
        const auto &d = std::get<CpuRecord>(s.data);
        put(data, d.busy_pct);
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
        put(data, d.d.rx_delta);
        put(data, d.d.tx_delta);
        break;
    }
    case SampleType::io:
    {
        const auto &d = std::get<IoRecord>(s.data);
        put(data, d.d.rd_delta);
        put(data, d.d.wr_delta);
        put(data, d.d.io_ticks_ms_delta);
        break;
    }
    case SampleType::temp:
    {
        const auto &d = std::get<TempRecord>(s.data);
        put(data, d.t.mcelsius);
        break;
    }
    case SampleType::zfs:
    {
        const auto &d = std::get<ZfsRecord>(s.data);
        put(data, d.p.size);
        put(data, d.p.alloc);
        put(data, d.p.frag_pct);
        put(data, d.p.cap_pct);
        put_chars(data, d.p.health);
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
    case SampleType::smart_temp:
    {
        const auto &d = std::get<SmartTempRecord>(s.data);
        put(data, d.t.mcelsius);
        break;
    }
    case SampleType::smart_health:
    {
        const auto &d = std::get<SmartHealth>(s.data);
        put(data, d.status);
        put(data, d.power_on_hours);
        put(data, d.reallocated);
        put(data, d.pending);
        put(data, d.uncorrectable);
        put(data, d.media_errors);
        put(data, d.start_stop);
        put(data, d.wear_pct);
        put(data, d.spare_pct);
        break;
    }
    case SampleType::machine:
    {
        const auto &d = std::get<MachineRecord>(s.data);
        put_chars(data, d.state);
        put_chars(data, d.klass);
        put(data, d.leader);
        put(data, d.reserved);
        put(data, d.started);
        break;
    }
    }

    std::string out;
    out.reserve(record_header_size + data.size() + record_alignment);
    put(out, record_magic);
    put(out, u32{0});  // length placeholder
    put(out, static_cast<u16>(s.type));
    put(out, static_cast<u8>(s.source));
    put(out, u8{0});   // reserved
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
    u16 type = 0;
    u8 source = 0, reserved = 0;
    u64 ts = 0;
    if (!get(head, magic) || !get(head, len) || !get(head, type) ||
        !get(head, source) || !get(head, reserved) || !get(head, ts))
        return false;
    if (magic != record_magic || len < record_header_size ||
        len % record_alignment != 0 || pos + len > buf.size())
        return false;

    std::string_view data =
        buf.substr(pos + record_header_size, len - record_header_size);

    TypedSample s;
    s.type = static_cast<SampleType>(type);
    s.source = static_cast<Source>(source);
    s.ts = ts;
    if (has_entity(s.type))
    {
        s.entity = read_entity(data);
        if (s.entity.empty())
            return false;
    }
    bool known = true;

    switch (s.type)
    {
    case SampleType::cpu:
    {
        CpuRecord d;
        if (!get(data, d.busy_pct) || !get(data, d.load1) ||
            !get(data, d.load5) || !get(data, d.load15) ||
            !get(data, d.procs_running) || !get(data, d.procs_blocked) ||
            !get(data, d.uptime))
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
        NetRecord d;
        if (!get(data, d.d.rx_delta) || !get(data, d.d.tx_delta))
            return false;
        s.data = std::move(d);
        break;
    }
    case SampleType::io:
    {
        IoRecord d;
        if (!get(data, d.d.rd_delta) || !get(data, d.d.wr_delta) ||
            !get(data, d.d.io_ticks_ms_delta))
            return false;
        s.data = std::move(d);
        break;
    }
    case SampleType::temp:
    {
        TempRecord d;
        if (!get(data, d.t.mcelsius))
            return false;
        s.data = std::move(d);
        break;
    }
    case SampleType::zfs:
    {
        ZfsRecord d;
        if (!get(data, d.p.size) || !get(data, d.p.alloc) ||
            !get(data, d.p.frag_pct) || !get(data, d.p.cap_pct) ||
            !get_bytes(data, d.p.health, sizeof(d.p.health)))
            return false;
        d.p.health[sizeof(d.p.health) - 1] = '\0';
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
    case SampleType::smart_temp:
    {
        SmartTempRecord d;
        if (!get(data, d.t.mcelsius))
            return false;
        s.data = std::move(d);
        break;
    }
    case SampleType::smart_health:
    {
        SmartHealth d;
        if (!get(data, d.status) || !get(data, d.power_on_hours) ||
            !get(data, d.reallocated) || !get(data, d.pending) ||
            !get(data, d.uncorrectable) || !get(data, d.media_errors) ||
            !get(data, d.start_stop) || !get(data, d.wear_pct) ||
            !get(data, d.spare_pct))
            return false;
        s.data = std::move(d);
        break;
    }
    case SampleType::machine:
    {
        MachineRecord d;
        if (!get_bytes(data, d.state, sizeof(d.state)) ||
            !get_bytes(data, d.klass, sizeof(d.klass)) ||
            !get(data, d.leader) || !get(data, d.reserved) ||
            !get(data, d.started))
            return false;
        d.state[sizeof(d.state) - 1] = '\0';
        d.klass[sizeof(d.klass) - 1] = '\0';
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

namespace {

const char *health_status_text(u8 status)
{
    switch (status)
    {
    case 1: return "PASSED";
    case 2: return "FAILED";
    default: return "unknown";
    }
}

}  // namespace

void sample_to_json(std::string &out, const TypedSample &s)
{
    out += "{\"type\":\"";
    out += type_name(s.type);
    out += "\"";
    if (!s.entity.empty())
    {
        out += ",\"entity\":\"";
        json_escape(out, s.entity);
        out += '"';
    }
    out += std::format(",\"source\":\"{}\"", source_name(s.source));
    out += std::format(",\"ts\":{}", s.ts);
    out += ",\"data\":{";

    switch (s.type)
    {
    case SampleType::cpu:
    {
        const auto &d = std::get<CpuRecord>(s.data);
        out += std::format("\"busy\":{:.1f},\"load\":[{:.2f},{:.2f},{:.2f}]",
                           d.busy_pct, d.load1, d.load5, d.load15);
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
        out += "\"rx\":";
        out += std::to_string(d.d.rx_delta);
        out += ",\"tx\":";
        out += std::to_string(d.d.tx_delta);
        break;
    }
    case SampleType::io:
    {
        const auto &d = std::get<IoRecord>(s.data);
        out += "\"rd\":";
        out += std::to_string(d.d.rd_delta);
        out += ",\"wr\":";
        out += std::to_string(d.d.wr_delta);
        out += ",\"io_ticks\":";
        out += std::to_string(d.d.io_ticks_ms_delta);
        break;
    }
    case SampleType::temp:
    {
        const auto &d = std::get<TempRecord>(s.data);
        out += std::format("\"c\":{:.1f}", d.t.mcelsius / 1000.0);
        break;
    }
    case SampleType::zfs:
    {
        const auto &d = std::get<ZfsRecord>(s.data);
        out += "\"size\":";
        out += std::to_string(d.p.size);
        out += ",\"alloc\":";
        out += std::to_string(d.p.alloc);
        out += ",\"frag\":";
        out += std::to_string(d.p.frag_pct);
        out += ",\"cap\":";
        out += std::to_string(d.p.cap_pct);
        out += ",\"health\":\"";
        json_escape(out, field(d.p.health));
        out += "\"";
        break;  // the footer below closes the data object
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
    case SampleType::smart_temp:
    {
        const auto &d = std::get<SmartTempRecord>(s.data);
        out += std::format("\"c\":{:.1f}", d.t.mcelsius / 1000.0);
        break;
    }
    case SampleType::smart_health:
    {
        const auto &d = std::get<SmartHealth>(s.data);
        out += std::format(
            "\"status\":\"{}\",\"power_on_hours\":{},\"reallocated\":{},"
            "\"pending\":{},\"uncorrectable\":{},\"media_errors\":{},"
            "\"start_stop\":{},\"wear_pct\":{},\"spare_pct\":{}",
            health_status_text(d.status), d.power_on_hours, d.reallocated,
            d.pending, d.uncorrectable, d.media_errors, d.start_stop,
            d.wear_pct, d.spare_pct);
        break;  // the footer below closes the data object
    }
    case SampleType::machine:
    {
        const auto &d = std::get<MachineRecord>(s.data);
        out += "\"state\":\"";
        json_escape(out, field(d.state));
        out += "\",\"class\":\"";
        json_escape(out, field(d.klass));
        out += "\",\"leader\":";
        out += std::to_string(d.leader);
        out += ",\"started\":";
        out += std::to_string(d.started);
        break;
    }
    }

    out += "}}";
}

}  // namespace nasmon
