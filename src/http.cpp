// nasmon — http.cpp : HTTP server on Boost.Beast + cobalt
//
// Routes:
//   GET /api/meta                      host/version info
//   GET /api/current                   newest sample
//   GET /api/history?seconds=&points=  downsampled history
//   GET /<path>                        static file from web_dir (no "..")
//
// Everything Beast gives us over the previous 200-line hand-rolled
// parser: RFC-compliant parsing, keep-alive, chunked, read/write
// timeouts, and sendfile-backed static files (http::file_body).

#include "http.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <iostream>
#include <map>
#include <optional>

#include <boost/beast.hpp>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;
namespace beast = boost::beast;
namespace http = beast::http;

namespace {

constexpr std::string_view server_name = "nasmon/1.0";

std::string_view mime_of(std::string_view path)
{
    const auto dot = path.rfind('.');
    if (dot == std::string_view::npos)
        return "application/octet-stream";
    const auto ext = path.substr(dot + 1);
    if (ext == "html" || ext == "htm") return "text/html; charset=utf-8";
    if (ext == "js")   return "application/javascript; charset=utf-8";
    if (ext == "css")  return "text/css; charset=utf-8";
    if (ext == "json") return "application/json";
    if (ext == "svg")  return "image/svg+xml";
    if (ext == "png")  return "image/png";
    if (ext == "ico")  return "image/x-icon";
    if (ext == "woff2") return "font/woff2";
    return "application/octet-stream";
}

using string_response = http::response<http::string_body>;

string_response text_response(http::status code, std::string_view type,
                              std::string body, unsigned version)
{
    string_response res{code, version};
    res.set(http::field::server, server_name);
    res.set(http::field::content_type, type);
    res.body() = std::move(body);
    res.prepare_payload();
    return res;
}

// ---------------------------------------------------------------------------

std::string api_meta(const store &st, const http_config &cfg)
{
    std::string out = "{\"hostname\":\"";
    json_escape(out, st.hostname());
    out += std::format("\",\"server\":\"{}\",\"interval\":{},\"now\":{},\"version\":{}}}",
                       server_name, cfg.interval_sec, ::time(nullptr), format_version);
    return out;
}

cobalt::task<std::string> api_history(store &st, std::string_view target)
{
    // target: "/api/history?seconds=N&points=M"
    u64 seconds = 3600;
    std::size_t points = 600;
    for (std::size_t pos = target.find('?');
         pos != std::string_view::npos && pos + 1 < target.size();)
    {
        const auto amp = target.find('&', pos + 1);
        const auto kv = target.substr(pos + 1,
                                      amp == std::string_view::npos ? amp : amp - pos - 1);
        if (const auto eq = kv.find('='); eq != std::string_view::npos)
        {
            const auto key = kv.substr(0, eq);
            const auto val = kv.substr(eq + 1);
            if (key == "seconds")
                seconds = std::clamp<u64>(std::strtoull(std::string(val).c_str(),
                                                        nullptr, 10), 10, 30 * 86400);
            else if (key == "points")
                points = std::clamp<std::size_t>(
                    std::strtoull(std::string(val).c_str(), nullptr, 10), 10, 5000);
        }
        if (amp == std::string_view::npos)
            break;
        pos = amp;
    }

    const auto samples = co_await st.query(seconds, points);
    std::string out = "[";
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        if (i)
            out += ",";
        sample_to_json(out, samples[i]);
    }
    out += "]";
    co_return out;
}

}  // namespace

// ---------------------------------------------------------------------------

