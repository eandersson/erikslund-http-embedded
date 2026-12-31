#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <limits>
#include <memory>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "erikslund/http/build_config.hpp"
#include "erikslund/http/request.hpp"
#include "erikslund/http/response.hpp"
#include "erikslund/http/status.hpp"
#include "internal/buffer.hpp"
#include "internal/response_encoder.hpp"

namespace erikslund::http::internal {

namespace {
constexpr size_t kCompressibleBodyBytes = 8'192;
} // namespace

#if ERIKSLUND_HTTP_ZLIB
namespace {

// Every byte value equally often and in no order, so gzip cannot make it smaller.
[[nodiscard]] std::string random_text() {
    std::mt19937 generator;
    std::uniform_int_distribution<int> byte(0, std::numeric_limits<unsigned char>::max());
    std::string text(kCompressibleBodyBytes, '\0');
    std::ranges::generate(text, [&] { return static_cast<char>(byte(generator)); });
    return text;
}
} // namespace
#endif

TEST_CASE("the_response_encoder_drops_an_invalid_server_header_even_without_startup_validation") {
    const std::string wire = "GET / HTTP/1.1\r\nHost: example.test\r\n\r\n";
    auto parsed = parse_request(wire, RequestLimits{});
    REQUIRE(parsed.has_value());

    Buffer head;
    std::string compressed_body;
    const Response response = Response::text("ok\n");
    const ResponseEncodingOptions options{
        .server_header = "erikslund-http\r\nX-Injected: yes",
    };

    static_cast<void>(encode_response(parsed->request, response, options, head, compressed_body));

    CHECK_FALSE(head.readable().contains("\r\nServer:"));
    CHECK_FALSE(head.readable().contains("\r\nX-Injected:"));
}

TEST_CASE("a condition is met only by a whole entity tag, whatever its quotes contain") {
    struct Condition {
        std::string_view etag;
        std::string_view fields;
        Status expected;
    };
    constexpr std::string_view kCommaTag = "\"build,1\"";
    constexpr std::string_view kPlainTag = "\"v1\"";
    constexpr std::array<Condition, 14> kConditions{{
        {kCommaTag, "If-None-Match: \"build,1\"\r\n", Status::NotModified},
        {kCommaTag, "If-None-Match: \"a\", W/\"build,1\" ,\r\n", Status::NotModified},
        {kCommaTag, "If-None-Match: \"build\", \"1\"\r\n", Status::Ok},
        {kPlainTag, "If-None-Match: \"x,*,y\"\r\n", Status::Ok},
        {kPlainTag, "If-None-Match: \"x,\"v1\",y\"\r\n", Status::Ok},
        // A backslash is an ordinary byte of an entity tag, so this one ends at its second quote.
        {kPlainTag, "If-None-Match: \"a\\\", \"v1\"\r\n", Status::NotModified},
        {kPlainTag, "If-None-Match: \"never closed, \"v1\"\r\n", Status::Ok},
        {kPlainTag, "If-None-Match: *\r\n", Status::NotModified},
        {kPlainTag, "If-None-Match: \"a\"\r\nif-none-match: \"v1\"\r\n", Status::NotModified},
        {kPlainTag, "If-None-Match: \"v1\"\r\nIf-None-Match: \"a\"\r\n", Status::NotModified},
        {kPlainTag, "If-None-Match: \"a\"\r\nIf-None-Match: \"b\"\r\n", Status::Ok},
        {kPlainTag, "If-None-Match: ,\r\n", Status::Ok},
        {kPlainTag, "If-None-Match:\r\n", Status::Ok},
        {kPlainTag, "X-If-None-Match: \"v1\"\r\n", Status::Ok},
    }};
    for (const Condition& condition : kConditions) {
        CAPTURE(condition.etag);
        CAPTURE(condition.fields);
        const std::string wire = std::format("GET / HTTP/1.1\r\nHost: example.test\r\n{}\r\n",
                                             condition.fields);
        auto parsed = parse_request(wire, RequestLimits{});
        REQUIRE(parsed.has_value());

        Response response = Response::text("ok\n").header("ETag", std::string(condition.etag));
        apply_conditional_request(parsed->request, response);
        CHECK(response.status() == condition.expected);
    }
}

TEST_CASE("the wildcard condition is met by any existing resource, with or without an etag") {
    struct Condition {
        std::string_view method;
        Status status;
        std::string_view condition;
        Status expected;
    };
    constexpr std::array<Condition, 8> kConditions{{
        {"GET", Status::Ok, "*", Status::NotModified},
        {"HEAD", Status::Ok, "*", Status::NotModified},
        {"GET", Status::Ok, " \t* ", Status::NotModified},
        {"GET", Status::NotFound, "*", Status::NotFound},
        {"POST", Status::Ok, "*", Status::Ok},
        // Nothing but the wildcard names a response that has no ETag.
        {"GET", Status::Ok, "\"\"", Status::Ok},
        {"GET", Status::Ok, "W/", Status::Ok},
        {"GET", Status::Ok, "\"*\", ,", Status::Ok},
    }};
    for (const Condition& condition : kConditions) {
        CAPTURE(condition.method);
        CAPTURE(condition.condition);
        const std::string wire =
            std::format("{} / HTTP/1.1\r\nHost: example.test\r\nAccept-Encoding: gzip\r\n"
                        "If-None-Match: {}\r\n\r\n",
                        condition.method, condition.condition);
        auto parsed = parse_request(wire, RequestLimits{});
        REQUIRE(parsed.has_value());

        Response response =
            Response::text(std::string(kCompressibleBodyBytes, 'a'), condition.status);
        apply_conditional_request(parsed->request, response);
        CHECK(response.status() == condition.expected);
        CHECK_FALSE_MESSAGE(response.find_header("ETag").has_value(),
                            "a 304 cannot name an ETag that the full response does not have");
    }
}

TEST_CASE("a 304 repeats every field of the full response that does not describe its body") {
    const auto encoded_fields = [](std::string_view condition) {
        const std::string wire =
            std::format("GET / HTTP/1.1\r\nHost: example.test\r\n{}\r\n", condition);
        auto parsed = parse_request(wire, RequestLimits{});
        REQUIRE(parsed.has_value());

        // The server has a default of its own for four of these.
        Response response = Response::html("page\n")
                                .header("Referrer-Policy", "same-origin")
                                .header("strict-transport-security", "max-age=1; includeSubDomains")
                                .header("X-Content-Type-Options", "handler")
                                .header("Server", "handler")
                                .header("Access-Control-Allow-Origin", "https://app.example")
                                .header("cache-control", "no-cache")
                                .header("Content-Location", "/page.en")
                                .header("Date", "Tue, 29 Dec 2026 00:00:00 GMT")
                                .header("ETag", "\"v1\"")
                                .header("Expires", "0")
                                .header("Set-Cookie", "session=2")
                                .header("vary", "Origin")
                                .header("content-language", "en")
                                .header("Content-Security-Policy", "script-src 'nonce-2'")
                                .header("Last-Modified", "Mon, 28 Dec 2026 00:00:00 GMT");
        apply_conditional_request(parsed->request, response);

        const ResponseEncodingOptions options{
            .server_header = "default",
            .keep_alive = true,
            .secure = true,
            .strict_transport_security = true,
        };
        Buffer head;
        std::string compressed_body;
        static_cast<void>(
            encode_response(parsed->request, response, options, head, compressed_body));
        std::vector<std::string> lines;
        for (const auto line : std::views::split(head.readable(), std::string_view("\r\n")))
            lines.emplace_back(line.begin(), line.end());
        return lines;
    };

    std::vector<std::string> full = encoded_fields("");
    std::vector<std::string> revalidated = encoded_fields("If-None-Match: \"v1\"\r\n");
    REQUIRE(full.front() == "HTTP/1.1 200 OK");
    REQUIRE(revalidated.front() == "HTTP/1.1 304 Not Modified");
    full.erase(full.begin());
    revalidated.erase(revalidated.begin());

    constexpr std::array<std::string_view, 5> kBodyFields{
        "Content-Type:", "content-language:", "Content-Security-Policy:", "Last-Modified:",
        "Content-Length:"};
    const auto removed = std::erase_if(full, [&](const std::string& line) {
        return std::ranges::any_of(
            kBodyFields, [&](std::string_view field) { return line.starts_with(field); });
    });
    CHECK(removed == kBodyFields.size());
    CHECK(revalidated == full);
}

TEST_CASE("a stream is revalidated only by an etag of its own") {
    class IdleStream final : public StreamSource {
    public:
        [[nodiscard]] std::string_view content_type() const noexcept override {
            return "text/plain";
        }
        [[nodiscard]] Pull pull(std::string&) override { return Pull::Idle; }
        void on_attached(std::shared_ptr<StreamNotifier>) override {}
        void on_detached() noexcept override {}
    };
    struct Condition {
        std::string_view etag;
        std::string_view condition;
        Status expected;
    };
    constexpr std::array<Condition, 4> kConditions{{
        {"\"v1\"", "\"v1\"", Status::NotModified},
        {"\"v1\"", "*", Status::NotModified},
        {"\"v1\"", "\"v2\"", Status::Ok},
        {"", "*", Status::Ok},
    }};
    for (const Condition& condition : kConditions) {
        CAPTURE(condition.etag);
        CAPTURE(condition.condition);
        const std::string wire =
            std::format("GET / HTTP/1.1\r\nHost: example.test\r\nIf-None-Match: {}\r\n\r\n",
                        condition.condition);
        auto parsed = parse_request(wire, RequestLimits{});
        REQUIRE(parsed.has_value());

        auto source = std::make_shared<IdleStream>();
        const std::weak_ptr<IdleStream> watched = source;
        Response response = Response::stream(std::move(source));
        if (!condition.etag.empty())
            response.header("ETag", std::string(condition.etag));
        apply_conditional_request(parsed->request, response);

        const bool is_streamed = condition.expected == Status::Ok;
        CHECK(response.status() == condition.expected);
        CHECK(response.is_stream() == is_streamed);
        CHECK_MESSAGE(watched.expired() != is_streamed, "a 304 leaves nothing to stream");
    }
}

#if ERIKSLUND_HTTP_ZLIB
TEST_CASE("a compressed response never shares a strong etag with the uncompressed one") {
    std::string etag = "\"v1\"";
    SUBCASE("as a handler writes it") {}
    SUBCASE("with whitespace around it, which readers of the field ignore") {
        etag = " \t\"v1\" ";
    }
    const auto encoded_head = [&etag](std::string_view request_fields,
                                      std::string body = std::string(kCompressibleBodyBytes,
                                                                     'a')) {
        const std::string wire =
            std::format("GET / HTTP/1.1\r\nHost: example.test\r\n{}\r\n", request_fields);
        auto parsed = parse_request(wire, RequestLimits{});
        REQUIRE(parsed.has_value());

        Buffer head;
        std::string compressed_body;
        Response response = Response::text(std::move(body)).header("ETag", etag);
        apply_conditional_request(parsed->request, response);
        static_cast<void>(encode_response(parsed->request, response, ResponseEncodingOptions{},
                                          head, compressed_body));
        return std::string(head.readable());
    };

    const std::string plain = encoded_head("");
    CHECK(plain.contains(std::format("\r\nETag: {}\r\n", etag)));
    CHECK_FALSE(plain.contains("Content-Encoding"));

    const std::string compressed = encoded_head("Accept-Encoding: gzip\r\n");
    CHECK(compressed.contains("\r\nContent-Encoding: gzip\r\n"));
    CHECK(compressed.contains("\r\nETag: W/\"v1\"\r\n"));

    // The 304 below is made before anyone knows whether the body would have shrunk.
    const std::string incompressible = encoded_head("Accept-Encoding: gzip\r\n", random_text());
    CHECK_FALSE(incompressible.contains("Content-Encoding"));
    CHECK(incompressible.contains("\r\nETag: W/\"v1\"\r\n"));

    const std::string revalidated =
        encoded_head("Accept-Encoding: gzip\r\nIf-None-Match: W/\"v1\"\r\n");
    CHECK(revalidated.starts_with("HTTP/1.1 304 "));
    CHECK(revalidated.contains("\r\nETag: W/\"v1\"\r\n"));
}
#endif

} // namespace erikslund::http::internal
