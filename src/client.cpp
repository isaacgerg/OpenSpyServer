// SPDX-License-Identifier: AGPL-3.0-only
#include <oss/client.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace oss {

namespace {
using Clock = std::chrono::steady_clock;
int msLeft(Clock::time_point end)
{
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
    return left > 0 ? int(left) : 0;
}
}

Client::~Client() { close(); }

void Client::close()
{
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
}

bool Client::connect(const std::string& host, uint16_t port, double timeoutSeconds)
{
    close();
    in_.clear(); used_ = 0; error_.clear();
    addrinfo hints{}, *found = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const int rc = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &found);
    if (rc != 0) { error_ = std::string("cannot find ") + host + ": " + gai_strerror(rc); return false; }
    const auto end = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(timeoutSeconds));
    for (addrinfo* a = found; a; a = a->ai_next) {
        const int fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        if (receiveBuffer_ > 0) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receiveBuffer_, sizeof receiveBuffer_);
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        int ok = ::connect(fd, a->ai_addr, a->ai_addrlen);
        if (ok != 0 && errno == EINPROGRESS) {
            pollfd p{fd, POLLOUT, 0};
            if (poll(&p, 1, msLeft(end)) == 1) {
                int err = 0; socklen_t len = sizeof err;
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
                ok = err == 0 ? 0 : -1;
                errno = err;
            } else { ok = -1; errno = ETIMEDOUT; }
        }
        if (ok == 0) {
            const int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            fd_ = fd;
            break;
        }
        error_ = std::string("cannot connect to ") + host + ":" + std::to_string(port) + ": " + std::strerror(errno);
        ::close(fd);
    }
    freeaddrinfo(found);
    if (fd_ < 0 && error_.empty()) error_ = "cannot connect to " + host;
    return fd_ >= 0;
}

bool Client::sendRaw(const void* bytes, size_t n)
{
    const char* p = static_cast<const char*>(bytes);
    while (n && fd_ >= 0) {
        const ssize_t sent = ::send(fd_, p, n, MSG_NOSIGNAL);
        if (sent > 0) { p += sent; n -= size_t(sent); continue; }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { pollfd f{fd_, POLLOUT, 0}; poll(&f, 1, 1000); continue; }
        if (sent < 0 && errno == EINTR) continue;
        error_ = std::string("sending failed: ") + std::strerror(errno);
        close();
    }
    return n == 0;
}

bool Client::send(const Fields& settings)
{
    const auto m = textMessage(Msg::Set, settings);
    return sendRaw(m.data(), m.size());
}

bool Client::hello(const Fields& fields)
{
    const auto m = textMessage(Msg::Hello, fields);
    return sendRaw(m.data(), m.size());
}

bool Client::ping(int64_t timestamp)
{
    uint8_t buf[8];
    const uint64_t v = uint64_t(timestamp);
    for (int i = 0; i < 8; i++) buf[i] = uint8_t(v >> (8 * i));
    const auto m = message(Msg::Ping, buf, sizeof buf);
    return sendRaw(m.data(), m.size());
}

std::optional<Client::Message> Client::read(double timeoutSeconds)
{
    const auto end = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(timeoutSeconds));
    for (;;) {
        MsgHeader h{};
        const Parse p = readMsgHeader(in_.data() + used_, in_.size() - used_, h);
        if (p == Parse::Bad) { error_ = "this is not an OpenSpyServer (its answer is not in the protocol)"; close(); return std::nullopt; }
        if (p == Parse::Ok && in_.size() - used_ >= MsgHeaderSize + h.length) {
            Message m{h.type, {in_.begin() + long(used_ + MsgHeaderSize), in_.begin() + long(used_ + MsgHeaderSize + h.length)}, h.flags};
            used_ += MsgHeaderSize + h.length;
            if (used_ == in_.size()) { in_.clear(); used_ = 0; }
            else if (used_ > (1u << 20)) { in_.erase(in_.begin(), in_.begin() + long(used_)); used_ = 0; }
            return m;
        }
        if (fd_ < 0) return std::nullopt;
        pollfd f{fd_, POLLIN, 0};
        const int ready = poll(&f, 1, msLeft(end));
        if (ready == 0) return std::nullopt;
        if (ready < 0) { if (errno == EINTR) continue; error_ = std::strerror(errno); close(); return std::nullopt; }
        uint8_t buf[65536];
        const ssize_t got = ::recv(fd_, buf, sizeof buf, 0);
        if (got > 0) { in_.insert(in_.end(), buf, buf + got); received_ += uint64_t(got); continue; }
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        error_ = got == 0 ? "the server closed the connection" : std::string("receiving failed: ") + std::strerror(errno);
        close();
        return std::nullopt;
    }
}

} // namespace oss
