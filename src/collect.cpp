// nasmon — collect.cpp : procfs/sysfs scraping + zpool/smartctl fallback
#include "collect.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <format>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/connect_pipe.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/readable_pipe.hpp>
#include <boost/asio/writable_pipe.hpp>
#include <boost/cobalt.hpp>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

namespace {

// ---------------------------------------------------------------------------
// small file/str helpers
// ---------------------------------------------------------------------------

bool read_file(const std::string &path, std::string &out)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char buf[4096];
    ssize_t n;
    out.clear();
    while ((n = ::read(fd, buf, sizeof(buf))) > 0)
        out.append(buf, static_cast<std::size_t>(n));
    ::close(fd);
    return n == 0;
}

std::vector<std::string_view> split_ws(std::string_view line)
{
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos < line.size())
    {
        while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos])))
            ++pos;
        const auto start = pos;
        while (pos < line.size() && !std::isspace(static_cast<unsigned char>(line[pos])))
            ++pos;
        if (pos > start)
            out.push_back(line.substr(start, pos - start));
    }
    return out;
}

std::vector<std::string_view> split_lines(std::string_view text)
{
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        const auto nl = text.find('\n', pos);
        const auto end = nl == std::string_view::npos ? text.size() : nl;
        if (end > pos)
            out.push_back(text.substr(pos, end - pos));
        if (nl == std::string_view::npos)
            break;
        pos = nl + 1;
    }
    return out;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.remove_suffix(1);
    return s;
}

bool parse_u64(std::string_view s, u64 &out)
{
    u64 v = 0;
    if (s.empty())
        return false;
    for (const char c : s)
    {
        if (!std::isdigit(static_cast<unsigned char>(c)))
            return false;
        v = v * 10 + static_cast<u64>(c - '0');
    }
    out = v;
    return true;
}

bool parse_f64(std::string_view s, double &out)
{
    char buf[64];
    if (s.empty() || s.size() >= sizeof(buf))
        return false;
    std::memcpy(buf, s.data(), s.size());
    buf[s.size()] = '\0';
    char *end = nullptr;
    const double v = std::strtod(buf, &end);
    if (end != buf + s.size())
        return false;
    out = v;
    return true;
}

std::vector<std::string> list_dir(const std::string &path)
{
    std::vector<std::string> out;
    DIR *d = ::opendir(path.c_str());
    if (d == nullptr)
        return out;
    while (const dirent *e = ::readdir(d))
        if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0)
            out.push_back(e->d_name);
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::string basename_of(std::string_view path)
{
    const auto p = path.find_last_of('/');
    return std::string(p == std::string_view::npos ? path : path.substr(p + 1));
}

// disk-bay mapping from udev: /dev/disk/by-bay/exp-0-disk-1 -> ../../sda
// gives "sda" -> "exp-0-disk-1" so temperatures can be shown per bay slot
std::map<std::string, std::string> read_bay_map()
{
    std::map<std::string, std::string> out;
    for (const auto &e : list_dir("/dev/disk/by-bay"))
    {
        if (e.find("-part") != std::string::npos)
            continue;
        char buf[256];
        const ssize_t n =
            ::readlink(("/dev/disk/by-bay/" + e).c_str(), buf, sizeof(buf) - 1);
        if (n <= 0)
            continue;
        buf[n] = '\0';
        const std::string disk = basename_of(buf);
        if (disk.starts_with("sd"))
            out[disk] = e;
    }
    return out;
}

u32 pid_of(std::string_view name)
{
    u64 v = 0;
    if (!parse_u64(name, v) || v == 0 || v > 0xFFFFFFF)
        return 0;
    return static_cast<u32>(v);
}

// async fork/exec with output capture; never a shell. The pipe read and
// the child reaping are co_awaited on the shared cobalt loop, so a slow
// smartctl/zpool never stalls HTTP clients or the sampling timer.
struct exec_result
{
    int exit_code = -1;
    std::string out;
};

