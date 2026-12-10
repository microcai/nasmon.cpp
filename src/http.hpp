// nasmon — http.hpp
#pragma once

#include "feed.hpp"
#include "store.hpp"

#include <boost/asio.hpp>
#include <boost/cobalt.hpp>

#include <memory>
#include <string>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

struct http_config
{
    unsigned short port = 8787;
    bool tcp_enabled = true;  // false = unix socket only
    std::string unix_socket;  // empty = disabled
    std::string web_dir = "./www";
    int interval_sec = 5;
};

// serves the dashboard (static files from web_dir), the JSON API and the
// websocket push channel until the process is terminated; runs forever on
// the cobalt main executor. store/feed are shared so in-flight connection
// coroutines stay safe during shutdown.
cobalt::task<void> serve_http(http_config cfg, std::shared_ptr<store> st,
                              std::shared_ptr<feed> fd);

}  // namespace nasmon
