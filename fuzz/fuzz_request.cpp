// The parser must accept the same request whether its bytes arrive at once or in pieces.

#include <algorithm>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>

#include "erikslund/http/request.hpp"
#include "fuzz_support.hpp"
#include "internal/request_parser.hpp"

namespace erikslund::http::fuzz {
namespace {

constexpr uint8_t kTightLimitsFlag = 0x01;

// Small enough for a short input to cross every limit.
constexpr RequestLimits kTightLimits{
    .max_request_line_bytes = 64,
    .max_header_block_bytes = 160,
    .max_header_count = 4,
    .max_target_bytes = 32,
    .max_body_bytes = 24,
};

[[nodiscard]] bool lies_inside(std::string_view part, std::string_view whole) {
    return part.empty() || (part.data() >= whole.data() &&
                            part.data() + part.size() <= whole.data() + whole.size());
}

[[nodiscard]] bool has_parent_segment(std::string_view path) {
    return path.contains("/../") || path.ends_with("/..");
}

[[nodiscard]] bool has_control_byte(std::string_view text) {
    return std::ranges::any_of(text, [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x20 || byte == 0x7F;
    });
}

void check_promises(const ParsedRequest& parsed, std::string_view bytes,
                    const RequestLimits& limits) {
    const Request& request = parsed.request;
    require(parsed.consumed_bytes <= bytes.size(), "consumed_bytes stays inside the buffer");
    require(parsed.body_offset <= parsed.consumed_bytes, "the body starts inside the request");
    require(request.body().size() == parsed.consumed_bytes - parsed.body_offset,
            "the body length agrees with the offsets");
    require(request.body().size() <= limits.max_body_bytes, "the body respects its limit");
    require(request.raw_target().size() <= limits.max_target_bytes,
            "the target respects its limit");
    require(request.headers().size() <= limits.max_header_count, "the header count is bounded");
    require(lies_inside(request.body(), bytes) && lies_inside(request.raw_target(), bytes) &&
                lies_inside(request.authority(), bytes),
            "borrowed views stay inside the buffer");

    require(request.method() != Method::None, "a parsed request has a method");
    require(request.path().starts_with('/'), "the path starts at the root");
    require(!request.path().contains('%'), "the path has no escape left to decode");
    require(!has_control_byte(request.path()), "the path has no control byte");
    require(!has_parent_segment(request.path()), "the path has no parent segment");
    require(!has_control_byte(request.authority()), "the authority has no control byte");

    for (const HeaderView& field : request.headers()) {
        require(!field.name.empty(), "every header has a name");
        require(lies_inside(field.name, bytes) && lies_inside(field.value, bytes),
                "header views stay inside the buffer");
        require(!field.value.contains('\r') && !field.value.contains('\n') &&
                    !field.value.contains('\0'),
                "a header value cannot carry a line break");
        require(request.header(field.name).has_value(), "a parsed header can be looked up");
    }
    const bool states_encodings = request.header("Accept-Encoding").has_value();
    require(request.wants_gzip() == (states_encodings && request.accepts_encoding("gzip")),
            "both questions about gzip have one answer");
    require(states_encodings || request.accepts_encoding("br"),
            "a request without Accept-Encoding takes any encoding");
    for (const std::string_view name : {"", "a", "q", "v"})
        if (const std::optional<std::string_view> value = request.query_param(name))
            require(!has_control_byte(*value), "a decoded query value has no control byte");
}

void require_same_request(const ParsedRequest& whole, const ParsedRequest& pieces) {
    require(whole.consumed_bytes == pieces.consumed_bytes, "both parses end at the same byte");
    require(whole.body_offset == pieces.body_offset, "both parses find the same body");
    require(whole.request.method() == pieces.request.method(), "both parses agree on the method");
    require(whole.request.raw_target() == pieces.request.raw_target(), "... on the target");
    require(whole.request.path() == pieces.request.path(), "... on the path");
    require(whole.request.query() == pieces.request.query(), "... on the query");
    require(whole.request.authority() == pieces.request.authority(), "... on the authority");
    require(whole.request.body() == pieces.request.body(), "... on the body");
    require(whole.request.keep_alive() == pieces.request.keep_alive(), "... on keep-alive");
    require(whole.request.wants_gzip() == pieces.request.wants_gzip(), "... on gzip");
    require(std::ranges::equal(whole.request.headers(), pieces.request.headers(),
                               [](const HeaderView& left, const HeaderView& right) {
                                   return left.name == right.name && left.value == right.value;
                               }),
            "... on the headers");
}

// Every prefix gets a fresh, exactly sized allocation, so a view into an old buffer is a crash.
void parse_in_pieces(std::string_view bytes, size_t piece_bytes, const RequestLimits& limits,
                     const std::expected<ParsedRequest, ParseError>& whole) {
    internal::RequestParser parser;
    std::unique_ptr<char[]> buffer;
    size_t received = 0;
    while (received < bytes.size()) {
        received = std::min(bytes.size(), received + piece_bytes);
        buffer.reset();
        buffer = std::make_unique_for_overwrite<char[]>(received);
        std::memcpy(buffer.get(), bytes.data(), received);

        const std::string_view prefix(buffer.get(), received);
        const std::expected<ParsedRequest, ParseError> parsed = parser.parse(prefix, limits);
        if (parsed.has_value()) {
            check_promises(*parsed, prefix, limits);
            require(whole.has_value(), "bytes accepted in pieces are accepted whole");
            require_same_request(*whole, *parsed);
            return;
        }
        if (parsed.error() != ParseError::NeedsMoreData) {
            require(!whole.has_value() && whole.error() != ParseError::NeedsMoreData,
                    "bytes refused in pieces are refused whole");
            return;
        }
    }
    require(bytes.empty() || (!whole.has_value() && whole.error() == ParseError::NeedsMoreData),
            "bytes still incomplete in pieces are incomplete whole");
}

} // namespace
} // namespace erikslund::http::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace erikslund::http;

    fuzz::FuzzInput input(data, size);
    const bool tight = (input.take_control_byte() & fuzz::kTightLimitsFlag) != 0;
    const size_t piece_bytes = size_t{input.take_control_byte()} + 1;
    const std::string_view bytes = input.rest();
    const RequestLimits limits = tight ? fuzz::kTightLimits : RequestLimits{};

    const std::expected<ParsedRequest, ParseError> whole = parse_request(bytes, limits);
    if (whole.has_value())
        fuzz::check_promises(*whole, bytes, limits);
    fuzz::parse_in_pieces(bytes, piece_bytes, limits, whole);
    return 0;
}
