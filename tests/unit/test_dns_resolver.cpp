// Copyright (C) 2025-2026 356C LLC
// TEST_MIRROR_OK: exercises libhv/base/dns_resolv.h, a file created by
// patches/libhv_dns_resolver.patch SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/unique_temp_dir.h"
#include "libhv/base/dns_resolv.h"

#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace std::string_literals;

TEST_CASE("dns_resolv_build_query() encodes host names and refuses bad ones", "[dns][query]") {
    uint8_t buf[512];
    std::string long_hostname(1, 'a');
    for (int i = 1; i < 128; i++) {
        long_hostname += ".a";
    }
    const std::string long_label = std::string(64, 'a') + ".com";

    struct Row {
        const char* name;
        const char* host;
        std::string question; ///< the labels from offset 12; empty = refused
    };
    const Row rows[] = {
        {"two labels", "example.com",
         "\x07"
         "example"
         "\x03"
         "com\0"s},
        {"three labels", "api.github.com",
         "\x03"
         "api"
         "\x06"
         "github"
         "\x03"
         "com\0"s},
        {"single label", "localhost",
         "\x09"
         "localhost\0"s},
        {"trailing dot", "example.com.",
         "\x07"
         "example"
         "\x03"
         "com\0"s},
        {"null", nullptr, ""},
        {"empty", "", ""},
        {"label over 63", long_label.c_str(), ""},
        {"empty label", "example..com", ""},
        {"name over 253", long_hostname.c_str(), ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const int len = dns_resolv_build_query(row.host, buf, sizeof(buf));
        if (row.question.empty()) {
            CHECK(len == -1);
            continue;
        }
        // Header (RD set, one question, no records), labels, type A, class IN.
        REQUIRE(len == static_cast<int>(12 + row.question.size() + 4));
        CHECK(std::string(buf + 2, buf + 12) == "\x01\0\0\x01\0\0\0\0\0\0"s);
        CHECK(std::string(buf + 12, buf + len) == row.question + "\0\x01\0\x01"s);
    }

    CHECK(dns_resolv_build_query("example.com", nullptr, sizeof(buf)) == -1);
    CHECK(dns_resolv_build_query("example.com", buf, 10) == -1);
}

// A minimal DNS response: the question, then an optional CNAME and nanswer A records.
static int build_test_response(uint8_t* buf, uint8_t rcode, uint16_t nanswer, uint32_t answer_ip,
                               bool cname = false) {
    memset(buf, 0, 512);
    const std::string question = "\x03"
                                 "api"
                                 "\x06"
                                 "github"
                                 "\x03"
                                 "com\0\0\x01\0\x01"s;
    // Name pointer to the question, type CNAME, class IN, TTL 60, github.github.io.
    const std::string alias = "\xC0\x0C\0\x05\0\x01\0\0\0\x3C\0\x12\x06"
                              "github"
                              "\x06"
                              "github"
                              "\x02"
                              "io\0"s;

    buf[0] = 0x12;
    buf[1] = 0x34;         // txid
    buf[2] = 0x81;         // QR=1, RD=1
    buf[3] = 0x80 | rcode; // RA=1, RCODE
    buf[5] = 0x01;         // 1 question
    buf[7] = static_cast<uint8_t>(nanswer + (cname ? 1 : 0));

    int off = 12;
    const auto append = [&](const std::string& bytes) {
        memcpy(buf + off, bytes.data(), bytes.size());
        off += static_cast<int>(bytes.size());
    };
    append(question);
    if (cname) {
        append(alias);
    }
    for (uint16_t i = 0; i < nanswer; i++) {
        // Name pointer, type A, class IN, TTL 60, RDLENGTH 4, address.
        append("\xC0\x0C\0\x01\0\x01\0\0\0\x3C\0\x04"s);
        const uint32_t ip = htonl(answer_ip + i);
        memcpy(buf + off, &ip, 4);
        off += 4;
    }
    return off;
}

TEST_CASE("dns_resolv_parse_response() takes the first A record or refuses",
          "[dns][response][cname]") {
    struct Row {
        const char* name;
        uint8_t rcode;
        uint16_t answers;
        bool cname;
        bool is_query;  ///< QR bit cleared
        int cut;        ///< bytes cut off the end
        const char* ip; ///< nullptr = refused
    };
    const Row rows[] = {
        {"one A record", 0, 1, false, false, 0, "140.82.121.6"},
        {"several A records", 0, 3, false, false, 0, "140.82.121.6"},
        {"CNAME then A", 0, 1, true, false, 0, "140.82.121.6"},
        {"not a response", 0, 1, false, true, 0, nullptr},
        {"NXDOMAIN", 3, 0, false, false, 0, nullptr},
        {"SERVFAIL", 2, 0, false, false, 0, nullptr},
        {"no answers", 0, 0, false, false, 0, nullptr},
        {"truncated answer", 0, 1, false, false, 6, nullptr},
    };
    uint8_t pkt[512];
    struct in_addr addr;
    for (const Row& row : rows) {
        INFO(row.name);
        const int len = build_test_response(pkt, row.rcode, row.answers, 0x8C527906, row.cname);
        if (row.is_query) {
            pkt[2] &= ~0x80;
        }
        const int ret = dns_resolv_parse_response(pkt, len - row.cut, &addr);
        if (!row.ip) {
            CHECK(ret == -1);
            continue;
        }
        REQUIRE(ret == 0);
        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &addr, ip_str, sizeof(ip_str));
        CHECK(std::string(ip_str) == row.ip);
    }

    uint8_t dummy[12] = {};
    CHECK(dns_resolv_parse_response(nullptr, 100, &addr) == -1);
    CHECK(dns_resolv_parse_response(dummy, sizeof(dummy), nullptr) == -1);
    CHECK(dns_resolv_parse_response(dummy, 8, &addr) == -1);
}

