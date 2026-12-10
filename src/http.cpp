// nasmon — http.cpp : HTTP server on Boost.Beast + cobalt
//
// Routes:
//   GET /api/meta                      host info + the full series list
//   GET /api/current                   newest record of every series
//   GET /api/history?seconds=&points=&kind=
//                                    history grouped per series
//   GET /ws (Upgrade)                  websocket sample push + commands
//   GET /<path>                        static file from web_dir (no "..")
//
// Everything Beast gives us over the previous 200-line hand-rolled
// parser: RFC-compliant parsing, keep-alive, chunked, read/write
// timeouts, and sendfile-backed static files (http::file_body).

#include "http.hpp"

#include "ws.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unordered_set>

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast.hpp>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;

namespace {

using tcp_stream = beast::tcp_stream;
using unix_stream = beast::basic_stream<asio::local::stream_protocol>;

constexpr std::string_view server_name = "nasmon/1.0";
constexpr std::size_t max_ws_clients = 32;

// Tracks accepted connection fds so shutdown can wake every in-flight
// read/write. Without this, a detached keep-alive or websocket coroutine
// would keep io_context::run() alive forever after SIGTERM.
class connection_registry
{
public:
    void add(int fd) { fds_.insert(fd); }
    void remove(int fd) { fds_.erase(fd); }
    void shutdown_all() const
    {
        for (const int fd : fds_)
            ::shutdown(fd, SHUT_RDWR);
    }

private:
    std::unordered_set<int> fds_;
};

struct server_context
{
    http_config cfg;
    std::shared_ptr<store> st;
    std::shared_ptr<feed> fd;
    std::shared_ptr<connection_registry> conns;
};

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

std::string api_meta(const store &st, const http_config &cfg,
                     std::vector<SeriesInfo> series)
{
    std::string out = "{\"hostname\":\"";
    json_escape(out, st.hostname());
    out += std::format("\",\"server\":\"{}\",\"interval\":{},\"now\":{},\"version\":{}",
                       server_name, cfg.interval_sec, ::time(nullptr),
                       format_version);
    out += ",\"series\":[";
    for (std::size_t i = 0; i < series.size(); ++i)
    {
        const auto &s = series[i];
        if (i)
            out += ',';
        out += "{\"key\":\"";
        json_escape(out, s.key);
        out += "\",\"kind\":\"";
        out += type_name(s.kind);
        out += "\"";
        if (!s.entity.empty())
        {
            out += ",\"entity\":\"";
            json_escape(out, s.entity);
            out += "\",\"display\":\"";
            json_escape(out, s.display);
            out += '"';
        }
        out += std::format(",\"source\":\"{}\"}}", source_name(s.source));
    }
    out += "]}";
    return out;
}

cobalt::task<std::string> api_history(store &st, std::string_view target)
{
    // target: "/api/history?seconds=N&points=M&kind=temp"
    u64 seconds = 3600;
    std::size_t points = 600;
    std::optional<SampleType> kind;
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
            else if (key == "kind")
                kind = type_from_name(std::string(val));
        }
        if (amp == std::string_view::npos)
            break;
        pos = amp;
    }

    auto samples = co_await st.query(seconds, points);
    if (kind.has_value())
    {
        samples.erase(std::remove_if(samples.begin(), samples.end(),
                                     [&](const TypedSample &s) {
                                         return s.type != *kind;
                                     }),
                      samples.end());
    }

    // display names for the group headers
    std::map<std::string, std::string> displays;
    for (const auto &info : st.series_list())
        displays[info.key] = info.display;

    // group records by series key in first-seen order; records arrive in ts
    // order with the series interleaved, so grouping by adjacent runs would
    // emit the same key many times
    std::vector<std::string> order;
    std::map<std::string, std::vector<const TypedSample *>> groups;
    for (const auto &rec : samples)
    {
        const std::string key = rec.series_key();
        if (groups[key].empty())
            order.push_back(key);
        groups[key].push_back(&rec);
    }

    // {"<series key>":{"kind":...,"points":[{"ts":...,"data":{...}}, ...]}, ...}
    std::string out = "{";
    bool first_group = true;
    for (const auto &key : order)
    {
        const auto &g = groups[key];
        const auto &rec = *g[0];
        if (!first_group)
            out += ',';
        first_group = false;
        out += "\"";
        json_escape(out, key);
        out += std::format("\":{{\"kind\":\"{}\"", type_name(rec.type));
        if (!rec.entity.empty())
        {
            out += ",\"entity\":\"";
            json_escape(out, rec.entity);
            out += "\",\"display\":\"";
            json_escape(out, displays.contains(key) ? displays[key] : rec.entity);
            out += '"';
        }
        out += std::format(",\"source\":\"{}\",\"points\":[",
                           source_name(rec.source));
        for (std::size_t i = 0; i < g.size(); ++i)
        {
            if (i)
                out += ',';
            sample_to_json(out, *g[i]);
        }
        out += "]}";
    }
    out += "}";
    co_return out;
}

}  // namespace

