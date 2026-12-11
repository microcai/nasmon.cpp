// nasmon — machine.hpp
//
// systemd-machined (org.freedesktop.machine1) client: lists the machines
// registered on the system bus, reads their live state and turns each one
// into an entity-level `machine` record.
//
// The D-Bus proxy is generated at build time by sdbus-c++-xml2cpp from
// dbus/org.freedesktop.machine1.xml (trimmed from systemd's introspection
// data, with the client-side methods/property getters annotated as C++20
// awaitables). The connection itself and its event-loop pump live in
// dbus_bus; this class only borrows the shared connection.

#pragma once

#include "sample.hpp"

#include <boost/cobalt.hpp>

#include <memory>
#include <vector>

namespace sdbus {
class IConnection;
}

namespace nasmon {

namespace cobalt = boost::cobalt;

class machine_source
{
public:
    // `conn` is the shared bus connection (null when the system bus is
    // unavailable); a null connection leaves the source disabled.
    explicit machine_source(sdbus::IConnection *conn);
    ~machine_source();

    machine_source(const machine_source &) = delete;
    machine_source &operator=(const machine_source &) = delete;

    bool available() const;

    // One pass: Manager.ListMachines + per-machine State/Leader/Timestamp.
    // Returns one TypedSample per machine (the ".host" pseudo machine is
    // skipped); errors are logged once and yield an empty batch.
    cobalt::task<std::vector<TypedSample>> collect();

private:
    struct impl;
    std::unique_ptr<impl> impl_;
};

}  // namespace nasmon
