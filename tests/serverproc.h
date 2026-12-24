// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Runs the real server program with the simulated radio on a port the system chooses, for the tests.
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <cstdint>
#include <sys/wait.h>
#include <unistd.h>

class ServerProcess {
public:
    explicit ServerProcess(std::vector<std::string> extra = {}, std::string device = "sim", std::string program = OSS_SERVER_PATH)
    {
        char name[] = "/tmp/oss-test-log-XXXXXX";
        const int logFd = mkstemp(name);
        logPath_ = name;
        int out[2];
        if (pipe(out) != 0) return;
        pid_ = fork();
        if (pid_ == 0) {
            dup2(out[1], 1); dup2(logFd, 2);
            close(out[0]); close(out[1]); close(logFd);
            std::vector<std::string> args = {program, "--device", device, "--port", "0", "--bind", "127.0.0.1", "--log", "none"};
            args.insert(args.end(), extra.begin(), extra.end());
            std::vector<char*> argv;
            for (auto& a : args) argv.push_back(a.data());
            argv.push_back(nullptr);
            execv(argv[0], argv.data());
            _exit(127);
        }
        close(out[1]); close(logFd);
        std::string line;
        char c;
        while (read(out[0], &c, 1) == 1) {                       // "listening on PORT"
            if (c != '\n') { line += c; continue; }
            if (std::sscanf(line.c_str(), "listening on %d", &port_) == 1) break;
            line.clear();
        }
        close(out[0]);
    }
    ~ServerProcess()
    {
        if (pid_ > 0) { kill(pid_, SIGTERM); int status; waitpid(pid_, &status, 0); }
        std::remove(logPath_.c_str());
    }
    uint16_t port() const { return uint16_t(port_); }
    pid_t pid() const { return pid_; }
    bool alive() const { int status; return pid_ > 0 && waitpid(pid_, &status, WNOHANG) == 0; }
    /// Memory in use, in MB.
    double memory() const
    {
        std::ifstream f("/proc/" + std::to_string(pid_) + "/status");
        for (std::string line; std::getline(f, line);) if (line.rfind("VmRSS:", 0) == 0) return std::atof(line.c_str() + 6) / 1024;
        return 0;
    }
    /// Processor time used so far, in seconds.
    double cpu() const
    {
        std::ifstream f("/proc/" + std::to_string(pid_) + "/stat");
        std::string text((std::istreambuf_iterator<char>(f)), {});
        std::istringstream in(text.substr(text.rfind(')') + 2));
        std::string skip;
        double user = 0, system = 0;
        for (int i = 0; i < 11; i++) in >> skip;
        in >> user >> system;
        return (user + system) / double(sysconf(_SC_CLK_TCK));
    }
    std::string log() const { std::ifstream f(logPath_); std::stringstream s; s << f.rdbuf(); return s.str(); }

private:
    pid_t pid_ = -1;
    int port_ = 0;
    std::string logPath_;
};
