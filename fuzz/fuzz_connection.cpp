// One connection, driven over a socket pair: it must end, and frame every response it sends.

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/epoll.h>
#include <sys/socket.h>

#include "erikslund/http/json.hpp"
#include "erikslund/http/metrics.hpp"
#include "erikslund/http/router.hpp"
#include "erikslund/http/server.hpp"
#include "erikslund/http/text.hpp"
#include "fuzz_support.hpp"
#include "internal/connection.hpp"
#include "internal/reactor.hpp"
#include "internal/server_metrics.hpp"
#include "internal/server_state.hpp"

namespace erikslund::http::fuzz {
namespace {

using internal::EpollInterest;

constexpr uint8_t kTightServerFlag = 0x01;
constexpr uint8_t kUnixPeerFlag = 0x02;
constexpr uint8_t kEndByDeadlineFlag = 0x04;

constexpr unsigned kOnlyReactor = 0;
constexpr unsigned kOneConnection = 1;
constexpr size_t kPageBytes = 6'000;
constexpr size_t kPeerReadBytes = 16'384;

// The default allows 100 requests per connection; each needs only a few steps.
constexpr unsigned kMaxStepsToSettle = 2'000;

constexpr size_t kTightBufferedRequestBytes = 6'144;
constexpr unsigned kTightRequestsPerConnection = 3;

struct JsonItem {
    std::string name;
    int64_t count = 0;
    std::vector<double> samples;
};

class ThreeChunkStream final : public StreamSource {
public:
    [[nodiscard]] std::string_view content_type() const noexcept override {
        return "text/event-stream";
    }
    [[nodiscard]] Pull pull(std::string& out) override {
        out += "data: chunk\n\n";
        return ++pulls_ < kChunks ? Pull::Wrote : Pull::Finished;
    }
    void on_attached(std::shared_ptr<StreamNotifier>) override {}
    void on_detached() noexcept override {}

private:
    static constexpr unsigned kChunks = 3;
    unsigned pulls_ = 0;
};

constexpr std::string_view kHeadToken = "HEAD ";

// Filled by a middleware: only the request's method says whether its response carries a body.
std::vector<Method> dispatched_methods;

[[nodiscard]] Router fuzz_routes() {
    Router router;
    router.use([](const Request& request) -> std::optional<Response> {
        dispatched_methods.push_back(request.method());
        return std::nullopt;
    });
    router.get("/", [](const Request&) {
        return Response::html(std::string(kPageBytes, 'p')).etag_from_body();
    });
    router.post("/echo", [](const Request& request) {
        return Response::text(std::string(request.body()))
            .header("X-Echo", std::string(request.query_param("v").value_or("")));
    });
    router.post("/json", [](const Request& request) {
        const std::expected<JsonItem, JsonError> item = parse_json_body<JsonItem>(request);
        return item.has_value() ? json_response(*item) : json_error_response(item.error());
    });
    router.get("/to/{place}", [](const Request& request) {
        return Response::redirect(std::string(request.param("place")));
    });
    router.get("/files/*", [](const Request& request) {
        return Response::html(html_escape(request.path()));
    });
    router.get("/stream", [](const Request&) {
        return Response::stream(std::make_shared<ThreeChunkStream>());
    });
    return router;
}

[[nodiscard]] ServerOptions fuzz_options(bool tight) {
    ServerOptions options;
    options.log = [](LogLevel, std::string_view) {};
    if (tight) {
        options.limits.max_header_block_bytes = 256;
        options.limits.max_body_bytes = 8'192;
        options.max_buffered_request_bytes = kTightBufferedRequestBytes;
        options.max_requests_per_connection = kTightRequestsPerConnection;
    }
    return options;
}

// Built once per process: a reactor owns descriptors, and connections only borrow it.
struct FuzzServer {
    explicit FuzzServer(bool tight)
        : options(fuzz_options(tight)),
          state(kOneConnection, kOneConnection, options.log, {},
                options.max_buffered_request_bytes),
          reactor(kOnlyReactor, router, options, allow_list, &metrics, state) {}

