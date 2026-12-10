// nasmon — collect.hpp
#pragma once

#include "sample.hpp"

#include <boost/cobalt.hpp>

#include <string>
#include <unordered_map>
#include <vector>

namespace nasmon {

namespace cobalt = boost::cobalt;

struct collector_config
{
    int interval_sec = 5;   // cpu/ram/net/disk cadence
    int proc_sec = 10;      // process top-N cadence
    int temp_sec = 30;      // temperature record cadence
    int zfs_sec = 30;       // zpool list cadence
    int nfs_sec = 15;       // nfsd stats + client list cadence
    int smart_sec = 60;     // smartctl fallback cache TTL
    int top_n = 8;          // process top-N size
};

// One process, no shell ever: external commands (zpool, smartctl) are
// execvp'd from a plain argv array, same policy as autosnap.
class collector
{
public:
    explicit collector(const collector_config &cfg) : cfg_(cfg) {}

    // cheap procfs sources, emitted together every interval
    std::vector<TypedSample> collect_fast();

    // per-source records with independent cadences
    TypedSample collect_proc();
    TypedSample collect_nfs();
    cobalt::task<TypedSample> collect_temp();
    cobalt::task<TypedSample> collect_zfs();

private:
    collector_config cfg_;

    // process cpu% needs the previous pass
    std::unordered_map<u32, u64> prev_proc_cpu_;  // pid -> utime+stime jiffies
    double prev_ts_ = 0;

    // smartctl fallback temps, refreshed at most every smart_sec
    std::unordered_map<std::string, i32> smart_temps_;  // "sda" -> mcelsius
    u64 last_smart_ = 0;
    bool smartctl_failed_logged_ = false;
    bool zpool_failed_logged_ = false;
};

}  // namespace nasmon
