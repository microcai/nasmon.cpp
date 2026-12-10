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

add_executable(nasmon
    src/main.cpp
    src/sample.cpp
    src/collect.cpp
    src/store.cpp
    src/http.cpp
    src/feed.cpp
    src/ws.cpp)
target_link_libraries(nasmon PRIVATE Boost::cobalt Boost::asio ${LIBURING})

# ---------------------------------------------------------------------------
# Install layout (relative to CMAKE_INSTALL_PREFIX, usually /usr):
#   <prefix>/bin/nasmon                        executable
#   <prefix>/share/webapps/nasmon/             dashboard (www/)
#   <prefix>/lib/systemd/system/nasmon.service systemd unit
# ---------------------------------------------------------------------------
install(TARGETS nasmon RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY www/ DESTINATION ${CMAKE_INSTALL_DATADIR}/webapps/nasmon)
install(FILES nasmon.service DESTINATION lib/systemd/system)