cobalt::task<exec_result> exec_capture(std::vector<std::string> args)
{
    const auto ex = co_await cobalt::this_coro::executor;

    asio::readable_pipe read_end(ex);
    asio::writable_pipe write_end(ex);
    boost::system::error_code pec;
    asio::connect_pipe(read_end, write_end, pec);
    if (pec)
        co_return exec_result{-1, "pipe2 failed: " + pec.message()};

    const pid_t pid = ::fork();
    if (pid < 0)
    {
        read_end.close();
        write_end.close();
        co_return exec_result{-1, "fork failed"};
    }
    if (pid == 0)
    {
        const int wfd = write_end.native_handle();
        ::dup2(wfd, STDOUT_FILENO);
        ::dup2(wfd, STDERR_FILENO);
        // close everything >= 3 so the child never inherits our sockets,
        // data-file fd or the io_uring instance; stdout/stderr (0/1/2)
        // are already in place
        ::close_range(3, ~0U, 0);
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (auto &a : args)
            argv.push_back(const_cast<char *>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);  // execvp failed (binary not installed)
    }

    // parent: drop the write end so the read side sees EOF on child exit
    write_end.close();

    exec_result res;
    char buf[4096];
    for (;;)
    {
        auto [ec, n] = co_await read_end.async_read_some(
            asio::buffer(buf), asio::as_tuple(cobalt::use_op));
        if (ec || n == 0)
            break;
        res.out.append(buf, static_cast<std::size_t>(n));
    }
    read_end.close();

    // reap without blocking: pidfd becomes readable when the child exits
    int status = 0;
#ifdef SYS_pidfd_open
    if (const int pfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
        pfd >= 0)
    {
        asio::posix::stream_descriptor pd(ex, pfd);
        (void)co_await pd.async_wait(asio::posix::descriptor_base::wait_read,
                                     asio::as_tuple(cobalt::use_op));
    }
#endif
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    co_return res;
}

// smartctl temperature fallback, ~0.1-1s per disk, co_awaited
cobalt::task<std::optional<i32>> query_smart_temp(std::string dev, bool nvme,
                                                  bool &failed_logged)
{
    auto r = co_await exec_capture({"smartctl", "-A", std::move(dev)});
    if (r.exit_code != 0)
    {
        if (r.exit_code == 127 && !failed_logged)
        {
            std::cerr << "nasmon: smartctl not available, "
                         "no disk temp fallback\n";
            failed_logged = true;
        }
        co_return std::nullopt;
    }
    // SATA: attribute 194 raw value (f[9]) — the VALUE column (f[3])
    // is a normalized score, NOT a temperature
    // NVMe: "Temperature: <n> Celsius"
    for (const auto line : split_lines(r.out))
    {
        const auto f = split_ws(line);
        if (!nvme && f.size() >= 10 && f[0] == "194")
        {
            u64 t = 0;
            if (parse_u64(f[9], t) && t > 0 && t <= 100)
                co_return static_cast<i32>(t * 1000);
            co_return std::nullopt;
        }
        if (nvme && f.size() >= 2 && f[0] == "Temperature:")
        {
            u64 t = 0;
            if (parse_u64(f[1], t) && t > 0 && t <= 100)
                co_return static_cast<i32>(t * 1000);
            co_return std::nullopt;
        }
    }
    co_return std::nullopt;
}

cobalt::task<std::vector<Pool>> query_pools(bool &failed_logged)
{
    std::vector<Pool> out;
    auto r = co_await exec_capture({"zpool", "list", "-p", "-H", "-o",
                                    "name,size,alloc,free,frag,cap,health"});
    if (r.exit_code == 127 && !failed_logged)
    {
        std::cerr << "nasmon: zpool not available, ZFS stats disabled\n";
        failed_logged = true;
    }
    if (r.exit_code != 0)
        co_return out;
    for (const auto line : split_lines(r.out))
    {
        const auto f = split_ws(line);
        if (f.size() < 7)
            continue;
        Pool p{};
        copy_field(p.name, f[0]);
        (void)parse_u64(f[1], p.size);
        (void)parse_u64(f[2], p.alloc);
        const auto pct = [](std::string_view v) {
            if (!v.empty() && v.back() == '%')
                v.remove_suffix(1);
            u64 x = 0;
            return parse_u64(v, x) ? static_cast<u32>(std::min<u64>(x, 100)) : 0;
        };
        p.frag_pct = pct(f[4]);
        p.cap_pct = pct(f[5]);
        copy_field(p.health, f[6]);
        out.push_back(p);
    }
    co_return out;
}

