// nasmon — dbus.cpp : sd-bus connection pumped by the cobalt event loop
#include "dbus.hpp"

#include <sys/poll.h>

#include <chrono>
#include <condition_variable>
#include <format>
#include <iostream>
#include <iterator>
#include <mutex>
#include <thread>

#include <boost/asio/post.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/race.hpp>
#include <sdbus-c++/sdbus-c++.h>

namespace nasmon {

namespace asio = boost::asio;
namespace cobalt = boost::cobalt;

namespace {

// sd_bus_open_system blocks (connect + SASL auth + Hello), so it is not
// something we want on the io_context thread; retry forever with backoff.
constexpr std::chrono::seconds retry_delays[] = {std::chrono::seconds(5),
                                                  std::chrono::seconds(30),
                                                  std::chrono::seconds(60)};

}  // namespace

struct dbus_bus::impl
{
    std::chrono::microseconds timeout{};

    mutable std::mutex mu;
    std::condition_variable cv;
    std::shared_ptr<sdbus::IConnection> conn;
    bool stopping = false;

    std::thread worker;
};

dbus_bus::dbus_bus(std::chrono::microseconds default_call_timeout)
    : impl_(std::make_unique<impl>())
{
    impl_->timeout = default_call_timeout;
    impl_->worker = std::thread([this] { run_connector(); });
}

dbus_bus::~dbus_bus()
{
    {
        std::lock_guard lk(impl_->mu);
        impl_->stopping = true;
    }
    impl_->cv.notify_all();
    if (impl_->worker.joinable())
        impl_->worker.join();
}

void dbus_bus::run_connector()
{
    std::size_t attempt = 0;
    for (;;)
    {
        {
            std::lock_guard lk(impl_->mu);
            if (impl_->stopping)
                return;
        }

        std::string reason;
        try
        {
            auto conn = sdbus::createSystemBusConnection();
            conn->setMethodCallTimeout(impl_->timeout);

            // hand the connection over to the io_context side; from here on
            // only the io thread touches it
            std::lock_guard lk(impl_->mu);
            if (impl_->stopping)
                return;
            impl_->conn = std::move(conn);
            impl_->cv.notify_all();
            return;
        }
        catch (const std::exception &e)
        {
            reason = e.what();
        }

        const auto delay = retry_delays[std::min(attempt, std::size(retry_delays) - 1)];
        ++attempt;
        std::cerr << std::format(
            "nasmon: system bus unavailable (retry in {}s): {}\n",
            std::chrono::duration_cast<std::chrono::seconds>(delay).count(),
            reason);

        std::unique_lock lk(impl_->mu);
        impl_->cv.wait_for(lk, delay, [this] { return impl_->stopping; });
        if (impl_->stopping)
            return;
    }
}

cobalt::task<sdbus::IConnection *> dbus_bus::connection()
{
    const auto ex = co_await cobalt::this_coro::executor;
    asio::steady_timer poll(ex);
    for (;;)
    {
        {
            std::lock_guard lk(impl_->mu);
            if (impl_->conn)
                co_return impl_->conn.get();
        }
        poll.expires_after(std::chrono::milliseconds(10));
        co_await poll.async_wait(cobalt::use_op);
    }
}

cobalt::task<void> dbus_bus::pump()
{
    sdbus::IConnection *conn = co_await connection();

    const auto ex = co_await cobalt::this_coro::executor;
    asio::posix::stream_descriptor bus_fd(ex);
    asio::steady_timer timer(ex);
    int native = -1;

    // The bus fd belongs to sd-bus. asio's descriptor closes whatever it
    // holds in its destructor, so release it on every exit path (including
    // cancellation), otherwise sd-bus later closes an already-closed fd and
    // systemd's safe_close() aborts the process at shutdown.
    struct release_guard
    {
        asio::posix::stream_descriptor &fd;
        ~release_guard()
        {
            if (fd.is_open())
                fd.release();
        }
    } guard{bus_fd};

    try
    {
        for (;;)
        {
            // drain whatever sd-bus has queued; a bounded drain keeps a busy
            // bus from starving the HTTP server and the samplers
            bool more = false;
            int budget = 64;
            do
                more = conn->processPendingEvent();
            while (more && --budget > 0);
            if (more)
            {
                co_await asio::post(ex, cobalt::use_op);
                continue;
            }

            // poll data must be re-read before every wait: sd-bus updates the
            // fd, the requested events and the absolute timeout as messages
            // are queued and internal timers (method call timeouts) move
            const auto poll = conn->getEventLoopPollData();
            if (poll.fd != native)
            {
                if (bus_fd.is_open())
                    bus_fd.release();  // the fd belongs to sd-bus, not asio
                bus_fd.assign(poll.fd);
                native = poll.fd;
            }
            const auto wait_type =
                (poll.events & POLLIN) != 0
                    ? asio::posix::descriptor_base::wait_read
                    : asio::posix::descriptor_base::wait_write;

            using namespace std::chrono;
            const auto timeout = poll.getRelativeTimeout();  // max() = infinite
            if (timeout <= microseconds::zero())
                co_await asio::post(ex, cobalt::use_op);
            else if (timeout == microseconds::max())
                co_await bus_fd.async_wait(wait_type, cobalt::use_op);
            else
            {
                timer.expires_after(timeout);
                co_await cobalt::race(
                    bus_fd.async_wait(wait_type, cobalt::use_op),
                    timer.async_wait(cobalt::use_op));
            }
        }
    }
    catch (const boost::system::system_error &e)
    {
        if (e.code() != asio::error::operation_aborted)
            std::cerr << std::format("nasmon: dbus: {}\n", e.what());
    }
    catch (const sdbus::Error &e)
    {
        std::cerr << std::format("nasmon: dbus: {}\n", e.what());
    }
}

}  // namespace nasmon