TEST_CASE("dns_resolv_get_nameservers_from() parses resolv.conf", "[dns][resolv]") {
    struct Row {
        const char* name;
        const char* text;
        int max;
        std::vector<std::string> servers;
    };
    const Row rows[] = {
        {"typical",
         "# Generated by NetworkManager\nnameserver 192.168.1.1\nnameserver 8.8.8.8\nsearch "
         "local\n",
         DNS_RESOLV_MAX_NAMESERVERS,
         {"192.168.1.1", "8.8.8.8"}},
        {"comments and blank lines",
         "# comment\n; another comment\n\n  \nnameserver 10.0.0.1\n",
         DNS_RESOLV_MAX_NAMESERVERS,
         {"10.0.0.1"}},
        {"respects max count",
         "nameserver 1.1.1.1\nnameserver 2.2.2.2\nnameserver 3.3.3.3\n",
         2,
         {"1.1.1.1", "2.2.2.2"}},
        {"leading whitespace",
         "  nameserver 10.0.0.1\n\tnameserver 10.0.0.2\n",
         DNS_RESOLV_MAX_NAMESERVERS,
         {"10.0.0.1", "10.0.0.2"}},
        // AD5M Forge-X annotates each line. The address alone must come out, or inet_pton
        // rejects it and the static-glibc device fails every HTTPS lookup.
        {"trailing comments",
         "search lan # eth0\nnameserver 192.168.1.1 # eth0\nnameserver 9.9.9.9 # eth0\n",
         DNS_RESOLV_MAX_NAMESERVERS,
         {"192.168.1.1", "9.9.9.9"}},
    };
    char nameservers[DNS_RESOLV_MAX_NAMESERVERS][DNS_RESOLV_NAMESERVER_LEN];
    for (const Row& row : rows) {
        INFO(row.name);
        const std::string path = helix::test::unique_temp_file("test_resolv", "conf");
        FILE* fp = fopen(path.c_str(), "w");
        REQUIRE(fp != nullptr);
        fputs(row.text, fp);
        fclose(fp);

        const int count = dns_resolv_get_nameservers_from(path.c_str(), nameservers, row.max);
        remove(path.c_str());
        REQUIRE(count == static_cast<int>(row.servers.size()));
        for (int i = 0; i < count; ++i) {
            CHECK(std::string(nameservers[i]) == row.servers[i]);
        }
    }

    // FIXED_TMP_OK: read-only input: the file does not exist
    CHECK(dns_resolv_get_nameservers_from("/tmp/nonexistent_resolv.conf", nameservers,
                                          DNS_RESOLV_MAX_NAMESERVERS) == 0);
    CHECK(dns_resolv_get_nameservers_from(nullptr, nameservers, DNS_RESOLV_MAX_NAMESERVERS) == 0);
}