// ---------------------------------------------------------------------------
// procfs scrapers
// ---------------------------------------------------------------------------

void read_cpu_stat(CpuRecord &s)
{
    std::string text;
    if (!read_file("/proc/stat", text))
        return;
    for (const auto line : split_lines(text))
    {
        const auto f = split_ws(line);
        if (f.empty())
            continue;
        if (f[0] == "cpu" && f.size() >= 2)
        {
            int i = 0;
            for (std::size_t k = 1; k < f.size() && i < 8; ++k, ++i)
                (void)parse_u64(f[k], s.cpu[i]);
        }
        else if (f[0] == "procs_running" && f.size() >= 2)
        {
            u64 v = 0;
            if (parse_u64(f[1], v))
                s.procs_running = static_cast<u16>(std::min<u64>(v, 0xFFFF));
        }
        else if (f[0] == "procs_blocked" && f.size() >= 2)
        {
            u64 v = 0;
            if (parse_u64(f[1], v))
                s.procs_blocked = static_cast<u16>(std::min<u64>(v, 0xFFFF));
        }
    }
}

void read_meminfo(RamRecord &s)
{
    std::string text;
    if (!read_file("/proc/meminfo", text))
        return;
    for (const auto line : split_lines(text))
    {
        const auto colon = line.find(':');
        if (colon == std::string_view::npos)
            continue;
        const auto key = trim(line.substr(0, colon));
        const auto f = split_ws(line.substr(colon + 1));
        u64 kb = 0;
        if (f.empty() || !parse_u64(f[0], kb))
            continue;
        const u64 bytes = kb * 1024;
        if (key == "MemTotal") s.total = bytes;
        else if (key == "MemAvailable") s.avail = bytes;
        else if (key == "Buffers") s.buffers = bytes;
        else if (key == "Cached") s.cached = bytes;
        else if (key == "SwapTotal") s.swap_total = bytes;
        else if (key == "SwapFree") s.swap_free = bytes;
    }
}

void read_load_uptime(CpuRecord &s)
{
    if (std::string t; read_file("/proc/loadavg", t))
    {
        const auto f = split_ws(t);
        double v = 0;
        if (f.size() >= 1 && parse_f64(f[0], v)) s.load1 = static_cast<float>(v);
        if (f.size() >= 2 && parse_f64(f[1], v)) s.load5 = static_cast<float>(v);
        if (f.size() >= 3 && parse_f64(f[2], v)) s.load15 = static_cast<float>(v);
    }
    if (std::string t; read_file("/proc/uptime", t))
    {
        const auto f = split_ws(t);
        double v = 0;
        if (!f.empty() && parse_f64(f[0], v))
            s.uptime = static_cast<u64>(v);
    }
}

void read_net_dev(NetRecord &s)
{
    std::string text;
    if (!read_file("/proc/net/dev", text))
        return;
    for (const auto line : split_lines(text))
    {
        const auto colon = line.find(':');
        if (colon == std::string_view::npos)
            continue;
        const auto name = trim(line.substr(0, colon));
        if (name == "lo")
            continue;
        const auto f = split_ws(line.substr(colon + 1));
        u64 rx = 0, tx = 0;
        // bytes packets errs drop fifo frame compressed multicast | same for tx
        if (f.size() >= 9 && parse_u64(f[0], rx) && parse_u64(f[8], tx))
        {
            NetDev e{};
            copy_field(e.name, name);
            e.rx = rx;
            e.tx = tx;
            s.devices.push_back(e);
        }
    }
}

