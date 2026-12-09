// nasmon — sample.hpp
//
// One collected metrics sample and its two wire formats:
//   - binary payload: what goes into the on-disk ring files (self-made
//     format, little-endian, fixed-width fields, see encode/decode below)
//   - JSON: what the HTTP API serves to the dashboard
//
// Binary payload layout (v1). Counts are u16, everything else fixed width.
//   u32  seq
//   u64  ts                     unix seconds
//   u64  cpu[8]                 cumulative jiffies: user nice system idle
//                              iowait irq softirq steal (whole machine)
//   u64  mem_total mem_avail buffers cached swap_total swap_free   (bytes)
//   u64  uptime                 seconds
//   f32  load1 load5 load15
//   u16  procs_running procs_blocked
//   u16  n_net;  entries:  char[16] name, u64 rx, u64 tx           (bytes)
//   u16  n_disk; entries:  char[16] name, u64 rd_sec, wr_sec, io_ticks_ms
//   u16  n_pool; entries:  char[64] name, u64 size, alloc,
//                              u32 frag_pct, cap_pct, char[16] health
//   u16  n_temp; entries:  char[32] label, i32 mcelsius
//   u16  n_proc; entries:  char[16] comm, u32 pid, u64 rss, f32 cpu_pct

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace nasmon {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;

constexpr u32 format_version = 1;
constexpr u32 file_magic = 0x4E4F4D4E;  // "NMON"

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
    char label[32];
    i32 mcelsius = 0;
};

struct Proc
{
    char comm[16];
    u32 pid = 0;
    u64 rss = 0;
    float cpu_pct = 0;
};

struct Sample
{
    u32 seq = 0;
    u64 ts = 0;
    u64 cpu[8]{};
    u64 mem_total = 0, mem_avail = 0, buffers = 0, cached = 0;
    u64 swap_total = 0, swap_free = 0;
    u64 uptime = 0;
    float load1 = 0, load5 = 0, load15 = 0;
    u16 procs_running = 0, procs_blocked = 0;
    std::vector<NetDev> net;
    std::vector<DiskDev> disks;
    std::vector<Pool> pools;
    std::vector<Temp> temps;
    std::vector<Proc> procs;

    // cpu busy fraction of non-idle jiffies over the whole history,
    // i.e. "1 - idle/total" — the classic instantaneous usage figure
    float cpu_busy_pct() const
    {
        u64 total = 0, idle = 0;
        for (int i = 0; i < 8; ++i)
            total += cpu[i];
        idle = cpu[3] + cpu[4];  // idle + iowait
        if (total == 0)
            return 0;
        return std::max(0.0f, std::min(100.0f, 100.0f * (1.0f - float(idle) / float(total))));
    }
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

// ---------------------------------------------------------------------------
// binary payload encode/decode (assumes little-endian host; x86_64 NAS)
// ---------------------------------------------------------------------------

std::string encode_payload(const Sample &s);
bool decode_payload(std::string_view buf, Sample &out);

// ---------------------------------------------------------------------------
// JSON rendering (values only, caller adds envelope keys)
// ---------------------------------------------------------------------------

void json_escape(std::string &out, std::string_view s);
void sample_to_json(std::string &out, const Sample &s);

}  // namespace nasmon
