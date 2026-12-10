// nasmon — ws.cpp : websocket push + control channel
//
// Per connection there are two coroutines racing each other:
//   writer — drains the control queue (ack/error, never dropped), then
//            sends the latest pending sample (older samples are dropped)
//   reader — parses client commands and queues ack/error replies
// The sample slot is written by feed::publish from the collector
// coroutine and never blocks it.

#include "ws.hpp"

// Boost.JSON is used only for the small control envelope; header-only
// mode keeps it out of CMake's BOOST_INCLUDE_LIBRARIES list. Must be
// included in exactly one translation unit.
#include <boost/json/src.hpp>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/websocket/stream.hpp>
#include <boost/cobalt/race.hpp>

#include <chrono>
#include <ctime>
#include <deque>
#include <format>
#include <iostream>
#include <optional>
#include <string_view>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;

namespace {

constexpr std::size_t max_control_frame = 4096;
constexpr std::size_t max_control_queue = 64;

std::string_view js_string(const boost::json::value &v)
{
    const auto &s = v.as_string();
    return {s.data(), s.size()};
}

template <typename Stream>
class ws_session final : public feed_sink
{
public:
    ws_session(std::shared_ptr<feed> fd, Stream stream,
               http::request<http::string_body> req, std::string hostname,
               int interval_sec)
        : feed_(std::move(fd)),
          ws_(std::move(stream)),
          wake_(ws_.next_layer().get_executor()),
          req_(std::move(req)),
          hostname_(std::move(hostname)),
          interval_(interval_sec)
    {
        feed_->subscribe(this);
    }

    ~ws_session() override { feed_->unsubscribe(this); }

    void on_sample(std::shared_ptr<const std::string> frame) override
    {
        pending_ = std::move(frame);
        wake_.cancel();
    }

    cobalt::task<void> run();

private:
    cobalt::task<void> reader();
    cobalt::task<void> writer();
    void enqueue_control(std::string msg);
    void reply_error(std::optional<u64> id, std::string code, std::string msg);
    void handle_command(std::string_view text);

    std::shared_ptr<feed> feed_;
    websocket::stream<Stream> ws_;
    asio::steady_timer wake_;
    http::request<http::string_body> req_;
    std::string hostname_;
    int interval_;