    FuzzServer(const FuzzServer&) = delete("the reactor points at the members beside it");
    FuzzServer& operator=(const FuzzServer&) = delete("the reactor points at them");

    MetricsRegistry registry{std::string("fuzz")};
    internal::ServerMetrics metrics{registry};
    const Router router = fuzz_routes();
    const ServerOptions options;
    const CidrAllowList allow_list;
    const Listener listener;
    internal::ServerState state;
    internal::Reactor reactor;
};

[[nodiscard]] FuzzServer& server_for(bool tight) {
    static FuzzServer roomy(false);
    static FuzzServer constrained(true);
    return tight ? constrained : roomy;
}

[[nodiscard]] PeerAddress fuzz_peer(bool is_unix) {
    PeerAddress peer;
    peer.is_unix = is_unix;
    if (!is_unix) {
        constexpr std::array<uint8_t, kIpv6ByteCount> kDocumentationAddress{0x20, 0x01, 0x0d, 0xb8};
        peer.bytes = kDocumentationAddress;
    }
    return peer;
}

void drain(int peer_fd, std::string& received) {
    std::array<char, kPeerReadBytes> chunk{};
    while (true) {
        const ssize_t count = ::recv(peer_fd, chunk.data(), chunk.size(), MSG_DONTWAIT);
        if (count <= 0)
            return;
        received.append(chunk.data(), static_cast<size_t>(count));
    }
}

// Steps until the connection waits for more input, as an epoll loop with a reading peer would.
[[nodiscard]] EpollInterest settle(internal::Connection& connection, uint32_t events, int peer_fd,
                                   std::string& received) {
    EpollInterest interest = connection.step(events);
    for (unsigned step = 0; step < kMaxStepsToSettle; ++step) {
        drain(peer_fd, received);
        switch (interest) {
        case EpollInterest::Done:
        case EpollInterest::Read:
            return interest;
        case EpollInterest::Write:
        case EpollInterest::ReadWrite:
            interest = connection.step(EPOLLIN | EPOLLOUT);
            break;
        case EpollInterest::Quiescent:
            interest = connection.on_stream_notified();
            break;
        case EpollInterest::DeadlineOnly:
            interest = connection.on_deadline_expired();
            break;
        }
    }
    require(false, "a connection whose peer keeps reading settles");
    return EpollInterest::Done;
}

[[nodiscard]] std::optional<size_t> content_length_in(std::string_view header_block) {
    constexpr std::string_view kField = "\r\nContent-Length: ";
    const size_t at = header_block.find(kField);
    if (at == std::string_view::npos)
        return std::nullopt;
    const std::string_view digits = header_block.substr(at + kField.size());
    size_t length = 0;
    const auto converted = std::from_chars(digits.data(), digits.data() + digits.size(), length);
    require(converted.ec == std::errc{}, "Content-Length is a number");
    return length;
}

void check_header_block(std::string_view header_block) {
    size_t line_start = header_block.find("\r\n");
    require(header_block.substr(0, line_start).starts_with("HTTP/1.1 "), "a status line leads");
    while (line_start != std::string_view::npos) {
        line_start += 2;
        const size_t line_end = header_block.find("\r\n", line_start);
        const std::string_view line = header_block.substr(line_start, line_end - line_start);
        require(line.contains(": "), "every header line is a field");
        require(std::ranges::none_of(line,
                                     [](char character) {
                                         const auto byte = static_cast<unsigned char>(character);
                                         return byte < 0x20 || byte == 0x7F;
                                     }),
                "no header line carries a control byte");
        line_start = line_end;
    }
}

// Reads the output as a client would. A response with the wrong length, or one a request split in
// two, leaves bytes that are not the start of the next response.
void check_framing(std::string_view sent, std::string_view received) {
    constexpr std::string_view kBlockEnd = "\r\n\r\n";
    // Every HEAD brings its own token, so one more than was dispatched can be a refused HEAD.
    const auto head_tokens = std::ranges::distance(std::views::split(sent, kHeadToken)) - 1;
    const bool may_refuse_head =
        head_tokens > std::ranges::count(dispatched_methods, Method::Head);
    size_t response_count = 0;
    while (!received.empty()) {
        const size_t block_bytes = received.find(kBlockEnd);
        require(block_bytes != std::string_view::npos, "every response has a whole header block");
        const std::string_view header_block = received.substr(0, block_bytes);
        check_header_block(header_block);
        received.remove_prefix(block_bytes + kBlockEnd.size());
        if (header_block == "HTTP/1.1 100 Continue")
            continue;

        // Past the dispatched requests comes at most one parse error or timeout. It has a body,
        // unless it refuses a HEAD.
        const bool is_refusal = response_count >= dispatched_methods.size();
        const Method method = is_refusal ? Method::None : dispatched_methods[response_count];
        ++response_count;
        const bool bodiless = method == Method::Head || header_block.starts_with("HTTP/1.1 304") ||
                              header_block.starts_with("HTTP/1.1 204");
        if (bodiless)
            continue;
        const std::optional<size_t> length = content_length_in(header_block);
        if (!length.has_value()) {
            require(header_block.contains("\r\nConnection: close"), "an unsized response closes");
            received = {};
            continue;
        }
        if (is_refusal && may_refuse_head && received.empty())
            continue;
        require(*length <= received.size(), "the whole body arrived");
        received.remove_prefix(*length);
    }
    require(response_count >= dispatched_methods.size(), "every dispatched request is answered");
    require(response_count <= dispatched_methods.size() + 1, "nothing else is answered");
}

void drive_connection(FuzzServer& server, uint8_t mode, size_t piece_bytes,
                      std::string_view bytes) {
    std::array<int, 2> ends{};
    require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, ends.data()) == 0,
            "the harness can open a socket pair");
    internal::UniqueFd server_end(ends[0]);
    const internal::UniqueFd peer_end(ends[1]);