// ---------------------------------------------------------------------------

template <typename Stream>
cobalt::task<void> handle_connection(Stream stream, server_context ctx, int fd)
{
    struct fd_guard
    {
        std::shared_ptr<connection_registry> reg;
        int fd;
        ~fd_guard() { reg->remove(fd); }
    } guard{ctx.conns, fd};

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
                    body = api_meta(*ctx.st, ctx.cfg, ctx.st->series_list());
                else if (path == "/api/current")
                {
                    const auto latest = ctx.st->latest();
                    body = "[";
                    for (std::size_t i = 0; i < latest.size(); ++i)
                    {
                        if (i)
                            body += ',';
                        sample_to_json(body, latest[i]);
                    }
                    body += ']';
                }
                else if (path == "/api/history")
                {
                    body = co_await api_history(*ctx.st, target);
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

            // ---- websocket: hand the upgraded connection to a session
            if (path == "/ws")
            {
                if (!websocket::is_upgrade(req))
                {
                    co_await http::async_write(
                        stream,
                        text_response(http::status::upgrade_required, "text/plain",
                                      "websocket upgrade required",
                                      req.version()),
                        cobalt::use_op);
                    if (!req.keep_alive())
                        break;
                    continue;
                }
                if (ctx.fd->subscribers() >= max_ws_clients)
                {
                    co_await http::async_write(
                        stream,
                        text_response(http::status::service_unavailable,
                                      "text/plain", "too many websocket clients",
                                      req.version()),
                        cobalt::use_op);
                    if (!req.keep_alive())
                        break;
                    continue;
                }
                // the keep-alive read deadline must not leak into the
                // websocket session: Beast's own idle timer takes over,
                // otherwise the pending read dies 30s after the upgrade
                stream.expires_never();
                co_await run_websocket(std::move(stream), std::move(req),
                                       ctx.st->hostname(), ctx.cfg.interval_sec,
                                       ctx.fd);
                co_return;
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
            const std::string full = ctx.cfg.web_dir + "/" + rel;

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
    stream.socket().shutdown(Stream::socket_type::shutdown_both, ec);
}

// one accept worker: keeps exactly one async_accept in flight at all
// times; multiple workers can be pending on the same acceptor
// concurrently, so a burst of connections is accepted with N operations
// already submitted instead of re-submitting after each one
template <typename Stream>
cobalt::task<void> accept_worker(
    asio::basic_socket_acceptor<typename Stream::protocol_type> &acc,
    server_context ctx)
{
    for (;;)
    {
        typename Stream::socket_type sock(co_await cobalt::this_coro::executor);
        co_await acc.async_accept(sock, cobalt::use_op);
        const int fd = sock.native_handle();
        ctx.conns->add(fd);
        Stream stream(std::move(sock));
        cobalt::spawn(co_await cobalt::this_coro::executor,
                      handle_connection<Stream>(std::move(stream), ctx, fd),
                      asio::detached);
    }
}

// four concurrent accepts on one listener; never completes
template <typename Stream>
cobalt::task<void> serve_acceptor(
    asio::basic_socket_acceptor<typename Stream::protocol_type> acc,
    server_context ctx)
{
    co_await cobalt::gather(accept_worker<Stream>(acc, ctx),
                            accept_worker<Stream>(acc, ctx),
                            accept_worker<Stream>(acc, ctx),
                            accept_worker<Stream>(acc, ctx));
}

cobalt::task<void> serve_http(http_config cfg, std::shared_ptr<store> st,
                              std::shared_ptr<feed> fd)
{
    const auto ex = co_await cobalt::this_coro::executor;

    // ---- tcp listener (optional; only unix socket when tcp_enabled is false)
    asio::ip::tcp::acceptor tcp_acc(ex);
    bool tcp_ok = false;
    if (cfg.tcp_enabled)
    {
        const asio::ip::tcp::endpoint ep(asio::ip::address_v6::any(), cfg.port);
        try
        {
            tcp_acc.open(ep.protocol());
            tcp_acc.set_option(asio::socket_base::reuse_address(true));
            tcp_acc.bind(ep);
            tcp_acc.listen();
            tcp_ok = true;
        }
        catch (const std::exception &e)
        {
            std::cerr << std::format("nasmon: cannot listen on port {}: {}\n",
                                     cfg.port, e.what());
        }
    }

    // ---- unix socket listener (disabled when the path is empty)
    std::optional<asio::local::stream_protocol::acceptor> unix_acc;
    if (!cfg.unix_socket.empty())
    {
        try
        {
            // a previous instance may have left a stale socket file behind;
            // bind() fails with EADDRINUSE unless it is removed first
            std::remove(cfg.unix_socket.c_str());
            unix_acc.emplace(ex);
            unix_acc->open(asio::local::stream_protocol());
            unix_acc->bind(
                asio::local::stream_protocol::endpoint(cfg.unix_socket));
            unix_acc->listen();
            // connecting to a unix socket requires write permission on the
            // socket inode; bind() applies the umask (usually 0755), which
            // locks out nginx and other non-owner workers. fchmod() on a
            // socket fd is a no-op here, so chmod the path instead.
            if (::chmod(cfg.unix_socket.c_str(), 0666) != 0)
                std::cerr << std::format(
                    "nasmon: cannot chmod unix socket {}: {}\n",
                    cfg.unix_socket, std::strerror(errno));
        }
        catch (const std::exception &e)
        {
            std::cerr << std::format("nasmon: cannot listen on unix socket {}: {}\n",
                                     cfg.unix_socket, e.what());
            unix_acc.reset();
        }
    }

    if (!tcp_ok && !unix_acc)
        co_return;

    if (tcp_ok)
        std::cout << std::format("nasmon: serving on http://0.0.0.0:{} (web dir: {})\n",
                                 cfg.port, cfg.web_dir);
    if (unix_acc)
        std::cout << std::format("nasmon: serving on unix://{} (web dir: {})\n",
                                 cfg.unix_socket, cfg.web_dir);
    std::cout << std::flush;

    server_context ctx{std::move(cfg), std::move(st), std::move(fd),
                       std::make_shared<connection_registry>()};

    // On cancellation (SIGTERM/SIGINT) wake every live connection so the
    // detached handlers finish before co_main releases store/feed.
    struct shutdown_guard
    {
        std::shared_ptr<connection_registry> reg;
        ~shutdown_guard() { reg->shutdown_all(); }
    } guard{ctx.conns};

    // multiple accept operations pending simultaneously; gather never
    // completes because the workers loop forever
    if (tcp_ok && unix_acc)
        co_await cobalt::gather(serve_acceptor<tcp_stream>(std::move(tcp_acc), ctx),
                                serve_acceptor<unix_stream>(std::move(*unix_acc),
                                                            ctx));
    else if (tcp_ok)
        co_await serve_acceptor<tcp_stream>(std::move(tcp_acc), ctx);
    else
        co_await serve_acceptor<unix_stream>(std::move(*unix_acc), ctx);
}

}  // namespace nasmon