bool is_physical_disk_name(std::string_view n)
{
    // whole disks only: sdX, nvmeXnY, mdN — skip partitions (sda1,
    // nvme0n1p2) and junk (loop*, ram*, dm-*, zram*)
    if (n.starts_with("loop") || n.starts_with("ram") || n.starts_with("dm-") ||
        n.starts_with("sr") || n.starts_with("zram"))
        return false;
    const auto all_digits = [](std::string_view s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
                   return std::isdigit(static_cast<unsigned char>(c));
               });
    };
    if (n.starts_with("sd") || n.starts_with("vd") || n.starts_with("hd"))
        return n.size() == 3 && std::isalpha(static_cast<unsigned char>(n[2]));
    if (n.starts_with("md"))
        return all_digits(n.substr(2));
    if (n.starts_with("nvme"))
    {
        const auto n_pos = n.find('n');
        return n_pos != std::string_view::npos &&
               all_digits(n.substr(4, n_pos - 4)) &&  // nvme<digits>
               n.find('p', n_pos) == std::string_view::npos;
    }
    return false;
}

void read_diskstats(DiskRecord &s)
{
    std::string text;
    if (!read_file("/proc/diskstats", text))
        return;
    for (const auto line : split_lines(text))
    {
        const auto f = split_ws(line);
        if (f.size() < 13 || !is_physical_disk_name(f[2]))
            continue;
        DiskDev e{};
        copy_field(e.name, f[2]);
        // ... reads_completed reads_merged sectors_read ms_reading
        //     writes_completed writes_merged sectors_written ms_writing
        //     ios_in_progress ms_doing_io weighted_ms
        (void)parse_u64(f[5], e.rd_sec);
        (void)parse_u64(f[9], e.wr_sec);
        (void)parse_u64(f[12], e.io_ticks_ms);
        s.devices.push_back(e);
    }
}

// ---------------------------------------------------------------------------
// temperatures
// ---------------------------------------------------------------------------

