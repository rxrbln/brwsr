// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <arpa/inet.h>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

struct File {
    std::string type, body;
    std::string after = {}; // another path: the answer waits until that was asked for; 404 if it is not within 3 s
    std::string status = "200 OK";
    std::string to = {};    // it redirects there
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
        {
            const std::lock_guard<std::mutex> lock(_mu);
            _stop = true;
            for (const int c : _open) ::shutdown(c, SHUT_RDWR);
        }
        _more.notify_all();
        ::shutdown(_fd, SHUT_RDWR);
        _thread.join();
        ::close(_fd);
    }
    std::string origin;
    void add(const std::string& path, File file) { // before something asks for it
        const std::lock_guard<std::mutex> lock(_mu);
        _files[path] = std::move(file);
    }

private:
    void run() {
        std::vector<std::thread> answers;
        for (int c; (c = ::accept(_fd, nullptr, nullptr)) >= 0;) {
            {
                const std::lock_guard<std::mutex> lock(_mu);
                _open.insert(c);
                if (_stop) break;
            }
            answers.emplace_back([this, c] { answer(c); });
        }
        for (std::thread& t : answers) t.join();
        for (const int c : _open) ::close(c);
    }

    void answer(int c) {
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = ::read(c, buf, sizeof(buf));
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
        }
        const size_t at = req.find(' ') + 1;
        std::unique_lock<std::mutex> lock(_mu);
        const auto f = _files.find(req.substr(at, req.find_first_of(" ?", at) - at));
        const File none, request{"text/plain", req}, asked{"text/plain", _asked};
        const File& file = req.starts_with("GET /request ") || req.starts_with("POST /request ") ? request : req.starts_with("GET /asked?") ? asked : f == _files.end() ? none : f->second;
        if (&file != &asked) _asked += req.substr(at, req.find(' ', at) - at) + '\n';
        _more.notify_all();
        const bool there = &file != &none && (file.after.empty() || _more.wait_for(lock, std::chrono::seconds(3), [&] { return _stop || _asked.find(file.after + '\n') != std::string::npos; }));
        lock.unlock();
        std::string res = std::string("HTTP/1.1 ") + (!file.to.empty() ? "302 Found" : there ? file.status.c_str() : "404 Not Found") + "\r\nConnection: close\r\n";
        if (!file.to.empty()) res += "Location: " + file.to + "\r\n";
        if (!file.type.empty()) res += "Content-Type: " + file.type + "\r\n";
        res += "Content-Length: " + std::to_string(file.body.size()) + "\r\n\r\n" + file.body;
        for (size_t sent = 0; sent < res.size();) {
            const ssize_t n = ::send(c, res.data() + sent, res.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
        lock.lock();
        if (_open.erase(c)) ::close(c);
    }

    Files _files;
    std::string _asked; // the paths so far, for /asked?
    int _fd;
    bool _stop = false;
    std::set<int> _open;
    std::mutex _mu;
    std::condition_variable _more;
    std::thread _thread;
};
