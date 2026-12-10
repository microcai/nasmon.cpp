// nasmon — sample.hpp
//
// v2 on-disk / wire model: instead of one monolithic sample per tick, the
// collector emits typed records (cpu/ram/net/disk/temp/zfs/proc), each
// with its own sampling interval.
//
// File layout:
//   16-byte header:  u32 magic ('NMON') | u32 version | u64 reserved(0)
//   records:         u32 magic ('NREC') | u32 length | u16 type
//                    | u16 reserved(0) | u64 ts | data | padding
//
// `length` is the total record size (header + data + padding) and is
// always a multiple of 16, so every record starts 16-byte aligned.
// Unknown types are skipped by their length, making the format
// extensible without breaking readers.

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nasmon {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;

constexpr u32 format_version = 2;
constexpr u32 file_magic = 0x4E4F4D4E;    // "NMON"
constexpr u32 record_magic = 0x4E524543;  // "NREC"
constexpr std::size_t file_header_size = 16;
constexpr std::size_t record_header_size = 20;
constexpr std::size_t record_alignment = 16;

enum class SampleType : u16
{
    cpu = 1,
    ram = 2,
    net = 3,
    disk = 4,
    temp = 5,
    zfs = 6,
    proc = 7,
    nfs = 8,
};

const char *type_name(SampleType t);
std::optional<SampleType> type_from_name(std::string_view name);

struct NetDev
{
    char name[16];
    u64 rx = 0, tx = 0;
};

struct DiskDev
{
    char name[16];
    u64 rd_sec = 0, wr_sec = 0, io_ticks_ms = 0;
};

struct Pool
{
    char name[64];
    u64 size = 0, alloc = 0;
    u32 frag_pct = 0, cap_pct = 0;
    char health[16];
};

struct Temp
{
    char label[40];
    i32 mcelsius = 0;
};

struct Proc
{
    char comm[16];
    u32 pid = 0;
    u64 rss = 0;
    float cpu_pct = 0;
};

// one NFS thread pool (/proc/fs/nfsd/pool_stats); all counters are
// cumulative since boot, consumers derive rates from consecutive records
struct NfsPool
{
    u32 pool = 0;
    u64 arrived = 0;   // packets-arrived
    u64 enqueued = 0;  // sockets-enqueued: no thread was free (pressure)
    u64 woken = 0;     // threads-woken
    u64 timedout = 0;  // threads-timedout
};

// one NFSv4 client (/proc/fs/nfsd/clients/<id>/info)
struct NfsClient
{
    char addr[48];        // address, e.g. "10.0.0.1:1003"
    char name[64];        // client name, e.g. "Linux NFSv4.1 host"
    u32 minor = 0;        // v4 minor version
    u64 last_renew = 0;   // seconds since last renew (courtesy client)
    u32 courtesy = 0;     // status: courtesy
};

// server-side kernel nfsd statistics: /proc/net/rpc/nfsd (global,
// cumulative) + pool_stats + the v4 client list. Deliberately has no
// per-export byte counters — the kernel does not expose them.
struct NfsRecord
{
    u32 present = 0;  // 1 when /proc/net/rpc/nfsd was readable (nfsd loaded)

    // "th" line
    u32 threads = 0;
    u64 full_cnt = 0;
    u32 th_hist[10]{};  // milli-percent of time 0..9 threads were busy

    // "rc" line — reply cache
    u64 rc_hits = 0, rc_misses = 0, rc_nocache = 0;

    // "fh" line — filehandle lookups
    u64 fh_stale = 0, fh_lookups = 0, fh_anon = 0;
    u64 fh_dir_nocache = 0, fh_file_nocache = 0;

    // "io" line — read/write operation counts (not bytes)
    u64 io_read = 0, io_write = 0;

    // "rpc" line — call/error counters
    u64 rpc_calls = 0, rpc_badcalls = 0, rpc_badfmt = 0;
    u64 rpc_badauth = 0, rpc_badclnt = 0;

    // summed from "proc3" / "proc4ops" lines
    u64 v3_calls = 0, v4_calls = 0;

    std::vector<NfsPool> pools;
    std::vector<NfsClient> clients;
};

struct CpuRecord
{
    u64 cpu[8]{};
    float load1 = 0, load5 = 0, load15 = 0;
    u16 procs_running = 0, procs_blocked = 0;
    u64 uptime = 0;
};

struct RamRecord
{
    u64 total = 0, avail = 0, buffers = 0, cached = 0;
    u64 swap_total = 0, swap_free = 0;
};

struct NetRecord
{
    std::vector<NetDev> devices;
};

struct DiskRecord
{
    std::vector<DiskDev> devices;
};

struct TempRecord
{
    std::vector<Temp> sensors;
};

struct ZfsRecord
{
    std::vector<Pool> pools;
};

struct ProcRecord
{
    std::vector<Proc> procs;
};

using RecordData =
    std::variant<CpuRecord, RamRecord, NetRecord, DiskRecord, TempRecord,
                 ZfsRecord, ProcRecord, NfsRecord>;

struct TypedSample
{
    SampleType type = SampleType::cpu;
    u64 ts = 0;
    RecordData data;
};

// copy a string into a fixed char field, always NUL-terminated, truncating
template <std::size_t N>
void copy_field(char (&dst)[N], std::string_view src)
{
    const std::size_t n = std::min(src.size(), N - 1);
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

template <std::size_t N>
std::string_view field(const char (&src)[N])
{
    return std::string_view{src, strnlen(src, N)};
}

// Encode one record: header + type data + zero padding to a 16-byte
// multiple. `length` in the returned string is the aligned total.
std::string encode_record(const TypedSample &s);

// Decode the record starting at `pos`; advances `pos` past it.
// Returns false on corrupt/truncated input. Unknown-but-valid record
// types are skipped and leave `out` empty (forward compatibility).
bool decode_record(std::string_view buf, std::size_t &pos,
                   std::optional<TypedSample> &out);

// JSON: {"type":"cpu","ts":...,"data":{...}}
void json_escape(std::string &out, std::string_view s);
void sample_to_json(std::string &out, const TypedSample &s);

}  // namespace nasmon
