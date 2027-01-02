// The address bar: which address or search comes of what people type
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "browser/typed_address.h"
#include "core/defaults.h"
#include "net/socket.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_typed_address_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

const std::string kSearch = std::string(kSearchPage) + "?" + kSearchField + "=";

// `search`: the words of the search when the server can not be reached; null if that is an error
void typed(const char* text, const std::string& url, const char* search = nullptr) {
    const TypedAddress got = typed_address(text);
    const std::string want = search ? kSearch + search : std::string();
    if (got.url != url || got.search != want)
        std::fprintf(stderr, "typed \"%s\": %s, search %s\n", text, got.url.c_str(), got.search.c_str());
    CHECK(got.url == url);
    CHECK(got.search == want);
}

void test_typed_addresses() {
    // A name without a dot is one of .com
    typed("heise", "https://heise.com", "heise");
    typed("  heise \n", "https://heise.com", "heise");
    typed("heise/security", "https://heise.com/security", "heise%2Fsecurity");
    typed("heise#top", "https://heise.com#top", "heise%23top");
    typed("42", "https://42.com", "42");
    typed("münchen", "https://münchen.com", "m%C3%BCnchen");
    // Others are as they stand
    typed("heise.de", "https://heise.de", "heise.de");
    typed("www.heise.de/a/b", "https://www.heise.de/a/b", "www.heise.de%2Fa%2Fb");
    typed("heise.de.", "https://heise.de.", "heise.de.");
    // What is for one server only is not told to the search engine
    typed("heise/?token=1", "https://heise.com/?token=1");
    typed("heise.de:8443/a", "https://heise.de:8443/a");
    typed("server:8443", "https://server:8443");
    typed("me:secret@heise.de/a", "https://me:secret@heise.de/a");
    typed("http://heise/a", "http://heise/a");
    typed("https://heise.de", "https://heise.de");
    // This computer and its network
    typed("localhost:8000/a", "http://localhost:8000/a");
    typed("printer.local", "http://printer.local");
    typed("192.168.1.2", "http://192.168.1.2");
    typed("[::1]:80/a", "http://[::1]:80/a");
    typed("about:home", "about:home");
    typed("/home/a b.html", "/home/a b.html");
    // Words
    typed("weather in berlin", kSearch + "weather+in+berlin");
    typed("heise.de security", kSearch + "heise.de+security");
    typed("a&b = c?", kSearch + "a%26b+%3D+c%3F");
    typed("größe xl", kSearch + "gr%C3%B6%C3%9Fe+xl");
    typed("c++", kSearch + "c%2B%2B");
    typed("what?", kSearch + "what%3F");
    typed("3.14", kSearch + "3.14");
    typed("a..b", kSearch + "a..b");
    typed("define:word", kSearch + "define%3Aword");
    typed("", "");
    typed("   ", "");
}

// Answers every request with the page "found", until it goes; then nobody listens at its port
struct Server {
    int fd = sockets::socket(AF_INET, SOCK_STREAM, 0);
    std::string port;
    std::atomic<bool> stop{false};
    std::thread thread;

    Server() {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(fd, 8);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = std::to_string(ntohs(a.sin_port));
        thread = std::thread([this] { run(); });
    }
    ~Server() {
        stop = true;
        thread.join();
        sockets::close(fd);
    }
    void run() {
        static const std::string kPage = "<title>found</title>";
        const std::string answer = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\nContent-Length: " + std::to_string(kPage.size()) + "\r\n\r\n" + kPage;
        while (!stop) {
            auto p = sockets::poll_fd(fd, POLLIN);
            if (sockets::poll(&p, 1, 20) <= 0) continue;
            const int c = sockets::accept(fd);
            if (c < 0) continue;
            char buf[4096];
            if (sockets::recv(c, buf, sizeof(buf), 0) > 0) sockets::send(c, answer.data(), answer.size(), 0);
            sockets::close(c);
        }
    }
};

void test_search_for_unreachable() {
    std::string closed;
    {
        Server gone;
        closed = "http://127.0.0.1:" + gone.port + "/";
    }
    Server server;
    const std::string search = "http://127.0.0.1:" + server.port + "/?q=word";
    const auto open = [](const std::string& url, const std::string& words) {
        Browser b(400, 300, true);
        b.navigate(url, true, {}, true, words);
        return b.window_title() + " " + b.current_url().str();
    };
    CHECK(open(closed, search).find("found") != std::string::npos);
    CHECK(open(closed, search).find(search) != std::string::npos);
    CHECK(open(closed, "").find("Load Error") != std::string::npos);
    CHECK(open(closed, closed + "?q=word").find("Load Error") != std::string::npos);
    // The server is there, but does not speak TLS: that is told, as a wrong certificate is
    CHECK(open("https://127.0.0.1:" + server.port + "/", search).find("Load Error") != std::string::npos);
    CHECK(open("http://127.0.0.1:" + server.port + "/page", search).find("/page") != std::string::npos);
}

} // namespace

void run_typed_address_tests() {
    test_typed_addresses();
    test_search_for_unreachable();
}
