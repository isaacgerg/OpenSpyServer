// SPDX-License-Identifier: AGPL-3.0-only
#include "platform.h"
#include "directory.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>
#ifdef _WIN32
#include <iphlpapi.h>
#include <windows.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#ifdef __APPLE__
#include <net/route.h>
#include <sys/sysctl.h>
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

namespace oss::net {

#ifdef _WIN32

namespace {
int errnoOf(int e)
{
    switch (e) {
    case 0: return 0;
    case WSAEWOULDBLOCK: return EAGAIN;
    case WSAEINPROGRESS: return EINPROGRESS;
    case WSAEINTR: return EINTR;
    case WSAEACCES: return EACCES;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAECONNRESET: case WSAECONNABORTED: return ECONNRESET;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAEMFILE: return EMFILE;
    case WSAENOBUFS: return ENOBUFS;
    default: return EIO;
    }
}
template <class T> T told(T result) { if (result < 0) errno = errnoOf(WSAGetLastError()); return result; }
int fromSocket(SOCKET s) { if (s == INVALID_SOCKET) { errno = errnoOf(WSAGetLastError()); return -1; } return int(s); }    // handles fit in 32 bits
}

bool begin() { WSADATA d{}; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }
int open(int family, int type, int protocol) { return fromSocket(::socket(family, type, protocol)); }
void close(int fd) { ::closesocket(SOCKET(fd)); }
void setNonBlocking(int fd) { u_long on = 1; ::ioctlsocket(SOCKET(fd), FIONBIO, &on); }
bool setOption(int fd, int level, int name, int value) { return ::setsockopt(SOCKET(fd), level, name, reinterpret_cast<const char*>(&value), sizeof value) == 0; }
void keepPort(int fd) { setOption(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1); }      // SO_REUSEADDR would let another program in
bool serve(int fd, const sockaddr* at, socklen_t length) { return told(::bind(SOCKET(fd), at, length)) == 0 && told(::listen(SOCKET(fd), 16)) == 0; }
int accept(int fd, sockaddr* from, socklen_t* length) { return fromSocket(::accept(SOCKET(fd), from, length)); }
int connect(int fd, const sockaddr* to, socklen_t length)
{
    const int rc = told(::connect(SOCKET(fd), to, length));
    if (rc < 0 && errno == EAGAIN) errno = EINPROGRESS;
    return rc;
}
int connectError(int fd)
{
    int e = 0, n = sizeof e;
    ::getsockopt(SOCKET(fd), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&e), &n);
    return errnoOf(e);
}
long send(int fd, const void* bytes, size_t n) { return told(::send(SOCKET(fd), static_cast<const char*>(bytes), int(n > (1u << 30) ? 1u << 30 : n), 0)); }
long recv(int fd, void* bytes, size_t n) { return told(::recv(SOCKET(fd), static_cast<char*>(bytes), int(n), 0)); }
pollfd watch(int fd, short events) { pollfd p{}; p.fd = SOCKET(fd); p.events = events; return p; }
int poll(pollfd* fds, size_t n, int ms) { return told(::WSAPoll(fds, ULONG(n), ms)); }
std::string errorText(int error)
{
    switch (error) {                                    // the C library knows no words for these
    case EADDRINUSE: return "Address already in use";
    case EADDRNOTAVAIL: return "Cannot assign requested address";
    case ECONNREFUSED: return "Connection refused";
    case ECONNRESET: return "Connection reset";
    case ETIMEDOUT: return "Connection timed out";
    case EHOSTUNREACH: return "No route to host";
    case ENETUNREACH: return "Network is unreachable";
    default: return std::strerror(error);
    }
}

