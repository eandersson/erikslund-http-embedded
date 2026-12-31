#include <doctest/doctest.h>

#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include "erikslund/http/build_config.hpp"
#include "erikslund/http/metrics.hpp"
#include "erikslund/http/request.hpp"
#include "erikslund/http/response.hpp"
#include "erikslund/http/router.hpp"
#include "erikslund/http/server.hpp"
#include "internal/socket.hpp"
#include "internal/unique_fd.hpp"
#include "support/kernel_sockets.hpp"
#include "support/test_client.hpp"

namespace erikslund::http {
namespace {

using test::HttpResponse;
using test::loopback_options;
using test::simple_request;
using test::TestClient;
using test::TestServer;
using test::wait_until;

constexpr std::string_view kQueuedRoute = "/queued";
constexpr std::string_view kStallingRoute = "/stalling";
constexpr std::string_view kPingRoute = "/ping";
constexpr std::string_view kPingBody = "pong\n";
constexpr std::string_view kOctetStreamContentType = "application/octet-stream";
constexpr std::string_view kCloseHeader = "Connection: close\r\n";

// Fits the server's send buffer, so its write completes, but not a tiny receive window.
constexpr size_t kQueuedBodyBytes = 24'576;

// Larger than any socket buffer, so its write never completes for a peer that takes nothing.
constexpr size_t kStallingBodyBytes = 16'777'216;
constexpr char kBodyByte = 'q';

constexpr int kTinyReceiveBufferBytes = 2'048;
constexpr size_t kNeverReadingPeers = 4;

// Far past the body limit and past what both ends' socket buffers hold.
constexpr size_t kRefusedUploadBytes = 5'242'880;
constexpr size_t kUploadLimitBytes = 65'536;
constexpr int kOkStatus = 200;
constexpr int kContentTooLargeStatus = 413;
constexpr int kHeaderFieldsTooLargeStatus = 431;
constexpr std::string_view kSinkRoute = "/sink";

// Covers the headers in front of a body, and less than a refused header block leaves behind.
constexpr size_t kReadBufferSlackBytes = 8'192;

constexpr unsigned kOneRequestPerConnection = 1;

constexpr std::chrono::milliseconds kBriefWriteTimeout{400};
constexpr std::chrono::milliseconds kPatientWriteTimeout{3'000};
constexpr std::chrono::milliseconds kUnreachedTimeout{60'000};
constexpr std::chrono::milliseconds kSettleBound{10'000};
constexpr std::chrono::milliseconds kReadBound{10'000};

// Several epoll waits, so a close that lingers is checked more than once while the reader rests.
constexpr std::chrono::milliseconds kReaderPause{1'200};

constexpr std::chrono::milliseconds kShorterBudget{1'500};
constexpr std::chrono::milliseconds kLongerBudget{45'000};

constexpr double kFewerThanOneConnection = 0.5;
constexpr std::string_view kMetricsPrefix = "close";
constexpr std::string_view kActiveMetricName = "connections_active";
constexpr std::string_view kRequestsMetricName = "requests";
constexpr std::string_view kBytesSentMetricName = "bytes_sent";
constexpr std::string_view kMetricsHelpText = "unused because the server registers this metric";

enum class Ending : uint8_t { ClosingResponse, LastAllowedResponse, WriteTimeout, StopGivesUp };

[[nodiscard]] const std::string& queued_body() {
    static const std::string body(kQueuedBodyBytes, kBodyByte);
    return body;
}

[[nodiscard]] const std::string& stalling_body() {
    static const std::string body(kStallingBodyBytes, kBodyByte);
    return body;
}

[[nodiscard]] Router close_router() {
    Router router;
    router.get(kQueuedRoute, [](const Request&) {
        return Response::borrowed(queued_body(), kOctetStreamContentType);
    });
    router.get(kStallingRoute, [](const Request&) {
        return Response::borrowed(stalling_body(), kOctetStreamContentType);
    });
    router.get(kPingRoute, [](const Request&) { return Response::text(std::string(kPingBody)); });
    router.post(kSinkRoute, [](const Request&) { return Response::text(std::string(kPingBody)); });
    return router;
}

#if ERIKSLUND_HTTP_TLS
void use_test_certificate(Listener& listener) {
    listener.tls.enabled = true;
    listener.tls.certificate_chain_file = ERIKSLUND_HTTP_TEST_CERTIFICATE_FILE;
    listener.tls.private_key_file = ERIKSLUND_HTTP_TEST_PRIVATE_KEY_FILE;
}
#endif

[[nodiscard]] bool connect_peer(TestClient& peer, uint16_t port, bool over_tls) {
#if ERIKSLUND_HTTP_TLS
    if (over_tls)
        return peer.connect_tls(port);
#else
    static_cast<void>(over_tls);
#endif
    return peer.connect(port);
}

[[nodiscard]] std::string request_for(Ending ending) {
    switch (ending) {
    case Ending::ClosingResponse:
        return simple_request("GET", kQueuedRoute, kCloseHeader);
    case Ending::LastAllowedResponse:
        return simple_request("GET", kQueuedRoute);
    case Ending::WriteTimeout:
    case Ending::StopGivesUp:
        return simple_request("GET", kStallingRoute);
    }
    return {};
}

} // namespace

TEST_CASE("a connection that ends with bytes queued for a peer that never reads leaves no orphan "
          "holding them") {
    Ending ending = Ending::ClosingResponse;
    bool over_tls = false;
    SUBCASE("after a response that asked to close the connection") {}
    SUBCASE("after the last response the connection was allowed") {
        ending = Ending::LastAllowedResponse;
    }
    SUBCASE("when the write timeout abandons a response") { ending = Ending::WriteTimeout; }
    SUBCASE("when stop gives up draining a response") { ending = Ending::StopGivesUp; }
#if ERIKSLUND_HTTP_TLS
    SUBCASE("after a response that asked to close the connection, over TLS") { over_tls = true; }
    SUBCASE("when the write timeout abandons a response, over TLS") {
        ending = Ending::WriteTimeout;
        over_tls = true;
    }
#endif

    ServerOptions options = loopback_options();
    options.write_timeout = kBriefWriteTimeout;
    if (ending == Ending::LastAllowedResponse)
        options.max_requests_per_connection = kOneRequestPerConnection;
#if ERIKSLUND_HTTP_TLS
    if (over_tls)
        use_test_certificate(options.listeners.front());
#endif

    MetricsRegistry registry{std::string(kMetricsPrefix)};
    TestServer fixture(close_router(), std::move(options));
    fixture.server().install_metrics(registry);
    fixture.start();
    const uint16_t port = fixture.port();

    std::vector<TestClient> peers(kNeverReadingPeers);
    for (TestClient& peer : peers) {
        peer.limit_receive_buffer(kTinyReceiveBufferBytes);
        REQUIRE(connect_peer(peer, port, over_tls));
        REQUIRE(peer.send_raw(request_for(ending)));
    }

    const Counter& answered = registry.counter(
        kRequestsMetricName, std::string(kMetricsHelpText), {{"status", "2xx"}});
    const Counter& sent = registry.counter(kBytesSentMetricName, std::string(kMetricsHelpText));
    if (ending == Ending::ClosingResponse || ending == Ending::LastAllowedResponse)
        REQUIRE_MESSAGE(wait_until([&answered] { return answered.value() >= kNeverReadingPeers; },
                                   kSettleBound),
                        "the responses never finished writing, so the close after them never ran");
    else
        REQUIRE_MESSAGE(
            wait_until([&sent] { return sent.value() >= kNeverReadingPeers * kQueuedBodyBytes; },
                       kSettleBound),
            "the responses never started, so there is nothing for a close to abandon");

    if (ending == Ending::StopGivesUp) {
        fixture.server().stop();
        fixture.server().wait();
    }

    const Gauge& active = registry.gauge(kActiveMetricName, std::string(kMetricsHelpText));
    REQUIRE_MESSAGE(
        wait_until([&active] { return active.value() < kFewerThanOneConnection; }, kSettleBound),
        "the server never let go of its connections, so nothing has been left to the kernel yet");

    const size_t orphans = test::orphans_with_queued_bytes(port);
    CHECK_MESSAGE(orphans == 0,
                  std::format("{} of {} closed connections still hold unacknowledged bytes in the "
                              "kernel, outside every limit the server enforces",
                              orphans, kNeverReadingPeers));
}

TEST_CASE("a reader that pauses before taking a response that closes its connection still gets "
          "all of it") {
    bool over_tls = false;
    SUBCASE("over plaintext") {}
#if ERIKSLUND_HTTP_TLS
    SUBCASE("over TLS") { over_tls = true; }
#endif

    ServerOptions options = loopback_options();
    options.write_timeout = kPatientWriteTimeout;
#if ERIKSLUND_HTTP_TLS
    if (over_tls)
        use_test_certificate(options.listeners.front());
#endif

    MetricsRegistry registry{std::string(kMetricsPrefix)};
    TestServer fixture(close_router(), std::move(options));
    fixture.server().install_metrics(registry);
    fixture.start();

    TestClient reader;
    reader.limit_receive_buffer(kTinyReceiveBufferBytes);
    REQUIRE(connect_peer(reader, fixture.port(), over_tls));
    REQUIRE(reader.send_raw(simple_request("GET", kQueuedRoute, kCloseHeader)));

    const Counter& answered = registry.counter(
        kRequestsMetricName, std::string(kMetricsHelpText), {{"status", "2xx"}});
    REQUIRE_MESSAGE(wait_until([&answered] { return answered.value() >= 1; }, kSettleBound),
                    "the response never finished writing, so the close after it never began");
    std::this_thread::sleep_for(kReaderPause);

    const std::optional<HttpResponse> response = reader.read_response(kReadBound);
    REQUIRE_MESSAGE(response.has_value(), "the reader got no response at all");
    CHECK_MESSAGE(response->complete,
                  std::format("a reader that rested {} ms, inside a {} ms write budget, received "
                              "{} of {} body bytes",
                              kReaderPause.count(), kPatientWriteTimeout.count(),
                              response->body.size(), kQueuedBodyBytes));
    CHECK(reader.wait_for_close(kReadBound));
}

TEST_CASE("a client that sends its whole refused upload before reading still gets the refusal") {
    bool over_tls = false;
    SUBCASE("over plaintext") {}
#if ERIKSLUND_HTTP_TLS
    SUBCASE("over TLS") { over_tls = true; }
#endif

    ServerOptions options = loopback_options();
    options.limits.max_body_bytes = kUploadLimitBytes;
#if ERIKSLUND_HTTP_TLS
    if (over_tls)
        use_test_certificate(options.listeners.front());
#endif
    TestServer fixture(close_router(), std::move(options));
    fixture.start();

    TestClient uploader;
    REQUIRE(connect_peer(uploader, fixture.port(), over_tls));
    const std::string upload(kRefusedUploadBytes, kBodyByte);
    REQUIRE_MESSAGE(uploader.send_raw(simple_request("POST", kPingRoute, {}, upload)),
                    "the server reset the connection in the middle of the upload");

    const std::optional<HttpResponse> refusal = uploader.read_response(kReadBound);
    REQUIRE_MESSAGE(refusal.has_value(), "the refusal was lost to a connection reset");
    CHECK(refusal->status_code == kContentTooLargeStatus);
    CHECK(uploader.wait_for_close(kReadBound));
}

TEST_CASE("a refused client that stays connected gives its buffer budget to other requests") {
    ServerOptions options = loopback_options();
    options.limits.max_body_bytes = kUploadLimitBytes;
    // Room for one body and little more, so the budget of a refused header block is missed.
    options.max_buffered_request_bytes = kUploadLimitBytes + kReadBufferSlackBytes;
    TestServer fixture(close_router(), std::move(options));
    fixture.start();

    TestClient refused;
    REQUIRE(refused.connect(fixture.port()));
    const std::string padding(kDefaultMaxHeaderBlockBytes, kBodyByte);
    const std::optional<HttpResponse> refusal = refused.request(
        simple_request("GET", kPingRoute, std::format("X-Padding: {}\r\n", padding)));
    REQUIRE(refusal.has_value());
    REQUIRE(refusal->status_code == kHeaderFieldsTooLargeStatus);

    TestClient other;
    REQUIRE(other.connect(fixture.port()));
    const std::optional<HttpResponse> served = other.request(simple_request(
        "POST", kSinkRoute, {}, std::string(kUploadLimitBytes, kBodyByte)));
    REQUIRE(served.has_value());
    CHECK(served->status_code == kOkStatus);
}

TEST_CASE("a refused client that never stops sending is cut off") {
    ServerOptions options = loopback_options();
    options.limits.max_body_bytes = kUploadLimitBytes;
    options.write_timeout = kBriefWriteTimeout;
    TestServer fixture(close_router(), std::move(options));
    fixture.start();

    TestClient uploader;
    REQUIRE(uploader.connect(fixture.port()));
    REQUIRE(uploader.send_raw(simple_request(
        "POST", kPingRoute, std::format("Content-Length: {}\r\n", kRefusedUploadBytes))));

    const std::string more(kUploadLimitBytes, kBodyByte);
    CHECK_MESSAGE(wait_until([&] { return !uploader.send_raw(more, kSettleBound); }, kSettleBound),
                  "the server kept reading a refused upload without end");
}

TEST_CASE("a reader that shuts its sending side and then pauses still gets all of its response") {
    std::string request = simple_request("GET", kQueuedRoute, kCloseHeader);
    bool over_tls = false;
    SUBCASE("after asking to close the connection") {}
    SUBCASE("on a keep-alive connection") { request = simple_request("GET", kQueuedRoute); }
#if ERIKSLUND_HTTP_TLS
    SUBCASE("after asking to close the connection, over TLS without a close_notify") {
        over_tls = true;
    }
    SUBCASE("on a keep-alive connection, over TLS without a close_notify") {
        request = simple_request("GET", kQueuedRoute);
        over_tls = true;
    }
#endif

    ServerOptions options = loopback_options();
    options.write_timeout = kPatientWriteTimeout;
#if ERIKSLUND_HTTP_TLS
    if (over_tls)
        use_test_certificate(options.listeners.front());
#endif

    MetricsRegistry registry{std::string(kMetricsPrefix)};
    TestServer fixture(close_router(), std::move(options));
    fixture.server().install_metrics(registry);
    fixture.start();

    TestClient reader;
    reader.limit_receive_buffer(kTinyReceiveBufferBytes);
    REQUIRE(connect_peer(reader, fixture.port(), over_tls));
    REQUIRE(reader.send_raw(request));
    // A bare shutdown sends FIN without a close_notify, so a TLS session sees an unexpected end.
    REQUIRE(reader.half_close());

    const Counter& answered = registry.counter(
        kRequestsMetricName, std::string(kMetricsHelpText), {{"status", "2xx"}});
    REQUIRE_MESSAGE(wait_until([&answered] { return answered.value() >= 1; }, kSettleBound),
                    "the response never finished writing, so the close after it never began");
    std::this_thread::sleep_for(kReaderPause);

    const std::optional<HttpResponse> response = reader.read_response(kReadBound);
    REQUIRE_MESSAGE(response.has_value(), "a reader that only stopped sending got no response");
    CHECK_MESSAGE(response->complete,
                  std::format("a reader that stopped sending and rested {} ms received {} of {} "
                              "body bytes",
                              kReaderPause.count(), response->body.size(), kQueuedBodyBytes));
    CHECK(reader.wait_for_close(kReadBound));
}

[[nodiscard]] std::optional<int> receive_buffer_of(int socket) {
    int bytes = 0;
    socklen_t length = sizeof(bytes);
    if (::getsockopt(socket, SOL_SOCKET, SO_RCVBUF, &bytes, &length) != 0)
        return std::nullopt;
    return bytes;
}

TEST_CASE("an accepted connection lets the kernel hold only a bounded amount of unread input") {
    TestServer fixture(close_router());
    fixture.start();

    TestClient client;
    REQUIRE(client.connect(fixture.port()));
    REQUIRE(client.request(simple_request("GET", kPingRoute)).has_value());

    const std::optional<int> server_end = test::server_end_of(fixture.port(), client.local_port());
    REQUIRE_MESSAGE(server_end.has_value(), "the server's end of the connection was not found");
    // The kernel caps the size at net.core.rmem_max, so a second socket shows what it grants here.
    const internal::UniqueFd reference(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    REQUIRE(static_cast<bool>(reference));
    const int requested = internal::kReceiveBufferBytes;
    REQUIRE(::setsockopt(reference.get(), SOL_SOCKET, SO_RCVBUF, &requested,
                         sizeof(requested)) == 0);
    const std::optional<int> granted = receive_buffer_of(reference.get());
    REQUIRE(granted.has_value());
    CHECK_MESSAGE(receive_buffer_of(*server_end) == granted,
                  "any other size is one the kernel picked and may still grow");
}

TEST_CASE("an accepted connection lets the kernel give up on unacknowledged bytes only after the "
          "longest write budget") {
    std::chrono::milliseconds write_timeout = kShorterBudget;
    std::chrono::milliseconds stream_idle_timeout = kLongerBudget;
    unsigned expected = static_cast<unsigned>(kLongerBudget.count());
    SUBCASE("when the stream idle timeout is the longer budget") {}
    SUBCASE("when the write timeout is the longer budget") {
        std::swap(write_timeout, stream_idle_timeout);
    }
    SUBCASE("when the budget is longer than the kernel accepts") {
        write_timeout = kMaxTimeout;
        expected = static_cast<unsigned>(INT_MAX);
    }

    ServerOptions options = loopback_options();
    options.write_timeout = write_timeout;
    options.stream_idle_timeout = stream_idle_timeout;
    options.keep_alive_idle = kUnreachedTimeout;
    TestServer fixture(close_router(), std::move(options));
    fixture.start();

    TestClient client;
    REQUIRE(client.connect(fixture.port()));
    const std::optional<HttpResponse> served = client.request(simple_request("GET", kPingRoute));
    REQUIRE_MESSAGE(served.has_value(), "the connection was never served, so it may not be open");

    const std::optional<int> server_end = test::server_end_of(fixture.port(), client.local_port());
    REQUIRE_MESSAGE(server_end.has_value(), "the server's end of the connection was not found");
    unsigned user_timeout = 0;
    socklen_t length = sizeof(user_timeout);
    REQUIRE(::getsockopt(*server_end, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout, &length) == 0);
    CHECK_MESSAGE(user_timeout == expected,
                  std::format("the kernel would drop unacknowledged bytes after {} ms, not after "
                              "the {} ms the longest write budget allows",
                              user_timeout, expected));
}

} // namespace erikslund::http
