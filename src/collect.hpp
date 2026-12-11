// nasmon — collect.hpp
#pragma once

#include "sample.hpp"

#include <boost/cobalt.hpp>

#include <array>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace nasmon {

namespace cobalt = boost::cobalt;

struct collector_config
{
    int interval_sec = 5;   // cpu/ram/net/io cadence
    int proc_sec = 10;      // process top-N cadence
    int temp_sec = 30;      // hwmon temperature cadence
    int zfs_sec = 30;       // zpool list cadence
    int nfs_sec = 15;       // nfsd stats + client list cadence
    int smart_sec = 60;     // smartctl cadence (per-disk temp + health)
    int machine_sec = 15;   // systemd-machined machine state cadence
    int top_n = 8;          // process top-N size
};

// One process, no shell ever: external commands (zpool, smartctl) are
// execvp'd from a plain argv array, same policy as autosnap.
//
// Cumulative counters (cpu jiffies, net/io bytes, nfsd counters) are kept
// here between passes; records carry the DELTA since the previous pass.
// The first pass after startup only establishes the baseline and emits
// nothing for the counter kinds, so a restart simply needs two passes to
// resume deltas.
class collector
{
public:
    explicit collector(const collector_config &cfg) : cfg_(cfg) {}

    // cheap procfs sources: cpu busy% (from the jiffies delta) + ram +
    // one net record per physical NIC + one io record per disk
    std::vector<TypedSample> collect_fast();

    // per-source records with independent cadences
    std::optional<TypedSample> collect_nfs();  // first pass primes baselines
    TypedSample collect_proc();
    std::vector<TypedSample> collect_temp();  // hwmon sensors only
    cobalt::task<std::vector<TypedSample>> collect_zfs();  // one record per pool
    cobalt::task<std::vector<TypedSample>> collect_smart();  // temp+health per disk

    // disk-bay display names ("sda" -> "exp-0-disk-1"), kept fresh by the
    // temp/smart passes so series can carry a pretty display name
    std::map<std::string, std::string> bay_display() const { return bays_; }

private:
    collector_config cfg_;

    struct net_prev { u64 rx = 0, tx = 0, ts = 0; };
    struct io_prev { u64 rd = 0, wr = 0, ticks = 0, ts = 0; };

    // cpu jiffies baseline (aggregate "cpu" line, 8 fields)
    std::array<u64, 8> prev_cpu_{};
    bool cpu_valid_ = false;

    std::unordered_map<std::string, net_prev> prev_net_;
    std::unordered_map<std::string, io_prev> prev_io_;

    // process cpu% needs the previous pass
    std::unordered_map<u32, u64> prev_proc_cpu_;  // pid -> utime+stime jiffies
    double prev_ts_ = 0;

    // raw cumulative nfsd counters for delta computation
    NfsRecord prev_nfs_;
    std::unordered_map<u32, NfsPool> prev_nfs_pools_;
    bool nfs_valid_ = false;

    bool smartctl_failed_logged_ = false;
    bool zpool_failed_logged_ = false;

    std::map<std::string, std::string> bays_;
};

}  // namespace nasmon
