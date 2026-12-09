// nasmon — feed.hpp
//
// Live sample fan-out for the websocket channel. The collector publishes
// each sample once (serialized once) and every websocket session receives
// the same immutable frame through a non-blocking sink callback.
//
// Everything runs on the single cobalt event loop: publish() never
// suspends, so a slow client can only drop its own sample, never stall
// collection or other clients.

#pragma once

#include "sample.hpp"

#include <memory>
#include <string>
#include <vector>

namespace nasmon {

class feed_sink
{
public:
    virtual ~feed_sink() = default;
    // non-blocking; called from the collector coroutine
    virtual void on_sample(std::shared_ptr<const std::string> frame) = 0;
};

class feed
{
public:
    void subscribe(feed_sink *sink) { sinks_.push_back(sink); }
    void unsubscribe(feed_sink *sink);
    // one websocket frame = JSON array of typed samples
    void publish(const std::vector<TypedSample> &samples);
    std::size_t subscribers() const { return sinks_.size(); }

private:
    std::vector<feed_sink *> sinks_;
};

}  // namespace nasmon
