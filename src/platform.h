// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// What differs between Linux, macOS and Windows: sockets, libraries loaded while running, and a few facts about the machine.
#include <cerrno>
#include <cstddef>
#include <ctime>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#endif

/// Sockets are ints everywhere, and errno says why a call failed, on Windows too.
namespace oss::net {
bool begin();                                       ///< before the first socket
int open(int family, int type, int protocol);       ///< never raises SIGPIPE; -1: failed
void close(int fd);
void setNonBlocking(int fd);
bool setOption(int fd, int level, int name, int value);
/// Lets a server take its port again right after a restart, and no other program take it as well.
void keepPort(int fd);
bool serve(int fd, const sockaddr* at, socklen_t length);     ///< bind() and listen()
int accept(int fd, sockaddr* from, socklen_t* length);
int connect(int fd, const sockaddr* to, socklen_t length);
int connectError(int fd);                           ///< how a connect() that took its time went: 0 or an errno value
long send(int fd, const void* bytes, size_t n);
long recv(int fd, void* bytes, size_t n);
pollfd watch(int fd, short events);
int poll(pollfd* fds, size_t n, int ms);
std::string errorText(int error);
/// Two ends, both non-blocking: a byte written to [1] ends a poll() that watches [0].
bool wakePipe(int fds[2]);
void wake(int fd);
void drain(int fd);
void closeWakePipe(int fds[2]);
}

namespace oss::platform {
void* openLibrary(const char* name);                ///< nullptr: not there. A bare name is looked for where the system keeps libraries
void* symbol(void* library, const char* name);
void closeLibrary(void* library);
tm utcTime(time_t t);
tm localTime(time_t t);
time_t fromUtc(tm parts);
bool replaceFile(const std::string& from, const std::string& to);    ///< renames, also over a file that is there
/// A file as memory that is only read, brought in as it is looked at. nullptr: not a file that can be read, or empty.
void* mapFile(const std::string& path, size_t& size);
void unmapFile(void* memory, size_t size);
bool isRoot();
bool stderrHasTimes();                              ///< stderr goes to the systemd journal, which writes the time itself
std::string systemName();                           ///< "Linux 6.12.0 aarch64"
std::string defaultGateway();                       ///< the router's IPv4 address, or nothing
}
