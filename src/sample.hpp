// nasmon — sample.hpp
//
// v3 on-disk / wire model: one record = one sample of one series.
// A series is identified by (type, entity, source), e.g.
//   temp:sda:hwmon   temp:sda:smart   io:sda:procfs
//   net:eno1:procfs  zfs:tank:zpool   smart_temp:sda:smart
//   smart_health:sda:smart             (system kinds have no entity:
//                                       cpu, ram, proc, nfs)
//
// Collectors split what they observe into per-entity records; within one
// record the fields of that entity+kind stay bundled (io carries rd/wr/
// io_ticks deltas together, zfs carries size/alloc/frag/cap/health).
// Cumulative-counter kinds store the DELTA since the previous record in
// both memory and files; the raw counters stay in the collector so a rate
// can be computed as delta / Δts at display time. The very first pass
// after a start only establishes the baseline and emits nothing.
//
// File layout:
//   16-byte header:  u32 magic ('NMON') | u32 version | u64 reserved(0)
//   records:         u32 magic ('NREC') | u32 length | u16 type
//                    | u8 source | u8 reserved | u64 ts | payload | padding
//
// Entity-kind payloads start with a fixed 32-byte entity name field.
// `length` is the total record size and always a multiple of 16, so every
// record starts 16-byte aligned. Unknown types are skipped by their
// length, making the format extensible without breaking readers.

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
using i64 = std::int64_t;

constexpr u32 format_version = 3;
constexpr u32 file_magic = 0x4E4F4D4E;    // "NMON"
constexpr u32 record_magic = 0x4E524543;  // "NREC"
constexpr std::size_t file_header_size = 16;
constexpr std::size_t record_header_size = 20;
constexpr std::size_t record_alignment = 16;
constexpr std::size_t entity_field_size = 32;

enum class SampleType : u16
{
    cpu = 1,
    ram = 2,
    net = 3,
    io = 4,
    temp = 5,
    zfs = 6,
    proc = 7,
    nfs = 8,
    smart_temp = 9,
    smart_health = 10,
    machine = 11,
};

// where a record came from; `temp` and `smart_temp` for the same entity
// are deduplicated at query time with hwmon winning over smart
enum class Source : u8
{
    procfs = 0,
    hwmon = 1,
    smart = 2,
    zpool = 3,
    machined = 4,
};

const char *type_name(SampleType t);
const char *source_name(Source s);
std::optional<SampleType> type_from_name(std::string_view name);

// ---------------------------------------------------------------------------
// per-kind payloads (single entity; entity name lives in TypedSample)
// ---------------------------------------------------------------------------

struct NetDev
{
    u64 rx_delta = 0, tx_delta = 0;  // bytes since the previous record
};

struct IoDev
{
    u64 rd_delta = 0, wr_delta = 0;  // 512-byte sectors since previous
    u64 io_ticks_ms_delta = 0;       // ms doing I/O since previous
};

struct Temp
{
    i32 mcelsius = 0;
};

struct Pool
{
    u64 size = 0, alloc = 0;
    u32 frag_pct = 0, cap_pct = 0;
    char health[16];
};

struct SmartTemp
{
    i32 mcelsius = 0;
};

// one disk's health summary from one smartctl call; unavailable fields
// stay -1 (u8 status: 0 = unknown, 1 = PASSED, 2 = FAILED)
struct SmartHealth
{
    u8 status = 0;
    i64 power_on_hours = -1;
    i64 reallocated = -1;   // Reallocated_Sector_Ct raw
    i64 pending = -1;       // Current_Pending_Sector raw
    i64 uncorrectable = -1; // Offline_Uncorrectable / NVMe media_errors
    i64 media_errors = -1;  // NVMe media_errors
    i64 start_stop = -1;    // Start_Stop_Count raw
    i32 wear_pct = -1;      // NVMe percentage_used
    i32 spare_pct = -1;     // NVMe available_spare percent
};

// one systemd-machined machine (container or VM); the `.host` pseudo machine
// is not recorded. `state` is opening/running/closing (systemd does not
// consider it stable API), `klass` is container or vm, `leader` is the host
// PID defining the machine's lifetime, `started` is the registration time in
// unix seconds (0 when unknown)
struct MachineRecord
{
    char state[16];
    char klass[16];
    u32 leader = 0;
    u32 reserved = 0;
    u64 started = 0;
};

struct Proc
{
    char comm[16];
    u32 pid = 0;
    u64 rss = 0;
    float cpu_pct = 0;
};

struct NfsPool
{
    u32 pool = 0;
    u64 arrived = 0;   // deltas since the previous record
    u64 enqueued = 0;
    u64 woken = 0;
    u64 timedout = 0;
};

struct NfsClient
{
    char addr[48];
    char name[64];
    u32 minor = 0;
    u64 last_renew = 0;
    u32 courtesy = 0;
};

// kernel nfsd statistics: counter fields hold DELTAS since the previous
// record (collector keeps the raw cumulative values); threads/th_hist and
// the client list are instantaneous
struct NfsRecord
{
    u32 present = 0;

    u32 threads = 0;
    u64 full_cnt = 0;      // delta
    u32 th_hist[10]{};

    u64 rc_hits = 0, rc_misses = 0, rc_nocache = 0;
    u64 fh_stale = 0, fh_lookups = 0, fh_anon = 0;
    u64 fh_dir_nocache = 0, fh_file_nocache = 0;
    u64 io_read = 0, io_write = 0;
    u64 rpc_calls = 0, rpc_badcalls = 0, rpc_badfmt = 0;
    u64 rpc_badauth = 0, rpc_badclnt = 0;
    u64 v3_calls = 0, v4_calls = 0;

    std::vector<NfsPool> pools;
    std::vector<NfsClient> clients;
};

// busy_pct is already computed by the collector from the jiffies delta;
// the raw per-cpu jiffies are not stored
struct CpuRecord
{
    float busy_pct = 0;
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
    NetDev d;
};

struct IoRecord
{
    IoDev d;
};

struct TempRecord
{
    Temp t;
};

struct ZfsRecord
{
    Pool p;
};

struct ProcRecord
{
    std::vector<Proc> procs;
};

struct SmartTempRecord
{
    SmartTemp t;
};

using RecordData =
    std::variant<CpuRecord, RamRecord, NetRecord, IoRecord, TempRecord,
                 ZfsRecord, ProcRecord, NfsRecord, SmartTempRecord,
                 SmartHealth, MachineRecord>;

struct TypedSample
{
    SampleType type = SampleType::cpu;
    Source source = Source::procfs;
    u64 ts = 0;
    std::string entity;  // empty for the system kinds (cpu/ram/proc/nfs)
    std::string display;  // pretty name (bay slot etc.); registry only,
                          // never written to disk
    RecordData data;

    // stable series identity: "io:sda:procfs", "temp:sda:hwmon", "cpu"
    std::string series_key() const;
};

// kinds that carry one record per entity
bool has_entity(SampleType t);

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

// Encode one record: header + payload (+ entity field) + zero padding to
// a 16-byte multiple. `length` in the returned string is the aligned total.
std::string encode_record(const TypedSample &s);

// Decode the record starting at `pos`; advances `pos` past it.
// Returns false on corrupt/truncated input. Unknown-but-valid record
// types are skipped and leave `out` empty (forward compatibility).
bool decode_record(std::string_view buf, std::size_t &pos,
                   std::optional<TypedSample> &out);

// JSON: {"type":"io","entity":"sda","source":"procfs","ts":...,"data":{...}}
void json_escape(std::string &out, std::string_view s);
void sample_to_json(std::string &out, const TypedSample &s);

}  // namespace nasmon
