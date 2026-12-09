// nasmon — ws.hpp
//
// Websocket session: pushed samples (server → browser) plus a reserved
// command channel (browser → server). The HTTP layer hands over an
// upgraded connection; this coroutine owns it until the peer closes.

#pragma once

#include "feed.hpp"

#include <boost/beast.hpp>
#include <boost/cobalt.hpp>

#include <memory>
#include <string>

namespace nasmon {

boost::cobalt::task<void> run_websocket(
    boost::beast::tcp_stream stream,
    boost::beast::http::request<boost::beast::http::string_body> req,
    std::string hostname,
    int interval_sec,
    std::shared_ptr<feed> fd);

}  // namespace nasmon
