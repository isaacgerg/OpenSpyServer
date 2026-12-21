// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// A small blocking client for POSIX systems: connect, send settings, read whole messages. The command-line client
// and the tests use it; a program with its own sockets needs only protocol.h.
#include <optional>
#include <string>
#include <vector>
#include <oss/protocol.h>

namespace oss {

class Client {
public:
    Client() = default;
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void setReceiveBuffer(int bytes) { receiveBuffer_ = bytes; }     ///< before connect(); 0 = the system's own
    bool connect(const std::string& host, uint16_t port, double timeoutSeconds = 5);
    void close();
    bool connected() const { return fd_ >= 0; }
    const std::string& error() const { return error_; }              ///< why connect() failed or the connection ended

    bool send(const Fields& settings);                               ///< a Set message
    bool hello(const Fields& fields);                                ///< a Hello message (v2+ handshake)
    bool ping(int64_t timestamp = 0);                                ///< a Ping probe (CapPing)
    bool sendRaw(const void* bytes, size_t n);

    struct Message { Msg type; std::vector<uint8_t> payload; uint8_t flags = 0; };
    /// The next whole message, waiting up to timeoutSeconds for it. Nothing: none came in time, or the connection
    /// ended (then connected() is false and error() says why).
    std::optional<Message> read(double timeoutSeconds);
    uint64_t bytesReceived() const { return received_; }

private:
    int fd_ = -1;
    int receiveBuffer_ = 0;
    std::string error_;
    std::vector<uint8_t> in_;
    size_t used_ = 0;
    uint64_t received_ = 0;
};

} // namespace oss
