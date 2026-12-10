// nasmon — collect.cpp : procfs/sysfs scraping + smartctl/zpool exec
//
// v3: collectors emit one record per entity. Cumulative counters (cpu
// jiffies, net/io bytes, nfsd counters) are kept in the collector between
// passes and records carry the deltas; the first pass after startup only
// establishes baselines and emits nothing for counter kinds.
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
#include <sys/stat.h>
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

// leading decimal run of a field: "12,345" -> 12345, "123 (1 2 3)" -> 123
bool leading_u64(std::string_view s, u64 &out)
{
    s = trim(s);
    u64 v = 0;
    std::size_t i = 0;
    while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) ||
                            s[i] == ','))
    {
        if (std::isdigit(static_cast<unsigned char>(s[i])))
            v = v * 10 + static_cast<u64>(s[i] - '0');
        ++i;
    }
    if (i == 0)
        return false;
    out = v;
    return true;
}

bool parse_hex(std::string_view s, u64 &out)
{
    s = trim(s);
    if (s.starts_with("0x") || s.starts_with("0X"))
        s = s.substr(2);
    u64 v = 0;
    if (s.empty())
        return false;
    for (const char c : s)
    {
        if (!std::isxdigit(static_cast<unsigned char>(c)))
            return false;
        v = v * 16 + static_cast<u64>(
            std::isdigit(static_cast<unsigned char>(c))
                ? c - '0'
                : (std::tolower(static_cast<unsigned char>(c)) - 'a' + 10));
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

std::string lower_of(std::string_view s)
{
    std::string out(s);
    for (auto &c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// disk-bay mapping from udev: /dev/disk/by-bay/exp-0-disk-1 -> ../../sda
// gives "sda" -> "exp-0-disk-1" so records can carry a pretty display name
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

// ---------------------------------------------------------------------------
// smartctl: one call per disk yields the temperature and the health summary
// ---------------------------------------------------------------------------

struct smart_info
{
    std::optional<i32> temp_mc;
    SmartHealth health;
};

// `nvme` selects the SMART/health log key:value layout; SATA parses the
// attribute table by attribute name so column shifts cannot misread values
smart_info parse_smart(std::string_view out, bool nvme)
{
    smart_info si;

    const auto passed = [&](std::string_view v) {
        const auto t = trim(v);
        if (t == "PASSED" || t == "PASSED!")
            si.health.status = 1;
        else if (t == "FAILED")
            si.health.status = 2;
    };

    for (const auto line : split_lines(out))
    {
        const auto f = split_ws(line);
        if (f.empty())
            continue;
        const std::string low = lower_of(line);

        if (low.find("overall-health self-assessment test result") !=
            std::string::npos)
        {
            if (f.size() >= 2)
                passed(f.back());
            continue;
        }
        if (low.find("smart status") != std::string::npos)
        {
            if (f.size() >= 2)
                passed(f.back());
            continue;
        }

        if (nvme)
        {
            // key:value lines; smartctl renamed some keys across versions,
            // so match on a lowercase, whitespace-stripped prefix
            const auto colon = line.find(':');
            if (colon == std::string_view::npos || f.size() < 2)
                continue;
            std::string key = lower_of(line.substr(0, colon));
            std::string compact;
            for (const char c : key)
                if (!std::isspace(static_cast<unsigned char>(c)))
                    compact += c;
            const auto val = trim(line.substr(colon + 1));

            if (compact == "criticalwarning")
            {
                u64 v = 0;
                if (parse_hex(val, v))
                    si.health.status = v == 0 ? 1 : 2;
            }
            else if (compact == "temperature")
            {
                u64 t = 0;
                if (leading_u64(val, t) && t > 0 && t <= 100)
                    si.temp_mc = static_cast<i32>(t * 1000);
            }
            else if (compact == "availablespare")
            {
                u64 v = 0;
                if (leading_u64(val, v))
                    si.health.spare_pct = static_cast<i32>(std::min<u64>(v, 100));
            }
            else if (compact == "percentageused")
            {
                u64 v = 0;
                if (leading_u64(val, v))
                    si.health.wear_pct = static_cast<i32>(v);
            }
            else if (compact == "poweronhours")
            {
                u64 v = 0;
                if (leading_u64(val, v))
                    si.health.power_on_hours = static_cast<i64>(v);
            }
            else if (compact == "mediaanddataintegrityerrors" ||
                     compact == "mediaerrors")
            {
                u64 v = 0;
                if (leading_u64(val, v))
                    si.health.media_errors = static_cast<i64>(v);
            }
            continue;
        }

        // SATA attribute table rows: id + name + ... + raw value
        if (f.size() >= 10)
        {
            u64 id = 0;
            if (!parse_u64(f[0], id))
                continue;
            const std::string attr = lower_of(f[1]);
            u64 raw = 0;
            const bool have_raw = leading_u64(line.substr(
                static_cast<std::size_t>(f[9].data() - line.data())), raw);
            if (!have_raw)
                continue;
            if (attr == "reallocated_sector_ct" || id == 5)
                si.health.reallocated = static_cast<i64>(raw);
            else if (attr == "current_pending_sector" || id == 197)
                si.health.pending = static_cast<i64>(raw);
            else if (attr == "offline_uncorrectable" || id == 198)
                si.health.uncorrectable = static_cast<i64>(raw);
            else if (attr == "power_on_hours" || id == 12)
                si.health.power_on_hours = static_cast<i64>(raw);
            else if (attr == "start_stop_count" || id == 4)
                si.health.start_stop = static_cast<i64>(raw);
            else if (attr == "temperature_celsius" || id == 194)
            {
                if (raw > 0 && raw <= 100)
                    si.temp_mc = static_cast<i32>(raw * 1000);
            }
        }
    }
    return si;
}

cobalt::task<std::optional<smart_info>> query_smart(std::string dev, bool nvme,
                                                    bool &failed_logged)
{
    auto r = co_await exec_capture({"smartctl", "-A", "-H", dev});
    if (r.exit_code == 127)
    {
        if (!failed_logged)
        {
            std::cerr << "nasmon: smartctl not available, "
                         "disk temp/health disabled\n";
            failed_logged = true;
        }
        co_return std::nullopt;
    }

    // smartctl exit bits: 2 = open failed / not SMART capable,
    // 16 = usage error, 32 = system error — nothing to parse in those cases
    if (r.exit_code & (2 | 16 | 32))
        co_return std::nullopt;

    auto si = parse_smart(r.out, nvme);

    // does the parsed content say anything at all? a fully -1 record is
    // not worth storing
    const auto usable = [](const smart_info &x) {
        return x.temp_mc.has_value() || x.health.status != 0 ||
               x.health.power_on_hours >= 0 || x.health.reallocated >= 0 ||
               x.health.pending >= 0 || x.health.uncorrectable >= 0 ||
               x.health.media_errors >= 0;
    };

    // USB bridges need an explicit device type: retry once with -d sat
    if (!usable(si) && !nvme &&
        (r.out.find("Please specify device type") != std::string::npos ||
         r.out.find("Unknown USB bridge") != std::string::npos))
    {
        r = co_await exec_capture(
            {"smartctl", "-A", "-H", "-d", "sat", std::move(dev)});
        if (r.exit_code != 127 && !(r.exit_code & (2 | 16 | 32)))
            si = parse_smart(r.out, false);
    }

    // a drive that answers with no SMART content at all gets no records
    if (!usable(si))
        co_return std::nullopt;

    co_return si;
}

cobalt::task<std::vector<std::pair<std::string, Pool>>> query_pools(
    bool &failed_logged)
{
    std::vector<std::pair<std::string, Pool>> out;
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
        out.emplace_back(std::string(f[0]), p);
    }
    co_return out;
}

// ---------------------------------------------------------------------------
// procfs scrapers
// ---------------------------------------------------------------------------

// cumulative jiffies of the aggregate "cpu" line (user nice sys idle iowait
// irq softirq steal ...); the collector turns these into busy_pct via deltas
void read_cpu_jiffies(std::array<u64, 8> &out)
{
    std::string text;
    if (!read_file("/proc/stat", text))
        return;
    for (const auto line : split_lines(text))
    {
        const auto f = split_ws(line);
        if (f.size() >= 2 && f[0] == "cpu")
        {
            int i = 0;
            for (std::size_t k = 1; k < f.size() && i < 8; ++k, ++i)
                (void)parse_u64(f[k], out[i]);
            return;
        }
    }
}

void read_cpu_meta(CpuRecord &s)
{
    std::string text;
    if (!read_file("/proc/stat", text))
        return;
    for (const auto line : split_lines(text))
    {
        const auto f = split_ws(line);
        if (f.empty())
            continue;
        if (f[0] == "procs_running" && f.size() >= 2)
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

// physical NICs only: /sys/class/net/<n>/device exists exclusively for
// hardware ports, so lo/virbr0/docker0/br-*/veth*/vlan/bond slaves drop out
bool is_physical_net(std::string_view name)
{
    if (name == "lo")
        return false;
    struct stat st;
    return ::stat(("/sys/class/net/" + std::string(name) + "/device").c_str(),
                  &st) == 0;
}

// cumulative rx/tx bytes of every physical NIC, keyed by name
void read_net_dev(std::map<std::string, std::pair<u64, u64>> &out)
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
        if (!is_physical_net(name))
            continue;
        const auto f = split_ws(line.substr(colon + 1));
        u64 rx = 0, tx = 0;
        // bytes packets errs drop fifo frame compressed multicast | same for tx
        if (f.size() >= 9 && parse_u64(f[0], rx) && parse_u64(f[8], tx))
            out[std::string(name)] = {rx, tx};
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

// cumulative sector/ms counters of every physical disk, keyed by name
void read_diskstats(std::map<std::string, std::array<u64, 3>> &out)
{
    std::string text;
    if (!read_file("/proc/diskstats", text))
        return;
    for (const auto line : split_lines(text))
    {
        const auto f = split_ws(line);
        if (f.size() < 13 || !is_physical_disk_name(f[2]))
            continue;
        std::array<u64, 3> v{};
        // ... rd_sec rd ... wr_sec ... io_ticks(f[12])
        (void)parse_u64(f[5], v[0]);
        (void)parse_u64(f[9], v[1]);
        (void)parse_u64(f[12], v[2]);
        out[std::string(f[2])] = v;
    }
}

// ---------------------------------------------------------------------------
// hwmon temperatures: one record per sensor
// ---------------------------------------------------------------------------

// scan /sys/class/hwmon; disk-backed sensors are keyed by their kernel
// device name (sda, nvme0) so they dedup against the smart source; other
// chips (k10temp, nct6779, ...) keep chip[+label] as the entity
void collect_hwmon_temps(std::vector<TypedSample> &out, u64 now,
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

        // device identity (nvme0, sda, ...) so sensors dedup against the
        // smart source. drivetemp's device symlink points at the ata/usb
        // host, not the block layer, so prefer the "/block/<name>" component
        // embedded in the symlink target when present.
        std::string devname;
        {
            char buf[256];
            const ssize_t n = ::readlink((base + "/device").c_str(), buf, sizeof(buf) - 1);
            if (n > 0)
            {
                buf[n] = '\0';
                const std::string link(buf);
                if (const auto p = link.find("/block/"); p != std::string::npos)
                {
                    const auto start = p + strlen("/block/");
                    const auto end = link.find('/', start);
                    devname = link.substr(start,
                        end == std::string::npos ? std::string::npos : end - start);
                }
                if (devname.empty())
                    devname = basename_of(link);
            }
        }
        // nvme namespaces appear as nvme0n1 in the block layer; the smart
        // source keys controllers as nvme0, so strip the namespace suffix
        if (devname.starts_with("nvme"))
        {
            if (const auto pos = devname.find('n', 4); pos != std::string::npos)
                devname = devname.substr(0, pos);
        }
        const bool useful_dev =
            devname.starts_with("nvme") || devname.starts_with("sd");

        int unnamed_idx = 0;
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

            std::string entity = chip;
            std::string display;
            std::string label;
            const std::string lbl_file =
                t.substr(0, t.size() - strlen("_input")) + "_label";
            if (std::string sl; read_file(base + "/" + lbl_file, sl))
                label = std::string(trim(sl));

            if (useful_dev)
            {
                entity = devname;
                if (!label.empty())
                    display = label;
                if (const auto it = bays.find(devname); it != bays.end())
                    display = it->second + " " + devname;
            }
            else
            {
                if (!label.empty())
                    entity += " " + label;
                else
                    entity += "-" + std::to_string(++unnamed_idx);
                display = entity;
            }

            TypedSample s;
            s.type = SampleType::temp;
            s.source = Source::hwmon;
            s.ts = now;
            s.entity = std::move(entity);
            s.display = std::move(display);
            s.data = TempRecord{Temp{static_cast<i32>(v)}};
            out.push_back(std::move(s));
        }
    }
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
// Raw cumulative values land in `rec`; collect_nfs turns them into deltas.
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

// subtract the previous raw counters, clamping to 0 on counter resets
u64 delta(u64 cur, u64 prev)
{
    return cur > prev ? cur - prev : 0;
}

}  // namespace

// ---------------------------------------------------------------------------

std::vector<TypedSample> collector::collect_fast()
{
    const u64 now = static_cast<u64>(::time(nullptr));
    std::vector<TypedSample> out;

    // cpu busy% from the jiffies delta against the previous pass; the very
    // first pass only stores the baseline and emits nothing
    std::array<u64, 8> jiffies{};
    read_cpu_jiffies(jiffies);
    if (cpu_valid_)
    {
        CpuRecord cpu;
        read_cpu_meta(cpu);
        read_load_uptime(cpu);
        u64 total = 0, idle = 0;
        for (int i = 0; i < 8; ++i)
        {
            total += delta(jiffies[i], prev_cpu_[i]);
            if (i == 3 || i == 4)  // idle + iowait
                idle += delta(jiffies[i], prev_cpu_[i]);
        }
        cpu.busy_pct = total > 0 ? static_cast<float>(100.0 * (1.0 - static_cast<double>(idle) / static_cast<double>(total))) : 0.0f;
        out.push_back(TypedSample{SampleType::cpu, Source::procfs, now,
                                  "", "", std::move(cpu)});
    }
    prev_cpu_ = jiffies;
    cpu_valid_ = true;

    RamRecord ram;
    read_meminfo(ram);
    out.push_back(TypedSample{SampleType::ram, Source::procfs, now, "", "",
                              std::move(ram)});

    // one record per physical NIC, rx/tx as byte deltas
    std::map<std::string, std::pair<u64, u64>> net;
    read_net_dev(net);
    for (const auto &[name, c] : net)
    {
        const auto it = prev_net_.find(name);
        if (it != prev_net_.end() && now > it->second.ts)
        {
            NetRecord rec;
            rec.d.rx_delta = delta(c.first, it->second.rx);
            rec.d.tx_delta = delta(c.second, it->second.tx);
            TypedSample s;
            s.type = SampleType::net;
            s.source = Source::procfs;
            s.ts = now;
            s.entity = name;
            s.display = name;
            s.data = std::move(rec);
            out.push_back(std::move(s));
        }
        prev_net_[name] = {c.first, c.second, now};
    }

    // one record per physical disk, rd/wr/io_ticks as deltas
    std::map<std::string, std::array<u64, 3>> disks;
    read_diskstats(disks);
    for (const auto &[name, c] : disks)
    {
        const auto it = prev_io_.find(name);
        if (it != prev_io_.end() && now > it->second.ts)
        {
            IoRecord rec;
            rec.d.rd_delta = delta(c[0], it->second.rd);
            rec.d.wr_delta = delta(c[1], it->second.wr);
            rec.d.io_ticks_ms_delta = delta(c[2], it->second.ticks);
            TypedSample s;
            s.type = SampleType::io;
            s.source = Source::procfs;
            s.ts = now;
            s.entity = name;
            s.display = name;
            s.data = std::move(rec);
            out.push_back(std::move(s));
        }
        prev_io_[name] = {c[0], c[1], c[2], now};
    }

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
        const u64 dcpu = (it != prev_proc_cpu_.end() && total > it->second)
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
            kernel_delta += dcpu;
            continue;
        }

        proc_row row;
        row.pid = pid;
        row.comm = stat.substr(lp + 1, rp - lp - 1);
        row.cpu_total = total;
        row.cpu_delta = dcpu;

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

    return TypedSample{SampleType::proc, Source::procfs, now, "", "",
                       std::move(rec)};
}

std::optional<TypedSample> collector::collect_nfs()
{
    const u64 now = static_cast<u64>(::time(nullptr));

    // raw cumulative counters from procfs
    NfsRecord raw;
    read_nfsd_stats(raw);
    if (raw.present)  // no point probing nfsd's own fs when it is not loaded
    {
        read_pool_stats(raw);
        read_nfs_clients(raw);
    }

    // build the emitted record: counters are deltas against the previous
    // pass, threads/th_hist/clients are instantaneous
    NfsRecord rec;
    rec.present = raw.present;
    rec.threads = raw.threads;
    std::copy(std::begin(raw.th_hist), std::end(raw.th_hist),
              std::begin(rec.th_hist));
    rec.clients = raw.clients;

    if (!raw.present)
    {
        // nfsd absent: a present=0 record keeps the dashboard honest, and
        // the baseline is dropped so a later reload starts fresh
        nfs_valid_ = false;
        return TypedSample{SampleType::nfs, Source::procfs, now, "", "",
                           std::move(rec)};
    }

    if (!nfs_valid_)
    {
        // first pass with nfsd loaded: establish the baseline, emit nothing
        prev_nfs_ = raw;
        prev_nfs_pools_.clear();
        for (const auto &p : raw.pools)
            prev_nfs_pools_[p.pool] = p;
        nfs_valid_ = true;
        return std::nullopt;
    }

    rec.full_cnt = delta(raw.full_cnt, prev_nfs_.full_cnt);
    rec.rc_hits = delta(raw.rc_hits, prev_nfs_.rc_hits);
    rec.rc_misses = delta(raw.rc_misses, prev_nfs_.rc_misses);
    rec.rc_nocache = delta(raw.rc_nocache, prev_nfs_.rc_nocache);
    rec.fh_stale = delta(raw.fh_stale, prev_nfs_.fh_stale);
    rec.fh_lookups = delta(raw.fh_lookups, prev_nfs_.fh_lookups);
    rec.fh_anon = delta(raw.fh_anon, prev_nfs_.fh_anon);
    rec.fh_dir_nocache = delta(raw.fh_dir_nocache, prev_nfs_.fh_dir_nocache);
    rec.fh_file_nocache = delta(raw.fh_file_nocache, prev_nfs_.fh_file_nocache);
    rec.io_read = delta(raw.io_read, prev_nfs_.io_read);
    rec.io_write = delta(raw.io_write, prev_nfs_.io_write);
    rec.rpc_calls = delta(raw.rpc_calls, prev_nfs_.rpc_calls);
    rec.rpc_badcalls = delta(raw.rpc_badcalls, prev_nfs_.rpc_badcalls);
    rec.rpc_badfmt = delta(raw.rpc_badfmt, prev_nfs_.rpc_badfmt);
    rec.rpc_badauth = delta(raw.rpc_badauth, prev_nfs_.rpc_badauth);
    rec.rpc_badclnt = delta(raw.rpc_badclnt, prev_nfs_.rpc_badclnt);
    rec.v3_calls = delta(raw.v3_calls, prev_nfs_.v3_calls);
    rec.v4_calls = delta(raw.v4_calls, prev_nfs_.v4_calls);

    for (const auto &p : raw.pools)
    {
        NfsPool q = p;
        if (const auto it = prev_nfs_pools_.find(p.pool);
            it != prev_nfs_pools_.end())
        {
            q.arrived = delta(p.arrived, it->second.arrived);
            q.enqueued = delta(p.enqueued, it->second.enqueued);
            q.woken = delta(p.woken, it->second.woken);
            q.timedout = delta(p.timedout, it->second.timedout);
        }
        else
        {
            q.arrived = q.enqueued = q.woken = q.timedout = 0;
        }
        rec.pools.push_back(q);
    }

    prev_nfs_ = raw;
    prev_nfs_pools_.clear();
    for (const auto &p : raw.pools)
        prev_nfs_pools_[p.pool] = p;

    return TypedSample{SampleType::nfs, Source::procfs, now, "", "",
                       std::move(rec)};
}

std::vector<TypedSample> collector::collect_temp()
{
    const u64 now = static_cast<u64>(::time(nullptr));
    bays_ = read_bay_map();

    std::vector<TypedSample> out;
    collect_hwmon_temps(out, now, bays_);
    return out;
}

cobalt::task<std::vector<TypedSample>> collector::collect_zfs()
{
    const u64 now = static_cast<u64>(::time(nullptr));
    std::vector<TypedSample> out;

    const auto pools = co_await query_pools(zpool_failed_logged_);
    for (const auto &[name, p] : pools)
    {
        TypedSample s;
        s.type = SampleType::zfs;
        s.source = Source::zpool;
        s.ts = now;
        s.entity = name;
        s.display = name;
        s.data = ZfsRecord{p};
        out.push_back(std::move(s));
    }
    co_return out;
}

cobalt::task<std::vector<TypedSample>> collector::collect_smart()
{
    const u64 now = static_cast<u64>(::time(nullptr));
    bays_ = read_bay_map();

    std::vector<TypedSample> out;

    // SATA whole disks (sdX only, partitions excluded)
    for (const auto &blk : list_dir("/sys/block"))
    {
        if (!blk.starts_with("sd") || blk.size() != 3)
            continue;
        const auto info = co_await query_smart("/dev/" + blk, false,
                                               smartctl_failed_logged_);
        if (!info.has_value())
            continue;
        const std::string display =
            bays_.contains(blk) ? bays_[blk] + " " + blk : blk;

        if (info->temp_mc.has_value())
        {
            TypedSample s;
            s.type = SampleType::smart_temp;
            s.source = Source::smart;
            s.ts = now;
            s.entity = blk;
            s.display = display;
            s.data = SmartTempRecord{SmartTemp{*info->temp_mc}};
            out.push_back(std::move(s));
        }
        {
            TypedSample s;
            s.type = SampleType::smart_health;
            s.source = Source::smart;
            s.ts = now;
            s.entity = blk;
            s.display = display;
            s.data = info->health;
            out.push_back(std::move(s));
        }
    }

    // NVMe controllers (nvme0 etc.) — one record pair each
    for (const auto &nv : list_dir("/sys/class/nvme"))
    {
        if (!nv.starts_with("nvme"))
            continue;
        const auto info = co_await query_smart("/dev/" + nv, true,
                                               smartctl_failed_logged_);
        if (!info.has_value())
            continue;

        if (info->temp_mc.has_value())
        {
            TypedSample s;
            s.type = SampleType::smart_temp;
            s.source = Source::smart;
            s.ts = now;
            s.entity = nv;
            s.display = nv;
            s.data = SmartTempRecord{SmartTemp{*info->temp_mc}};
            out.push_back(std::move(s));
        }
        {
            TypedSample s;
            s.type = SampleType::smart_health;
            s.source = Source::smart;
            s.ts = now;
            s.entity = nv;
            s.display = nv;
            s.data = info->health;
            out.push_back(std::move(s));
        }
    }

    co_return out;
}

}  // namespace nasmon