/// Windows cannot poll a pipe, so this is a connection of the program to itself.
bool wakePipe(int fds[2])
{
    fds[0] = fds[1] = -1;
    const int door = open(AF_INET, SOCK_STREAM, 0);
    if (door < 0) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof a;
    keepPort(door);
    if (::bind(SOCKET(door), reinterpret_cast<sockaddr*>(&a), n) == 0 && ::listen(SOCKET(door), 1) == 0 && ::getsockname(SOCKET(door), reinterpret_cast<sockaddr*>(&a), &n) == 0) {
        fds[1] = open(AF_INET, SOCK_STREAM, 0);
        sockaddr_in mine{}, caller{};
        if (fds[1] >= 0 && connect(fds[1], reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
            n = sizeof mine;
            ::getsockname(SOCKET(fds[1]), reinterpret_cast<sockaddr*>(&mine), &n);
            n = sizeof caller;
            fds[0] = accept(door, reinterpret_cast<sockaddr*>(&caller), &n);
            if (fds[0] >= 0 && caller.sin_port != mine.sin_port) { close(fds[0]); fds[0] = -1; }     // somebody else was quicker
        }
    }
    close(door);
    if (fds[0] < 0) { if (fds[1] >= 0) close(fds[1]); fds[1] = -1; return false; }
    setNonBlocking(fds[0]);
    setNonBlocking(fds[1]);
    setOption(fds[1], IPPROTO_TCP, TCP_NODELAY, 1);
    return true;
}
void wake(int fd) { const char one = 1; send(fd, &one, 1); }
void drain(int fd) { char b[256]; while (recv(fd, b, sizeof b) > 0) {} }
void closeWakePipe(int fds[2]) { close(fds[0]); close(fds[1]); }

#else

bool begin() { return true; }
int open(int family, int type, int protocol)
{
    const int fd = ::socket(family, type, protocol);
#ifdef SO_NOSIGPIPE
    if (fd >= 0) setOption(fd, SOL_SOCKET, SO_NOSIGPIPE, 1);
#endif
    return fd;
}
void close(int fd) { ::close(fd); }
void setNonBlocking(int fd) { ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }
bool setOption(int fd, int level, int name, int value) { return ::setsockopt(fd, level, name, &value, sizeof value) == 0; }
void keepPort(int fd) { setOption(fd, SOL_SOCKET, SO_REUSEADDR, 1); }
bool serve(int fd, const sockaddr* at, socklen_t length) { return ::bind(fd, at, length) == 0 && ::listen(fd, 16) == 0; }
int accept(int fd, sockaddr* from, socklen_t* length) { return ::accept(fd, from, length); }
int connect(int fd, const sockaddr* to, socklen_t length) { return ::connect(fd, to, length); }
int connectError(int fd)
{
    int e = 0;
    socklen_t n = sizeof e;
    ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &n);
    return e;
}
long send(int fd, const void* bytes, size_t n) { return long(::send(fd, bytes, n, MSG_NOSIGNAL)); }
long recv(int fd, void* bytes, size_t n) { return long(::recv(fd, bytes, n, 0)); }
pollfd watch(int fd, short events) { return {fd, events, 0}; }
int poll(pollfd* fds, size_t n, int ms) { return ::poll(fds, nfds_t(n), ms); }
std::string errorText(int error) { return std::strerror(error); }
bool wakePipe(int fds[2])
{
    if (::pipe(fds) != 0) return false;
    setNonBlocking(fds[0]);
    setNonBlocking(fds[1]);
    return true;
}
void wake(int fd) { const char one = 1; if (::write(fd, &one, 1) < 0) {} }        // a full pipe wakes it too
void drain(int fd) { char b[256]; while (::read(fd, b, sizeof b) > 0) {} }
void closeWakePipe(int fds[2]) { ::close(fds[0]); ::close(fds[1]); }

#endif

} // namespace oss::net

namespace oss::platform {

#ifdef _WIN32

void* openLibrary(const char* name)
{
    // Beside the program or in the system's folder, but not in the folder the program happens to be started from.
    const bool path = std::strpbrk(name, "\\/") != nullptr;
    return reinterpret_cast<void*>(LoadLibraryExA(name, nullptr, path ? LOAD_WITH_ALTERED_SEARCH_PATH : LOAD_LIBRARY_SEARCH_DEFAULT_DIRS));
}
void* symbol(void* library, const char* name) { return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name)); }
void closeLibrary(void* library) { FreeLibrary(static_cast<HMODULE>(library)); }
tm utcTime(time_t t) { tm p{}; gmtime_s(&p, &t); return p; }
tm localTime(time_t t) { tm p{}; localtime_s(&p, &t); return p; }
time_t fromUtc(tm parts) { return _mkgmtime(&parts); }
void* mapFile(const std::string& path, size_t& size)
{
    const HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER bytes{};
    void* p = nullptr;
    if (GetFileSizeEx(file, &bytes) && bytes.QuadPart > 0)
        if (const HANDLE map = CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
            p = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
            CloseHandle(map);
        }
    CloseHandle(file);
    size = size_t(bytes.QuadPart);
    return p;
}
void unmapFile(void* memory, size_t) { UnmapViewOfFile(memory); }
bool isRoot() { return false; }
bool stderrHasTimes() { return false; }
std::string systemName()
{
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    using GetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);          // GetVersionEx() says Windows 8 to programs it does not know
    if (const auto f = reinterpret_cast<GetVersion>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion")))) f(&v);
    return "Windows " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." + std::to_string(v.dwBuildNumber) + " x86_64";
}
std::string defaultGateway()
{
    ULONG size = 0;
    GetIpForwardTable(nullptr, &size, FALSE);
    std::vector<uint32_t> room(size / 4 + 1);
    auto* table = reinterpret_cast<MIB_IPFORWARDTABLE*>(room.data());
    if (GetIpForwardTable(table, &size, FALSE) != NO_ERROR) return {};
    const MIB_IPFORWARDROW* best = nullptr;
    for (DWORD i = 0; i < table->dwNumEntries; i++) {
        const auto& r = table->table[i];
        if (r.dwForwardDest == 0 && r.dwForwardMask == 0 && r.dwForwardNextHop != 0 && (!best || r.dwForwardMetric1 < best->dwForwardMetric1)) best = &r;
    }
    if (!best) return {};
    in_addr a{};
    a.s_addr = best->dwForwardNextHop;
    char text[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &a, text, sizeof text);
    return text;
}

