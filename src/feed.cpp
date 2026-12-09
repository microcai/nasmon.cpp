// nasmon — feed.cpp : serialize once, fan out to websocket sinks
#include "feed.hpp"

#include <algorithm>

namespace nasmon {

void feed::unsubscribe(feed_sink *sink)
{
    sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
}

void feed::publish(const std::vector<TypedSample> &samples)
{
    if (sinks_.empty() || samples.empty())
        return;

    std::string out = "[";
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        if (i)
            out += ',';
        sample_to_json(out, samples[i]);
    }
    out += ']';

    auto frame = std::make_shared<const std::string>(std::move(out));
    for (auto *sink : sinks_)
        sink->on_sample(frame);
}

}  // namespace nasmon
