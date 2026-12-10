// nasmon — ws.hpp
//
// Websocket session: pushed samples (server → browser) plus a reserved
// command channel (browser → server). The HTTP layer hands over an
// upgraded connection; this coroutine owns it until the peer closes.

#pragma once

#include "feed.hpp"

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast.hpp>
#include <boost/cobalt.hpp>

#include <memory>
#include <string>

namespace nasmon {

// works for any Beast stream (tcp_stream as well as
// basic_stream<local::stream_protocol> for unix sockets)
template <typename Stream>
boost::cobalt::task<void> run_websocket(
    Stream stream,
    boost::beast::http::request<boost::beast::http::string_body> req,
    std::string hostname,
    int interval_sec,
    std::shared_ptr<feed> fd);

}  // namespace nasmon