#else

void* openLibrary(const char* name)
{
    void* lib = ::dlopen(name, RTLD_NOW | RTLD_LOCAL);
#ifdef __APPLE__
    // Where Homebrew and installers put libraries; macOS does not look there by itself.
    if (!lib && !std::strchr(name, '/'))
        for (const char* folder : {"/opt/homebrew/lib/", "/usr/local/lib/"})
            if ((lib = ::dlopen((std::string(folder) + name).c_str(), RTLD_NOW | RTLD_LOCAL))) break;
#endif
    return lib;
}
void* symbol(void* library, const char* name) { return ::dlsym(library, name); }
void closeLibrary(void* library) { ::dlclose(library); }
tm utcTime(time_t t) { tm p{}; gmtime_r(&t, &p); return p; }
tm localTime(time_t t) { tm p{}; localtime_r(&t, &p); return p; }
time_t fromUtc(tm parts) { return timegm(&parts); }
void* mapFile(const std::string& path, size_t& size)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return nullptr;
    struct stat st{};
    void* p = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 ? ::mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    ::close(fd);
    if (p == MAP_FAILED) return nullptr;
    size = size_t(st.st_size);
    ::madvise(p, size, MADV_RANDOM);                    // a search reads a few places far apart
    return p;
}
void unmapFile(void* memory, size_t size) { ::munmap(memory, size); }
bool isRoot() { return ::geteuid() == 0; }
bool stderrHasTimes()
{
    const char* journal = std::getenv("JOURNAL_STREAM");            // the device and inode of the journal's end
    unsigned long long device = 0, inode = 0;
    struct stat st{};
    return journal && std::sscanf(journal, "%llu:%llu", &device, &inode) == 2 && ::fstat(2, &st) == 0 &&
           device == (unsigned long long)st.st_dev && inode == (unsigned long long)st.st_ino;
}
std::string systemName()
{
    utsname u{};
    return ::uname(&u) == 0 ? std::string(u.sysname) + " " + u.release + " " + u.machine : std::string();
}
#ifdef __APPLE__
std::string defaultGateway()
{
    int what[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_GATEWAY};
    size_t size = 0;
    if (sysctl(what, 6, nullptr, &size, nullptr, 0) != 0 || size == 0) return {};
    std::vector<char> all(size);
    if (sysctl(what, 6, all.data(), &size, nullptr, 0) != 0) return {};
    for (size_t at = 0; at + sizeof(rt_msghdr) <= size;) {
        rt_msghdr m;
        std::memcpy(&m, all.data() + at, sizeof m);
        if (m.rtm_msglen == 0 || at + m.rtm_msglen > size) break;
        // The destination, then the gateway, each padded to four bytes
        if ((m.rtm_addrs & (RTA_DST | RTA_GATEWAY)) == (RTA_DST | RTA_GATEWAY)) {
            sockaddr_in to{}, by{};
            const char* p = all.data() + at + sizeof m;
            const size_t first = size_t(uint8_t(p[0])), skip = first ? (first + 3) / 4 * 4 : 4;
            if (sizeof m + skip + sizeof by <= m.rtm_msglen) {
                std::memcpy(&to, p, first < sizeof to ? first : sizeof to);
                std::memcpy(&by, p + skip, sizeof by);
                if (to.sin_addr.s_addr == 0 && by.sin_family == AF_INET) {
                    char text[INET_ADDRSTRLEN] = "";
                    inet_ntop(AF_INET, &by.sin_addr, text, sizeof text);
                    return text;
                }
            }
        }
        at += m.rtm_msglen;
    }
    return {};
}
#else
std::string defaultGateway()
{
    std::FILE* f = std::fopen("/proc/net/route", "r");
    if (!f) return {};
    char text[4096];
    const size_t n = std::fread(text, 1, sizeof text, f);
    std::fclose(f);
    return directory::defaultGateway({text, n});
}
#endif

#endif

bool replaceFile(const std::string& from, const std::string& to)
{
    std::error_code e;
    std::filesystem::rename(from, to, e);
    if (e) errno = e.value();
    return !e;
}

} // namespace oss::platform
