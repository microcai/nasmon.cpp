// nasmon — collect.hpp
#pragma once

#include "sample.hpp"

#include <boost/cobalt.hpp>

#include <string>
#include <unordered_map>

namespace nasmon {

namespace cobalt = boost::cobalt;

struct collector_config
{
    int interval_sec = 5;    // sampling period
    int top_n = 8;           // process top-N size
    int zfs_every = 6;       // run `zpool list` every N samples (~30s @ 5s)
    int smart_every = 12;    // refresh smartctl fallback temps every N samples
};

// One process, no shell ever: external commands (zpool, smartctl) are
// execvp'd from a plain argv array, same policy as autosnap.
class collector
{
public:
    explicit collector(const collector_config &cfg) : cfg_(cfg) {}

    // gather one full sample; missing sources are skipped
    cobalt::task<Sample> collect();

private:
    collector_config cfg_;
    unsigned tick_ = 0;
    long hz_ = 100;

    std::unordered_map<u32, u64> prev_proc_cpu_;  // pid -> utime+stime jiffies
    double prev_ts_ = 0;

    std::vector<Pool> last_pools_;
    bool zpool_failed_logged_ = false;

    std::unordered_map<std::string, i32> smart_temps_;  // "sda" -> mcelsius
    bool smartctl_failed_logged_ = false;
};

}  // namespace nasmon