    std::shared_ptr<const std::string> pending_;
    std::deque<std::string> control_;
    bool closing_ = false;
};

template <typename Stream>
void ws_session<Stream>::enqueue_control(std::string msg)
{
    if (control_.size() >= max_control_queue)
    {
        // a client flooding commands is not worth protecting: drop the link
        closing_ = true;
        wake_.cancel();
        return;
    }
    control_.push_back(std::move(msg));
    wake_.cancel();
}

template <typename Stream>
void ws_session<Stream>::reply_error(std::optional<u64> id, std::string code,
                                     std::string msg)
{
    std::string out = "{\"type\":\"error\",\"id\":";
    out += std::to_string(id.value_or(0));
    out += ",\"code\":\"";
    json_escape(out, code);
    out += "\",\"message\":\"";
    json_escape(out, msg);
    out += "\"}";
    enqueue_control(std::move(out));
}

template <typename Stream>
void ws_session<Stream>::handle_command(std::string_view text)
{
    boost::system::error_code ec;
    const auto v = boost::json::parse(text, ec);
    if (ec)
    {
        reply_error(std::nullopt, "bad_json", ec.message());
        return;
    }
    if (!v.is_object())
    {
        reply_error(std::nullopt, "bad_message", "expected a JSON object");
        return;
    }
    const auto &obj = v.as_object();

    std::optional<u64> id;
    if (const auto *p = obj.if_contains("id"); p)
    {
        if (p->is_int64() && p->as_int64() >= 0)
            id = static_cast<u64>(p->as_int64());
        else if (p->is_uint64())
            id = p->as_uint64();
    }

    const auto *type = obj.if_contains("type");
    if (type == nullptr || !type->is_string() || js_string(*type) != "cmd")
    {
        reply_error(id, "bad_type", "expected type=cmd");
        return;
    }

    const auto *action = obj.if_contains("action");
    if (action == nullptr || !action->is_string())
    {
        reply_error(id, "bad_action", "missing action");
        return;
    }
    const auto name = js_string(*action);

    if (name == "ping")
    {
        std::string ack = "{\"type\":\"ack\",\"id\":";
        ack += std::to_string(id.value_or(0));
        ack += ",\"ok\":true,\"result\":{\"now\":";
        ack += std::to_string(::time(nullptr));
        ack += ",\"interval\":";
        ack += std::to_string(interval_);
        ack += "}}";
        enqueue_control(std::move(ack));
        return;
    }

    // reserved for future mutating commands (e.g. set_interval): those
    // need a control channel into collector_loop, whose config is
    // currently a by-value copy.
    reply_error(id, "unknown_action", "unsupported action");
}

template <typename Stream>
cobalt::task<void> ws_session<Stream>::reader()
{
    beast::flat_buffer buf;
    for (;;)
    {
        buf.clear();
        co_await ws_.async_read(buf, cobalt::use_op);
        if (!ws_.got_text())
        {
            reply_error(std::nullopt, "bad_frame", "text frames only");
            continue;
        }
        const auto data = buf.data();
        if (data.size() > max_control_frame)
        {
            reply_error(std::nullopt, "too_large", "frame exceeds 4 KiB");
            break;
        }
        handle_command(std::string_view(static_cast<const char *>(data.data()),
                                       data.size()));
    }
}

template <typename Stream>
cobalt::task<void> ws_session<Stream>::writer()
{
    for (;;)
    {
        if (closing_)
            co_return;

        if (!control_.empty())
        {
            std::string msg = std::move(control_.front());
            control_.pop_front();
            co_await ws_.async_write(asio::buffer(msg), cobalt::use_op);
            continue;
        }

        if (pending_)
        {
            const auto frame = std::move(pending_);
            pending_.reset();
            co_await ws_.async_write(asio::buffer(*frame), cobalt::use_op);
            continue;
        }

        wake_.expires_at(std::chrono::steady_clock::time_point::max());
        (void)co_await wake_.async_wait(asio::as_tuple(cobalt::use_op));
    }
}

template <typename Stream>
cobalt::task<void> ws_session<Stream>::run()
{
    try
    {
        websocket::stream_base::timeout opt{};
        opt.handshake_timeout = std::chrono::seconds(10);
        opt.idle_timeout = std::chrono::seconds(120);
        opt.keep_alive_pings = true;
        ws_.set_option(opt);
        ws_.read_message_max(max_control_frame);
        ws_.text(true);

        co_await ws_.async_accept(req_, cobalt::use_op);

        std::string hello = "{\"type\":\"hello\",\"version\":";
        hello += std::to_string(format_version);
        hello += ",\"meta\":{\"hostname\":\"";
        json_escape(hello, hostname_);
        hello += "\",\"server\":\"nasmon/1.0\",\"interval\":";
        hello += std::to_string(interval_);
        hello += ",\"now\":";
        hello += std::to_string(::time(nullptr));
        hello += "}}";
        co_await ws_.async_write(asio::buffer(hello), cobalt::use_op);

        co_await cobalt::race(reader(), writer());
        closing_ = true;
    }
    catch (const boost::system::system_error &e)
    {
        const auto &code = e.code();
        if (code != websocket::error::closed &&
            code != asio::error::operation_aborted &&
            code != asio::error::eof &&
            code != asio::error::connection_reset)
            std::cerr << std::format("nasmon: ws: {}\n", e.what());
    }
    catch (const std::exception &e)
    {
        std::cerr << std::format("nasmon: ws: {}\n", e.what());
    }

    // best effort: a peer that already vanished just yields an error here
    (void)co_await ws_.async_close(websocket::close_code::normal,
                                   asio::as_tuple(cobalt::use_op));
}

}  // namespace

template <typename Stream>
cobalt::task<void> run_websocket(
    Stream stream, http::request<http::string_body> req,
    std::string hostname, int interval_sec, std::shared_ptr<feed> fd)
{
    auto session = std::make_shared<ws_session<Stream>>(
        std::move(fd), std::move(stream), std::move(req), std::move(hostname),
        interval_sec);
    co_await session->run();
}

// http.cpp builds one session per stream flavour; the definition lives here
// so the JSON envelope stays out of other translation units
template cobalt::task<void> run_websocket<beast::tcp_stream>(
    beast::tcp_stream, http::request<http::string_body>, std::string, int,
    std::shared_ptr<feed>);
template cobalt::task<void>
run_websocket<beast::basic_stream<asio::local::stream_protocol>>(
    beast::basic_stream<asio::local::stream_protocol>,
    http::request<http::string_body>, std::string, int, std::shared_ptr<feed>);

}  // namespace nasmon