    const PeerAddress peer = fuzz_peer((mode & kUnixPeerFlag) != 0);
    std::expected<internal::ConnectionAdmission, internal::AdmissionRejection> admission =
        server.state.admit(peer);
    require(admission.has_value(), "the previous connection gave its slot back");

    dispatched_methods.clear();
    const std::string_view whole_input = bytes;
    std::string received;
    const int server_fd = server_end.get();
    {
        internal::Connection connection(
            std::move(server_end), peer, internal::Transport{internal::PlainTransport(server_fd)},
            server.reactor, server.router, server.options, server.listener, &server.metrics,
            std::move(*admission));

        EpollInterest interest = EpollInterest::Read;
        while (!bytes.empty() && interest != EpollInterest::Done) {
            const std::string_view piece = bytes.substr(0, piece_bytes);
            const ssize_t sent = ::send(peer_end.get(), piece.data(), piece.size(), MSG_NOSIGNAL);
            if (sent <= 0)
                break;
            bytes.remove_prefix(static_cast<size_t>(sent));
            interest = settle(connection, EPOLLIN, peer_end.get(), received);
        }

        if (interest != EpollInterest::Done && (mode & kEndByDeadlineFlag) != 0) {
            interest = connection.on_deadline_expired();
            if (interest != EpollInterest::Done)
                interest = settle(connection, EPOLLOUT, peer_end.get(), received);
        }
        if (interest != EpollInterest::Done) {
            static_cast<void>(::shutdown(peer_end.get(), SHUT_WR));
            interest = settle(connection, EPOLLIN | EPOLLRDHUP, peer_end.get(), received);
            require(interest == EpollInterest::Done, "a connection ends once its peer has");
        }
    }
    drain(peer_end.get(), received);
    check_framing(whole_input, received);
}

} // namespace
} // namespace erikslund::http::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace erikslund::http;

    fuzz::FuzzInput input(data, size);
    const uint8_t mode = input.take_control_byte();
    const size_t piece_bytes = (size_t{input.take_control_byte()} + 1) * 4;
    fuzz::drive_connection(fuzz::server_for((mode & fuzz::kTightServerFlag) != 0), mode,
                           piece_bytes, input.rest());
    return 0;
}
