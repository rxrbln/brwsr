// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <arpa/inet.h>
#include <atomic>
#include <map>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

struct File {
    std::string type, body;
};
using Files = std::map<std::string, File>;

// Serves the files on a port of its own; there is no Content-Type for an empty type
class FileServer {
public:
    explicit FileServer(const Files& files) : _files(files), _fd(::socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        ::bind(_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(_fd, 32);
        ::getsockname(_fd, reinterpret_cast<sockaddr*>(&a), &len);
        origin = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port));
        _thread = std::thread([this] { run(); });
    }
    ~FileServer() {
        _stop = true;
        ::shutdown(_fd, SHUT_RDWR);
        _thread.join();
        ::close(_fd);
    }
    std::string origin;

private:
    void run() {
        for (int c; (c = ::accept(_fd, nullptr, nullptr)) >= 0 && !_stop; ::close(c)) {
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::read(c, buf, sizeof(buf));
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            const size_t at = req.find(' ') + 1;
            const auto f = _files.find(req.substr(at, req.find_first_of(" ?", at) - at));
            const File none, request{"text/plain", req}, asked{"text/plain", _asked};
            const File& file = req.starts_with("GET /request ") ? request : req.starts_with("GET /asked?") ? asked : f == _files.end() ? none : f->second;
            if (&file != &asked) _asked += req.substr(at, req.find(' ', at) - at) + '\n';
            std::string res = std::string("HTTP/1.1 ") + (&file == &none ? "404 Not Found" : "200 OK") + "\r\nConnection: close\r\n";
            if (!file.type.empty()) res += "Content-Type: " + file.type + "\r\n";
            res += "Content-Length: " + std::to_string(file.body.size()) + "\r\n\r\n" + file.body;
            for (size_t sent = 0; sent < res.size();) {
                const ssize_t n = ::write(c, res.data() + sent, res.size() - sent);
                if (n <= 0) break;
                sent += static_cast<size_t>(n);
            }
        }
    }

    Files _files;
    std::string _asked; // the paths so far, for /asked?
    int _fd;
    std::atomic<bool> _stop{false};
    std::thread _thread;
};
