cmake_minimum_required(VERSION 3.20)
project(nasmon CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)

# ---------------------------------------------------------------------------
# Vendored Boost (third_party/boost_1_92_0), built from source.
#
# Why not the system libboost_cobalt.so: it is prebuilt WITHOUT
# BOOST_ASIO_HAS_IO_URING, and its scheduler loop only drives epoll —
# io_uring-backed async ops submit SQEs that no one ever completes, so the
# first async operation hangs forever. Building cobalt from source with the
# io_uring macros gives us a scheduler that actually polls io_uring, which
# also enables asio's async file IO (stream_file) for co_await-able reads.
#
# BOOST_INCLUDE_LIBRARIES limits the build to cobalt and its dependency
# closure instead of the whole 200+ library tree.
# ---------------------------------------------------------------------------
set(BOOST_INCLUDE_LIBRARIES cobalt asio)
set(BOOST_SKIP_BUILD_TEST ON)
set(BOOST_ENABLE_PYTHON OFF)
add_compile_options(-DBOOST_ASIO_HAS_IO_URING=1 -DBOOST_ASIO_DISABLE_EPOLL=1)
# force vendored boost headers ahead of the system ones everywhere: cobalt's
# CMake dependency resolution still falls back to find_package(Boost) which
# picks /usr/include (asio 1.91, unpatched, wrong macros)
include_directories(BEFORE ${CMAKE_SOURCE_DIR}/third_party/boost_1_92_0)
add_subdirectory(third_party/boost_1_92_0 boost-build)

find_library(LIBURING uring REQUIRED)
find_package(sdbus-c++ 2.4 CONFIG REQUIRED)

# ---------------------------------------------------------------------------
# D-Bus bindings: the machine1 proxy header is generated at build time from
# our trimmed XML (client-side methods/property getters annotated as C++20
# awaitables) using the system sdbus-c++-xml2cpp tool.
# ---------------------------------------------------------------------------
find_program(SDBUS_CPP_XML2CPP sdbus-c++-xml2cpp REQUIRED)
set(MACHINE1_XML ${CMAKE_CURRENT_SOURCE_DIR}/dbus/org.freedesktop.machine1.xml)
set(MACHINE1_PROXY_DIR ${CMAKE_CURRENT_BINARY_DIR}/dbus)
set(MACHINE1_PROXY ${MACHINE1_PROXY_DIR}/org.freedesktop.machine1-proxy.h)
add_custom_command(
    OUTPUT ${MACHINE1_PROXY}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${MACHINE1_PROXY_DIR}
    COMMAND ${SDBUS_CPP_XML2CPP} ${MACHINE1_XML} --proxy=${MACHINE1_PROXY}
    DEPENDS ${MACHINE1_XML}
    COMMENT "Generating org.freedesktop.machine1 proxy (sdbus-c++-xml2cpp)"
    VERBATIM)
add_custom_target(machine1-bindings DEPENDS ${MACHINE1_PROXY})

add_executable(nasmon
    src/main.cpp
    src/sample.cpp
    src/collect.cpp
    src/dbus.cpp
    src/machine.cpp
    src/store.cpp
    src/http.cpp
    src/feed.cpp
    src/ws.cpp)
add_dependencies(nasmon machine1-bindings)
target_include_directories(nasmon PRIVATE ${MACHINE1_PROXY_DIR})
target_link_libraries(nasmon PRIVATE
    Boost::cobalt
    Boost::asio
    SDBusCpp::sdbus-c++
    ${LIBURING})

# ---------------------------------------------------------------------------
# Install layout (relative to CMAKE_INSTALL_PREFIX, usually /usr):
#   <prefix>/bin/nasmon                        executable
#   <prefix>/share/webapps/nasmon/             dashboard (www/)
#   <prefix>/lib/systemd/system/nasmon.service systemd unit
# ---------------------------------------------------------------------------
install(TARGETS nasmon RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY www/ DESTINATION ${CMAKE_INSTALL_DATADIR}/webapps/nasmon)
install(FILES nasmon.service DESTINATION lib/systemd/system)
