// SPDX-License-Identifier: AGPL-3.0-only
#include "announcer.h"
#include "directory.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace oss::directory {

using namespace std::chrono;

Announcer::Announcer(std::string host, int port, double seconds, std::function<void(bool, const std::string&)> log)
    : host_(std::move(host)), port_(port), seconds_(seconds), log_(std::move(log)), thread_([this] { run(); })
{
}

Announcer::~Announcer()
{
    { std::lock_guard l(mu_); stop_ = true; }
    cv_.notify_all();
    thread_.join();
}

void Announcer::set(std::string request, bool now)
{
    {
        std::lock_guard l(mu_);
        if (request.empty() || request_.empty()) status_ = Status{};
        now = now || (request_.empty() && !request.empty());
        request_ = std::move(request);
        now_ = now_ || now;
    }
    if (now) cv_.notify_all();
}

Announcer::Status Announcer::status() const { std::lock_guard l(mu_); return status_; }

void Announcer::run()
{
    int failures = 0;
    auto next = steady_clock::now();
    std::unique_lock l(mu_);
    while (!stop_) {
        if (request_.empty()) { cv_.wait(l, [this] { return stop_ || !request_.empty(); }); continue; }
        cv_.wait_until(l, next, [this] { return stop_ || now_; });
        if (stop_) break;
        if (request_.empty() || (!now_ && steady_clock::now() < next)) continue;
        now_ = false;
        const std::string request = request_;
        l.unlock();
        std::string outcome;
        const bool ok = sendOnce(request, outcome);
        l.lock();
        failures = ok ? 0 : std::min(failures + 1, 6);
        const double wait = ok ? seconds_ : std::min(seconds_ * double(1 << (failures - 1)), 300.0);
        next = steady_clock::now() + duration_cast<steady_clock::duration>(duration<double>(wait));
        if (request_.empty()) continue;                    // turned off meanwhile
        const bool changed = status_.text != outcome;
        status_.ok = ok;
        status_.text = outcome;
        status_.unixTime = std::time(nullptr);
        if (ok) status_.sent++;
        if (changed && log_) { l.unlock(); log_(ok, outcome); l.lock(); }
    }
}

bool Announcer::sendOnce(const std::string& request, std::string& outcome)
{
    addrinfo hints{}, *found = nullptr;
    hints.ai_family = AF_INET;                             // the directory lists the IPv4 address it is called from
    hints.ai_socktype = SOCK_STREAM;
    if (const int rc = getaddrinfo(host_.c_str(), std::to_string(port_).c_str(), &hints, &found); rc != 0 || !found) {
        outcome = "the directory's address was not found (" + std::string(gai_strerror(rc)) + ")";
        return false;
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { freeaddrinfo(found); outcome = "no socket"; return false; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    auto ready = [fd](short what, int ms) { pollfd p{fd, what, 0}; return poll(&p, 1, ms) == 1; };
    int err = connect(fd, found->ai_addr, found->ai_addrlen) == 0 ? 0 : errno;
    freeaddrinfo(found);
    if (err == EINPROGRESS) {
        err = ETIMEDOUT;
        socklen_t n = sizeof err;
        if (ready(POLLOUT, 5000)) getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &n);
    }
    if (err) { close(fd); outcome = "the directory could not be reached (" + std::string(std::strerror(err)) + ")"; return false; }
    for (size_t at = 0; at < request.size();) {
        if (!ready(POLLOUT, 5000)) { close(fd); outcome = "the directory stopped taking the listing"; return false; }
        const ssize_t n = send(fd, request.data() + at, request.size() - at, MSG_NOSIGNAL);
        if (n > 0) { at += size_t(n); continue; }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        close(fd);
        outcome = "the directory closed the connection";
        return false;
    }
    std::string reply;
    while (reply.find("\r\n\r\n") == std::string::npos && reply.size() < 8192 && ready(POLLIN, 3000)) {
        char b[2048];
        const ssize_t n = recv(fd, b, sizeof b, 0);
        if (n <= 0) break;
        reply.append(b, size_t(n));
    }
    close(fd);
    const int code = replyStatus(reply);
    if (code == 0) { outcome = "sent; the directory gave no answer"; return true; }
    const bool ok = code >= 200 && code < 300;
    outcome = (ok ? "the directory took the listing (" : "the directory turned the listing down (") + std::to_string(code) + ")";
    return ok;
}

} // namespace oss::directory