// scan /sys/class/hwmon; returns disk names (sdX) whose temperature hwmon
// already covers (e.g. the drivetemp module), so smartctl can skip them
void read_hwmon_temps(TempRecord &s, std::set<std::string> &covered_disks,
                      const std::map<std::string, std::string> &bays)
{
    for (const auto &hw : list_dir("/sys/class/hwmon"))
    {
        const std::string base = "/sys/class/hwmon/" + hw;
        std::string chip;
        if (!read_file(base + "/name", chip))
            continue;
        chip = std::string(trim(chip));
        if (chip.empty())
            continue;

        // device identity (nvme0, sda, ...) via the hwmonN/device symlink
        std::string devname;
        {
            char buf[256];
            const ssize_t n = ::readlink((base + "/device").c_str(), buf, sizeof(buf) - 1);
            if (n > 0)
            {
                buf[n] = '\0';
                devname = basename_of(buf);
            }
        }
        const bool useful_dev =
            devname.starts_with("nvme") || devname.starts_with("sd");

        for (const auto &t : list_dir(base))
        {
            if (!t.starts_with("temp") || !t.ends_with("_input"))
                continue;
            std::string mv;
            if (!read_file(base + "/" + t, mv))
                continue;
            u64 v = 0;
            if (!parse_u64(trim(mv), v))
                continue;
            if (v == 0 || v > 150000)  // dead/invalid sensor reads
                continue;

            std::string label = chip;
            if (useful_dev)
                label += " " + devname;
            std::string lbl_file =
                t.substr(0, t.size() - strlen("_input")) + "_label";
            if (std::string sl; read_file(base + "/" + lbl_file, sl))
                if (const auto l = trim(sl); !l.empty())
                    label += " " + std::string(l);

            // drivetemp's sensor label carries the sdX name
            std::string bay;
            for (const auto &word : split_ws(label))
                if (word.starts_with("sd") && word.size() == 3)
                {
                    covered_disks.insert(std::string(word));
                    if (const auto it = bays.find(std::string(word)); it != bays.end())
                        bay = it->second;
                }
            if (!bay.empty())
                label = bay + " " + label;

            Temp e{};
            copy_field(e.label, label);
            e.mcelsius = static_cast<i32>(v);
            s.sensors.push_back(e);
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------

namespace {

// canonical temperature display order:
//   0 = NVMe (nvme<N>), 1 = bay disk (exp-0-disk-N ...), 2 = other disks
//   (sdX), 3 = board/CPU sensors (k10temp, nct6779, ...)
// each group sorted by the trailing/inner number (nvme2 < nvme10),
// then lexicographically
std::tuple<int, u64, std::string_view> temp_sort_key(std::string_view label)
{
    const auto digits_after = [&](std::string_view prefix, std::size_t from) {
        std::size_t i = from;
        while (i < label.size() && std::isdigit(static_cast<unsigned char>(label[i])))
            ++i;
        u64 v = 0;
        (void)parse_u64(label.substr(from, i - from), v);
        return v;
    };
    if (label.starts_with("nvme") && label.size() > 4)
        return {0, digits_after("", 4), label};
    if (const auto p = label.find("disk-"); p != std::string_view::npos)
    {
        std::size_t d = p + 5;
        if (d < label.size() && std::isdigit(static_cast<unsigned char>(label[d])))
            return {1, digits_after("", d), label};
    }
    if (label.starts_with("sd") && label.size() == 3)
        return {2, 0, label};
    return {3, 0, label};
}

// ---------------------------------------------------------------------------
// NFS server (kernel nfsd) — all procfs, no fork needed
// ---------------------------------------------------------------------------

std::string_view unquote(std::string_view s)
{
    s = trim(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        s = s.substr(1, s.size() - 2);
    return s;
}

// /proc/net/rpc/nfsd: one line per statistics group, whitespace fields.
// See the kernel's knfsd-stats doc for the field order.
void read_nfsd_stats(NfsRecord &rec)
{
    std::string text;
    if (!read_file("/proc/net/rpc/nfsd", text))
        return;  // nfsd module not loaded
    rec.present = 1;

    for (const auto line : split_lines(text))
    {
        const auto f = split_ws(line);
        if (f.empty())
            continue;
        const auto u = [&](std::size_t i) -> u64 {
            u64 v = 0;
            if (i < f.size())
                (void)parse_u64(f[i], v);
            return v;
        };
        const auto key = f[0];
        if (key == "rc" && f.size() >= 4)
        {
            rec.rc_hits = u(1);
            rec.rc_misses = u(2);
            rec.rc_nocache = u(3);
        }
        else if (key == "fh" && f.size() >= 6)
        {
            rec.fh_stale = u(1);
            rec.fh_lookups = u(2);
            rec.fh_anon = u(3);
            rec.fh_dir_nocache = u(4);
            rec.fh_file_nocache = u(5);
        }
        else if (key == "io" && f.size() >= 3)
        {
            // operation counts, not bytes: /proc/net/rpc/nfsd has no bytes
            rec.io_read = u(1);
            rec.io_write = u(2);
        }
        else if (key == "th" && f.size() >= 3)
        {
            rec.threads = static_cast<u32>(std::min<u64>(u(1), 0xFFFFFFFF));
            rec.full_cnt = u(2);
            // remaining fields: percent of time 0..9 threads were busy
            for (std::size_t i = 3; i < f.size() && i - 3 < 10; ++i)
            {
                double pct = 0;
                if (parse_f64(f[i], pct))
                    rec.th_hist[i - 3] = static_cast<u32>(
                        std::min(pct * 1000.0, 4294967295.0));
            }
        }
        else if (key == "rpc" && f.size() >= 6)
        {
            rec.rpc_calls = u(1);
            rec.rpc_badcalls = u(2);
            rec.rpc_badfmt = u(3);
            rec.rpc_badauth = u(4);
            rec.rpc_badclnt = u(5);
        }
        else if (key == "proc3")  // f[1] is the procedure count, not a stat
        {
            for (std::size_t i = 2; i < f.size(); ++i)
                rec.v3_calls += u(i);
        }
        else if (key == "proc4ops")  // f[1] is the operation count, not a stat
        {
            for (std::size_t i = 2; i < f.size(); ++i)
                rec.v4_calls += u(i);
        }
    }
}

// /proc/fs/nfsd/pool_stats: first line is a '#' header naming the columns,
// so map by name instead of trusting a fixed order across kernel versions.
void read_pool_stats(NfsRecord &rec)
{
    std::string text;
    if (!read_file("/proc/fs/nfsd/pool_stats", text))
        return;

    std::map<std::string, std::size_t> col;
    for (const auto raw : split_lines(text))
    {
        std::string_view line = trim(raw);
        if (line.empty())
            continue;
        if (line.front() == '#')
        {
            line.remove_prefix(1);
            const auto h = split_ws(line);
            for (std::size_t i = 0; i < h.size(); ++i)
                col[std::string(h[i])] = i;
            continue;
        }
        if (col.empty())
            continue;
        const auto f = split_ws(line);
        const auto at = [&](std::string_view name) -> u64 {
            const auto it = col.find(std::string(name));
            if (it == col.end() || it->second >= f.size())
                return 0;
            u64 v = 0;
            (void)parse_u64(f[it->second], v);
            return v;
        };
        NfsPool p;
        p.pool = static_cast<u32>(std::min<u64>(at("pool"), 0xFFFFFFFF));
        p.arrived = at("packets-arrived");
        p.enqueued = at("sockets-enqueued");
        p.woken = at("threads-woken");
        p.timedout = at("threads-timedout");
        rec.pools.push_back(p);
    }
}

// /proc/fs/nfsd/clients/<id>/info: YAML-ish "key: value" lines
void read_nfs_clients(NfsRecord &rec)
{
    constexpr std::size_t max_clients = 256;
    for (const auto &id : list_dir("/proc/fs/nfsd/clients"))
    {
        if (rec.clients.size() >= max_clients)
            break;
        std::string info;
        if (!read_file("/proc/fs/nfsd/clients/" + id + "/info", info))
            continue;

        NfsClient c{};
        for (const auto raw : split_lines(info))
        {
            const auto line = trim(raw);
            const auto colon = line.find(':');
            if (colon == std::string_view::npos)
                continue;
            const auto key = trim(line.substr(0, colon));
            const auto val = trim(line.substr(colon + 1));
            if (key == "address")
                copy_field(c.addr, unquote(val));
            else if (key == "name")
                copy_field(c.name, unquote(val));
            else if (key == "minor version")
            {
                u64 v = 0;
                if (parse_u64(val, v))
                    c.minor = static_cast<u32>(std::min<u64>(v, 0xFFFFFFFF));
            }
            else if (key == "seconds from last renew")
            {
                u64 v = 0;
                if (parse_u64(val, v))
                    c.last_renew = v;
            }
            else if (key == "status" && val == "courtesy")
                c.courtesy = 1;
        }
        if (c.addr[0] == '\0' && c.name[0] == '\0')
            continue;  // skip malformed/partial info
        rec.clients.push_back(c);
    }
}

}  // namespace

std::vector<TypedSample> collector::collect_fast()
{
    const u64 now = static_cast<u64>(::time(nullptr));

    CpuRecord cpu;
    read_cpu_stat(cpu);
    read_load_uptime(cpu);

    RamRecord ram;
    read_meminfo(ram);

    NetRecord net;
    read_net_dev(net);

    DiskRecord disk;
    read_diskstats(disk);

    std::vector<TypedSample> out;
    out.reserve(4);
    out.push_back(TypedSample{SampleType::cpu, now, std::move(cpu)});
    out.push_back(TypedSample{SampleType::ram, now, std::move(ram)});
    out.push_back(TypedSample{SampleType::net, now, std::move(net)});
    out.push_back(TypedSample{SampleType::disk, now, std::move(disk)});
    return out;
}

TypedSample collector::collect_proc()
{
    const u64 now = static_cast<u64>(::time(nullptr));

    // process top-N: cpu% = delta_jiffies / (hz * dt) against the previous
    // pass; raw totals are kept in prev_proc_cpu_
    const double dt = prev_ts_ > 0 ? static_cast<double>(now) - prev_ts_ : 0.0;
    const long hz = ::sysconf(_SC_CLK_TCK);

    struct proc_row
    {
        u32 pid = 0;
        u64 cpu_delta = 0;
        u64 rss = 0;
        u64 cpu_total = 0;
        std::string comm;
    };
    std::vector<proc_row> rows;
    std::unordered_map<u32, u64> next_prev;
    u64 kernel_delta = 0;

    for (const auto &d : list_dir("/proc"))
    {
        const u32 pid = pid_of(d);
        if (pid == 0)
            continue;

        std::string stat;
        if (!read_file("/proc/" + d + "/stat", stat))
            continue;
        // comm may contain spaces and parens: split after the last ')'
        const auto lp = stat.find('(');
        const auto rp = stat.rfind(')');
        if (lp == std::string::npos || rp == std::string::npos || rp < lp)
            continue;
        // keep the fields string alive: split_ws returns views into it
        const std::string fields_str = stat.substr(rp + 1);
        const auto f = split_ws(fields_str);
        // f[0]=state, utime=field14=>f[11], stime=field15=>f[12], ppid=f[1]
        if (f.size() <= 12)
            continue;
        u64 ut = 0, st = 0, ppid = 0, flags = 0;
        if (!parse_u64(f[11], ut) || !parse_u64(f[12], st))
            continue;
        (void)parse_u64(f[1], ppid);
        (void)parse_u64(f[6], flags);  // field 9: process flags (PF_KTHREAD)

        const u64 total = ut + st;
        const auto it = prev_proc_cpu_.find(pid);
        const u64 delta = (it != prev_proc_cpu_.end() && total > it->second)
                              ? total - it->second
                              : 0;
        next_prev[pid] = total;

        // All kernel threads (PF_KTHREAD) are aggregated into one
        // synthetic "[内核]" row so their cpu is visible without flooding
        // the top-N list. ppid==2 is kept as a fallback for old kernels
        // that are viewed through a different pid namespace.
        constexpr u64 pf_kthread = 0x00200000ULL;
        if ((flags & pf_kthread) != 0 || ppid == 2 || pid == 2)
        {
            kernel_delta += delta;
            continue;
        }

        proc_row row;
        row.pid = pid;
        row.comm = stat.substr(lp + 1, rp - lp - 1);
        row.cpu_total = total;
        row.cpu_delta = delta;

        if (std::string statm; read_file("/proc/" + d + "/statm", statm))
        {
            const auto sf = split_ws(statm);
            u64 pages = 0;
            if (!sf.empty() && parse_u64(sf[1], pages))
                row.rss = pages * static_cast<u64>(::sysconf(_SC_PAGESIZE));
        }
        if (row.rss == 0 && row.cpu_delta == 0)
            continue;
        rows.push_back(std::move(row));
    }
    prev_proc_cpu_ = std::move(next_prev);
    prev_ts_ = static_cast<double>(now);

    if (kernel_delta > 0)
    {
        proc_row row;
        row.pid = 0;
        row.comm = "[内核]";
        row.cpu_delta = kernel_delta;
        rows.push_back(std::move(row));
    }

    // top-N: busiest first; if nothing is busy, fill with largest RSS
    std::stable_sort(rows.begin(), rows.end(),
                     [](const proc_row &a, const proc_row &b) {
                         if (a.cpu_delta != b.cpu_delta)
                             return a.cpu_delta > b.cpu_delta;
                         return a.rss > b.rss;
                     });

    ProcRecord rec;
    std::set<u32> shown;
    for (const auto &p : rows)
    {
        if (static_cast<int>(rec.procs.size()) >= cfg_.top_n)
            break;
        if (p.cpu_delta == 0)
            break;
        Proc e{};
        copy_field(e.comm, p.comm);
        e.pid = p.pid;
        e.rss = p.rss;
        e.cpu_pct = static_cast<float>(
            dt > 0 ? 100.0 * static_cast<double>(p.cpu_delta) / static_cast<double>(hz) / dt
                   : 0.0);
        rec.procs.push_back(e);
        shown.insert(p.pid);
    }
    if (static_cast<int>(rec.procs.size()) < cfg_.top_n)
    {
        std::stable_sort(rows.begin(), rows.end(),
                         [](const proc_row &a, const proc_row &b) { return a.rss > b.rss; });
        for (const auto &p : rows)
        {
            if (static_cast<int>(rec.procs.size()) >= cfg_.top_n)
                break;
            if (shown.contains(p.pid))
                continue;
            Proc e{};
            copy_field(e.comm, p.comm);
            e.pid = p.pid;
            e.rss = p.rss;
            e.cpu_pct = 0;
            rec.procs.push_back(e);
            shown.insert(p.pid);
        }
    }

    return TypedSample{SampleType::proc, now, std::move(rec)};
}

TypedSample collector::collect_nfs()
{
    const u64 now = static_cast<u64>(::time(nullptr));

    NfsRecord rec;
    read_nfsd_stats(rec);
    if (rec.present)  // no point probing nfsd's own fs when it is not loaded
    {
        read_pool_stats(rec);
        read_nfs_clients(rec);
    }

    return TypedSample{SampleType::nfs, now, std::move(rec)};
}

cobalt::task<TypedSample> collector::collect_temp()
{
    const u64 now = static_cast<u64>(::time(nullptr));

    // hwmon first, smartctl fallback for SATA disks without drivetemp and
    // NVMe controllers without an hwmon chip
    const auto bays = read_bay_map();
    std::set<std::string> covered;
    TempRecord rec;
    read_hwmon_temps(rec, covered, bays);

    // smartctl costs ~0.1-1s per disk: refresh the cache only every
    // smart_sec seconds, serve cached values in between
    if (now - last_smart_ >= static_cast<u64>(std::max(cfg_.smart_sec, 1)))
    {
        last_smart_ = now;
        smart_temps_.clear();

        for (const auto &blk : list_dir("/sys/block"))
        {
            if (!blk.starts_with("sd") || blk.size() != 3)
                continue;
            if (covered.contains(blk))
                continue;
            if (const auto t = co_await query_smart_temp(
                    "/dev/" + blk, false, smartctl_failed_logged_))
            {
                // prefer the bay-slot name (exp-0-disk-N) so the user
                // knows which cage slot the disk lives in
                const auto it = bays.find(blk);
                smart_temps_[it != bays.end() ? it->second + " " + blk : blk] =
                    t.value();
            }
        }
        for (const auto &nv : list_dir("/sys/class/nvme"))
        {
            if (const auto t = co_await query_smart_temp(
                    "/dev/" + nv, true, smartctl_failed_logged_))
                smart_temps_[nv] = t.value();
        }
    }
    for (const auto &[disk, mc] : smart_temps_)
    {
        Temp e{};
        copy_field(e.label, disk);  // "sda" or bay name like "exp-0-disk-1 sda"
        e.mcelsius = mc;
        rec.sensors.push_back(e);
    }

    // canonical ordering so every consumer (API, dashboard) sees
    // nvme -> bay disks -> other disks -> board sensors, stable across runs
    std::sort(rec.sensors.begin(), rec.sensors.end(),
              [](const Temp &a, const Temp &b) {
                  return temp_sort_key(field(a.label)) < temp_sort_key(field(b.label));
              });

    co_return TypedSample{SampleType::temp, now, std::move(rec)};
}

cobalt::task<TypedSample> collector::collect_zfs()
{
    const u64 now = static_cast<u64>(::time(nullptr));

    ZfsRecord rec;
    rec.pools = co_await query_pools(zpool_failed_logged_);

    co_return TypedSample{SampleType::zfs, now, std::move(rec)};
}

}  // namespace nasmon
