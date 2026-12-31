// A typed JSON body must parse or fail cleanly, and what it yields must serialize to JSON again.

#include <cstdint>
#include <expected>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "erikslund/http/json.hpp"
#include "erikslund/http/request.hpp"
#include "fuzz_support.hpp"

namespace erikslund::http::fuzz {
namespace {

enum class Level : uint8_t { Low, High };

struct Entry {
    std::string name;
    int32_t weight = 0;
    std::optional<std::string> note;
};

// One field per shape Glaze reads through a different path.
struct Document {
    std::string title;
    bool enabled = false;
    uint64_t total = 0;
    int8_t small = 0;
    double ratio = 0.0;
    Level level = Level::Low;
    std::vector<Entry> entries;
    std::map<std::string, std::vector<int64_t>> series;
    std::optional<Entry> parent;
};

[[nodiscard]] std::vector<char> request_carrying(std::string_view body) {
    std::string request = std::format("POST / HTTP/1.1\r\nHost: a\r\nContent-Type: application/json"
                                      "\r\nContent-Length: {}\r\n\r\n",
                                      body.size());
    request += body;
    // A string keeps a NUL after its last byte, where a connection's read buffer promises nothing.
    // An allocation of the exact size lets ASan catch a reader that looks for one.
    return {request.begin(), request.end()};
}

void round_trip(std::string_view body) {
    const std::vector<char> wire = request_carrying(body);
    const std::expected<ParsedRequest, ParseError> parsed =
        parse_request(std::string_view(wire), RequestLimits{});
    require(parsed.has_value(), "the harness sends a valid request");

    const std::expected<Document, JsonError> document = parse_json_body<Document>(parsed->request);
    if (!document.has_value()) {
        require(json_error_response(document.error()).status() != Status::Ok,
                "a refused body answers with an error");
        return;
    }
    const Response response = json_response(*document);
    require(response.status() == Status::Ok, "a parsed document serializes");

    const std::vector<char> again_wire = request_carrying(response.body());
    const std::expected<ParsedRequest, ParseError> again =
        parse_request(std::string_view(again_wire), RequestLimits{});
    if (again.has_value())
        require(parse_json_body<Document>(again->request).has_value(),
                "the library reads back the JSON it wrote");
}

} // namespace
} // namespace erikslund::http::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    erikslund::http::fuzz::round_trip(erikslund::http::fuzz::FuzzInput(data, size).rest());
    return 0;
}
