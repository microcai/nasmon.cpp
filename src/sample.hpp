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
                 ZfsRecord, ProcRecord>;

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
