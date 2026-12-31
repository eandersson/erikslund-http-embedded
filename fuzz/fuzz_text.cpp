// Escaping, decoding, compression and address rules, each held to what its header promises.

#include <algorithm>
#include <array>
#include <cstring>
#include <expected>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <zlib.h>

#include "erikslund/http/cidr.hpp"
#include "erikslund/http/text.hpp"
#include "fuzz_support.hpp"
#include "internal/compress.hpp"
#include "internal/conditional_request.hpp"

namespace erikslund::http::fuzz {
namespace {

// zlib selects the gzip format when 16 is added to the window size.
constexpr int kGzipWindowBits = 15 + 16;

[[nodiscard]] bool contains_any(std::string_view text, std::string_view characters) {
    return text.find_first_of(characters) != std::string_view::npos;
}

void check_escaping(std::string_view input) {
    const std::string html = html_escape(input);
    require(!contains_any(html, "<>\"'"), "escaped HTML cannot open a tag or leave an attribute");

    const std::string json = json_escape(input);
    require(std::ranges::none_of(
                json, [](char character) { return static_cast<unsigned char>(character) < 0x20; }),
            "escaped JSON has no raw control byte");
    size_t backslashes = 0;
    for (const char character : json) {
        require(character != '"' || backslashes % 2 == 1, "escaped JSON cannot end its string");
        backslashes = character == '\\' ? backslashes + 1 : 0;
    }
    require(backslashes % 2 == 0, "escaped JSON cannot escape the closing quote");

    const std::string label = prometheus_label_escape(input);
    require(!label.contains('\n') && !label.contains('\0'), "an escaped label stays on one line");

    std::string repaired(input);
    replace_invalid_utf8(repaired);
    std::string repaired_again = repaired;
    replace_invalid_utf8(repaired_again);
    require(repaired == repaired_again, "repaired UTF-8 needs no second repair");
}

void check_decoding(std::string_view input) {
    const std::optional<std::string> decoded = url_decode(input);
    if (!decoded.has_value())
        return;
    require(decoded->size() <= input.size(), "decoding never grows the text");
    require(!decoded->contains('\0'), "decoded text has no NUL");
}

void check_compression(std::string_view input) {
    std::string compressed;
    if (!internal::gzip_compress(input, compressed)) {
        require(compressed.empty(), "a refused compression leaves no output");
        return;
    }
    require(compressed.size() < input.size(), "compression is only used when it helps");

    std::string restored(input.size(), '\0');
    z_stream stream{};
    require(inflateInit2(&stream, kGzipWindowBits) == Z_OK, "the harness can start inflating");
    stream.next_in = reinterpret_cast<Bytef*>(compressed.data());
    stream.avail_in = static_cast<uInt>(compressed.size());
    stream.next_out = reinterpret_cast<Bytef*>(restored.data());
    stream.avail_out = static_cast<uInt>(restored.size());
    const int outcome = inflate(&stream, Z_FINISH);
    const size_t restored_bytes = stream.total_out;
    inflateEnd(&stream);
    require(outcome == Z_STREAM_END && restored_bytes == input.size() && restored == input,
            "compressed bytes inflate to the original");
}

void check_etag_list(std::string_view field) {
    const std::string etag = weak_etag(field);
    require(internal::if_none_match_matches(etag, etag), "an ETag matches itself");
    static_cast<void>(internal::if_none_match_matches(field, etag));
    static_cast<void>(internal::if_none_match_matches(field, "\"a\""));

    // Only a quote ends a tag, so nothing between two quotes may act on the list.
    constexpr std::string_view kOtherTag = "\"other\"";
    std::string tag = "\"";
    std::ranges::copy_if(field, std::back_inserter(tag),
                         [](char character) { return character != '"'; });
    tag += '"';
    require(internal::if_none_match_matches(tag, tag), "a quoted tag matches itself");
    require(internal::if_none_match_matches("\"first\", " + tag, tag),
            "a quoted tag is found later in a list");
    require(tag == kOtherTag || !internal::if_none_match_matches(tag, kOtherTag),
            "a quoted tag matches no other tag");
}

void check_address_rules(std::string_view input) {
    std::vector<std::string> entries;
    while (!input.empty()) {
        const size_t line_end = std::min(input.find('\n'), input.size());
        entries.emplace_back(input.substr(0, line_end));
        input.remove_prefix(std::min(line_end + 1, input.size()));
    }
    const std::expected<CidrAllowList, CidrError> list = CidrAllowList::parse(entries);
    if (!list.has_value()) {
        require(!cidr_error_message(list.error()).empty(), "a refused rule says why");
        return;
    }
    require(list->rules().size() == entries.size(), "every entry becomes one rule");
    for (const CidrAllowList::Rule& rule : list->rules()) {
        PeerAddress peer;
        peer.bytes = rule.network;
        peer.is_v4 = rule.is_v4;
        require(rule.prefix_bits <= kIpv6AddressBits, "a prefix fits its address");
        require(list->allows(peer), "a rule admits its own network address");
        require(!peer.to_string().empty(), "every address can be written");
    }
}

} // namespace
} // namespace erikslund::http::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace erikslund::http::fuzz;

    const std::string_view input = FuzzInput(data, size).rest();
    check_escaping(input);
    check_decoding(input);
    check_compression(input);
    check_etag_list(input);
    check_address_rules(input);
    return 0;
}
