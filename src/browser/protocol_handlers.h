// Pages that open the addresses of a scheme, as mailto: (HTML 8.10.1.4)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

class ProtocolHandlers {
public:
    struct Entry {
        std::string scheme, url; // url has %s where the address goes
        bool allowed = false;    // what the user said; also kept if it was no
    };
    const Entry* find(std::string_view scheme, std::string_view url) const;
    void add(Entry entry); // the last one that is allowed is used
    bool remove(std::string_view scheme, std::string_view url); // not an answer that was no
    // The page for an address of another kind, empty if the user allowed none for it
    std::string page_for(std::string_view address) const;

    void load(const std::string& path);
    void save(const std::string& path) const;

private:
    std::vector<Entry> _entries;
};

} // namespace brwsr