cobalt::task<void> handle_connection(beast::tcp_stream stream, store &st,
                                     http_config cfg)
{
    beast::flat_buffer buf;
    try
    {
        for (;;)
        {
            http::request<http::string_body> req;
            stream.expires_after(std::chrono::seconds(30));
            co_await http::async_read(stream, buf, req, cobalt::use_op);

            const auto target = req.target();  // string_view
            const std::string path(target.substr(0, target.find('?')));

            if (req.method() != http::verb::get)
            {
                co_await http::async_write(
                    stream,
                    text_response(http::status::method_not_allowed, "text/plain",
                                  "GET only", req.version()),
                    cobalt::use_op);
                break;
            }

            if (path.rfind("/api/", 0) == 0)
            {
                std::string body;
                if (path == "/api/meta")
                    body = api_meta(st, cfg);
                else if (path == "/api/current")
                {
                    sample_to_json(body, st.latest());
                }
                else if (path == "/api/history")
                {
                    body = co_await api_history(st, target);
                }
                else
                {
                    co_await http::async_write(
                        stream,
                        text_response(http::status::not_found, "application/json",
                                      "{\"error\":\"unknown api\"}", req.version()),
                        cobalt::use_op);
                    continue;
                }
                co_await http::async_write(
                    stream,
                    text_response(http::status::ok, "application/json",
                                  std::move(body), req.version()),
                    cobalt::use_op);
                if (!req.keep_alive())
                    break;
                continue;
            }

            // ---- static file
            if (path.find("..") != std::string::npos)
            {
                co_await http::async_write(
                    stream,
                    text_response(http::status::forbidden, "text/plain", "forbidden",
                                  req.version()),
                    cobalt::use_op);
                continue;
            }
            std::string rel = path.empty() || path.back() == '/'
                                  ? path + "index.html"
                                  : path;
            if (!rel.empty() && rel[0] == '/')
                rel.erase(0, 1);
            const std::string full = cfg.web_dir + "/" + rel;

            http::response<http::file_body> file_res{
                http::status::ok, req.version()};
            boost::system::error_code fec;
            file_res.body().open(full.c_str(), beast::file_mode::read, fec);
            if (fec)
            {
                co_await http::async_write(
                    stream,
                    text_response(http::status::not_found, "text/plain", "not found",
                                  req.version()),
                    cobalt::use_op);
                if (!req.keep_alive())
                    break;
                continue;
            }
            file_res.set(http::field::server, server_name);
            file_res.set(http::field::content_type, mime_of(rel));
            file_res.prepare_payload();
            file_res.keep_alive(req.keep_alive());
            co_await http::async_write(stream, file_res, cobalt::use_op);

            if (!req.keep_alive())
                break;
        }
    }
    catch (const beast::system_error &e)
    {
        // end_of_stream / eof on close, timeouts, client resets — all normal
        if (e.code() != http::error::end_of_stream &&
            e.code() != beast::errc::timed_out &&
            e.code() != asio::error::operation_aborted)
            std::cerr << std::format("nasmon: http: {}\n", e.what());
    }
    catch (const std::exception &e)
    {
        std::cerr << std::format("nasmon: http: {}\n", e.what());
    }
    boost::system::error_code ec;
    stream.socket().shutdown(asio::ip::tcp::socket::shutdown_both, ec);
}

// one accept worker: keeps exactly one async_accept in flight at all
// times; multiple workers can be pending on the same acceptor
// concurrently, so a burst of connections is accepted with N operations
// already submitted instead of re-submitting after each one
cobalt::task<void> accept_worker(asio::ip::tcp::acceptor &acc, store &st,
                                 http_config cfg)
{
    for (;;)
    {
        asio::ip::tcp::socket sock(co_await cobalt::this_coro::executor);
        co_await acc.async_accept(sock, cobalt::use_op);
        beast::tcp_stream stream(std::move(sock));
        cobalt::spawn(co_await cobalt::this_coro::executor,
                      handle_connection(std::move(stream), st, cfg),
                      asio::detached);
    }
}

cobalt::task<void> serve_http(http_config cfg, store &st)
{
    asio::ip::tcp::acceptor acc(co_await cobalt::this_coro::executor);
    const asio::ip::tcp::endpoint ep(asio::ip::address_v6::any(), cfg.port);
    try
    {
        acc.open(ep.protocol());
        acc.set_option(asio::socket_base::reuse_address(true));
        acc.bind(ep);
        acc.listen();
    }
    catch (const std::exception &e)
    {
        std::cerr << std::format("nasmon: cannot listen on port {}: {}\n", cfg.port,
                                 e.what());
        co_return;
    }
    std::cout << std::format("nasmon: serving on http://0.0.0.0:{} (web dir: {})\n",
                             cfg.port, cfg.web_dir)
              << std::flush;

    // multiple accept operations pending simultaneously; gather never
    // completes because the workers loop forever
    co_await cobalt::gather(accept_worker(acc, st, cfg),
                            accept_worker(acc, st, cfg),
                            accept_worker(acc, st, cfg),
                            accept_worker(acc, st, cfg));
}

}  // namespace nasmon
