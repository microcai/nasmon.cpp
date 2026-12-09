// nasmon — http.hpp
#pragma once

#include "store.hpp"

#include <boost/asio.hpp>
#include <boost/cobalt.hpp>

#include <string>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

struct http_config
{
    unsigned short port = 8787;
    std::string web_dir = "./www";
    int interval_sec = 5;
};

// serves the dashboard (static files from web_dir) and the JSON API until
// the process is terminated; runs forever on the cobalt main executor
cobalt::task<void> serve_http(http_config cfg, store &st);

}  // namespace nasmon
