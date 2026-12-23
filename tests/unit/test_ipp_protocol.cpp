// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ipp_protocol.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ipp;

namespace {

/// Appends one attribute as the wire carries it; an empty name is another value of the last one.
void append_attr(std::vector<uint8_t>& out, uint8_t tag, const std::string& name,
                 const std::string& value) {
    out.push_back(tag);
    for (const std::string* part : {&name, &value}) {
        out.push_back(static_cast<uint8_t>(part->size() >> 8));
        out.push_back(static_cast<uint8_t>(part->size() & 0xFF));
        out.insert(out.end(), part->begin(), part->end());
    }
}

std::vector<uint8_t> response_header(StatusCode status, uint8_t request_id) {
    const auto code = static_cast<uint16_t>(status);
    return {0x02,
            0x00,
            static_cast<uint8_t>(code >> 8),
            static_cast<uint8_t>(code & 0xFF),
            0x00,
            0x00,
            0x00,
            request_id};
}

} // namespace

// The request and response share one binary layout, so parse_response() reads a request back:
// its status field is the operation code.
TEST_CASE("IppRequest encodes a Print-Job the parser reads back", "[label][ipp]") {
    IppRequest req = build_print_job("ipp://printer.local/ipp/print", "my-label",
                                     "image/pwg-raster", "na_letter_8.5x11in");
    req.add_boolean("yes", true);
    req.add_boolean("no", false);
    req.begin_job_attributes();
    req.add_integer("copies", 0x01020304);
    const std::vector<uint8_t> head = req.encode();
    const IppResponse read = parse_response(head);

    CHECK(read.version_major == 2);
    CHECK(read.version_minor == 0);
    CHECK(static_cast<uint16_t>(read.status) == static_cast<uint16_t>(Operation::PRINT_JOB));
    CHECK(read.request_id == 1);
    CHECK(head.back() == static_cast<uint8_t>(ValueTag::END_OF_ATTRIBUTES));
    // A printer refuses a request whose first group is not opened
    CHECK(head[8] == static_cast<uint8_t>(ValueTag::OPERATION_ATTRIBUTES));

    // RFC 8011: charset and language come first.
    REQUIRE(read.operation_attributes.size() >= 2);
    CHECK(read.operation_attributes[0].name == "attributes-charset");
    CHECK(read.operation_attributes[1].name == "attributes-natural-language");

    struct Row {
        const char* name;
        ValueTag tag;
        const char* text;
    };
    const Row rows[] = {
        {"attributes-charset", ValueTag::CHARSET, "utf-8"},
        {"attributes-natural-language", ValueTag::NATURAL_LANGUAGE, "en"},
        {"printer-uri", ValueTag::URI, "ipp://printer.local/ipp/print"},
        {"job-name", ValueTag::NAME_WITHOUT_LANGUAGE, "my-label"},
        {"document-format", ValueTag::MIME_MEDIA_TYPE, "image/pwg-raster"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const IppValue* value = read.find_attribute(row.name);
        REQUIRE(value != nullptr);
        CHECK(value->tag == row.tag);
        CHECK(value->as_string() == row.text);
    }
    CHECK(std::string(head.begin(), head.end()).find("na_letter_8.5x11in") != std::string::npos);
    REQUIRE(read.find_attribute("yes") != nullptr);
    CHECK(read.find_attribute("yes")->tag == ValueTag::BOOLEAN);
    CHECK(read.find_attribute("yes")->as_boolean());
    REQUIRE(read.find_attribute("no") != nullptr);
    CHECK_FALSE(read.find_attribute("no")->as_boolean());
    // media opens the job group, so everything added after it lands there.
    REQUIRE(read.job_attributes.size() == 4);
    CHECK(read.job_attributes[0].name == "media");
    CHECK(read.job_attributes[3].name == "copies");
    CHECK(read.job_attributes[3].tag == ValueTag::INTEGER);
    CHECK(read.job_attributes[3].as_integer() == 0x01020304);

    // The document follows the end tag.
    std::vector<uint8_t> expected = head;
    const std::vector<uint8_t> document = {0xDE, 0xAD, 0xBE, 0xEF};
    expected.insert(expected.end(), document.begin(), document.end());
    CHECK(req.encode_with_data(document) == expected);

    const IppResponse query =
        parse_response(build_get_printer_attributes("ipp://printer.local/ipp/print",
                                                    {"printer-state", "printer-state-reasons"})
                           .encode());
    CHECK(static_cast<uint16_t>(query.status) == 0x000B);
    const auto wanted = query.find_all("requested-attributes");
    REQUIRE(wanted.size() == 2);
    CHECK(wanted[0]->as_string() == "printer-state");
    CHECK(wanted[1]->as_string() == "printer-state-reasons");
    CHECK(parse_response(IppRequest(Operation::PRINT_JOB, 42).encode()).request_id == 42);
}

TEST_CASE("IppResponse parses grouped and multi-valued attributes", "[label][ipp]") {
    std::vector<uint8_t> raw = response_header(StatusCode::OK, 1);
    raw.push_back(0x01);
    append_attr(raw, 0x47, "attributes-charset", "utf-8");
    raw.push_back(0x04);
    append_attr(raw, 0x21, "printer-state", std::string("\0\0\0\3", 4));
    append_attr(raw, 0x44, "document-format-supported", "application/pdf");
    append_attr(raw, 0x44, "", "image/pwg-raster");
    raw.push_back(0x03);

    const IppResponse resp = parse_response(raw);
    CHECK(resp.is_success());
    CHECK(resp.request_id == 1);
    REQUIRE(resp.find_attribute("attributes-charset") != nullptr);
    CHECK(resp.find_attribute("attributes-charset")->as_string() == "utf-8");
    REQUIRE(resp.find_attribute("printer-state") != nullptr);
    CHECK(resp.find_attribute("printer-state")->as_integer() == 3);
    CHECK(resp.find_attribute("nonexistent") == nullptr);
    const auto all = resp.find_all("document-format-supported");
    REQUIRE(all.size() == 2);
    CHECK(all[0]->as_string() == "application/pdf");
    CHECK(all[1]->as_string() == "image/pwg-raster");

    std::vector<uint8_t> refused = response_header(StatusCode::CLIENT_NOT_FOUND, 7);
    refused.push_back(0x03);
    const IppResponse error = parse_response(refused);
    CHECK(error.status == StatusCode::CLIENT_NOT_FOUND);
    CHECK(error.request_id == 7);
    CHECK_FALSE(error.is_success());
}

TEST_CASE("make_printer_uri builds the URI a printer expects", "[label][ipp][ipp_rp][2034]") {
    struct Row {
        const char* host;
        uint16_t port;
        const char* path;
        Transport transport;
        const char* uri;
    };
    const Row rows[] = {
        {"192.168.1.100", 9100, "ipp/print", Transport::Plain,
         "ipp://192.168.1.100:9100/ipp/print"},
        {"fe80::1", 631, "ipp/print", Transport::Plain, "ipp://[fe80::1]/ipp/print"},
        {"printer.local", 631, "ipp/print", Transport::Plain, "ipp://printer.local/ipp/print"},
        {"192.168.2.3", 631, "/printers/Canon_TS8350", Transport::Plain,
         "ipp://192.168.2.3/printers/Canon_TS8350"},
        {"192.168.2.3", 631, "", Transport::Plain, "ipp://192.168.2.3/ipp/print"},
        {"192.168.2.3", 8631, "ipp/print", Transport::Tls, "ipps://192.168.2.3:8631/ipp/print"},
    };
    for (const Row& row : rows) {
        INFO(row.uri);
        CHECK(make_printer_uri(row.host, row.port, row.path, row.transport) == row.uri);
    }
}

TEST_CASE("normalize_resource_path strips leading slashes and falls back to ipp/print",
          "[label][ipp][ipp_rp]") {
    CHECK(normalize_resource_path("ipp/print") == "ipp/print");
    CHECK(normalize_resource_path("printers/Canon_TS8350") == "printers/Canon_TS8350");
    CHECK(normalize_resource_path("/printers/Canon_TS8350") == "printers/Canon_TS8350");
    CHECK(normalize_resource_path("//ipp/print") == "ipp/print");
    CHECK(normalize_resource_path("") == "ipp/print");
    CHECK(normalize_resource_path("/") == "ipp/print");
}

TEST_CASE("IppResponse::is_success covers the 0x00xx status class only", "[label][ipp]") {
    struct Row {
        StatusCode status;
        bool success;
    };
    const Row rows[] = {
        {StatusCode::OK, true},
        {StatusCode::OK_IGNORED_ATTRIBUTES, true},
        {StatusCode::OK_CONFLICTING, true},
        {StatusCode::CLIENT_BAD_REQUEST, false},
        {StatusCode::SERVER_INTERNAL_ERROR, false},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<uint16_t>(row.status));
        IppResponse resp;
        resp.status = row.status;
        CHECK(resp.is_success() == row.success);
    }
}
