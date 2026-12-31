#include "internal/logger.hpp"

#include <cstdio>

namespace erikslund::http::internal {

void Logger::write(LogLevel level, std::string_view message) const noexcept {
    try {
        if (sink_)
            sink_(level, message);
    } catch (...) {
        std::fputs("[error] erikslund-http log sink threw\n", stderr);
    }
}

void Logger::write_peer(LogLevel level, std::string_view message) noexcept {
    write_limited(peer_limiter_, level, message,
                  "further peer-triggered log messages are suppressed for 10s");
}

void Logger::write_handler_failure(std::string_view message) noexcept {
    write_limited(handler_limiter_, LogLevel::Error, message,
                  "further handler failures are suppressed for 10s");
}

void Logger::write_limited(Limiter& limiter, LogLevel level, std::string_view message,
                           std::string_view suppression_notice) noexcept {
    bool should_log = false;
    bool report_suppression = false;
    try {
        const auto moment = std::chrono::steady_clock::now();
        const std::scoped_lock guard(limiter.mutex);
        if (limiter.window_started == std::chrono::steady_clock::time_point{} ||
            moment - limiter.window_started >= kPeerLogWindow) {
            limiter.window_started = moment;
            limiter.messages = 0;
            limiter.suppression_reported = false;
        }

        if (limiter.messages < kPeerLogBurst) {
            ++limiter.messages;
            should_log = true;
        } else if (!limiter.suppression_reported) {
            limiter.suppression_reported = true;
            report_suppression = true;
        }
    } catch (...) {
        return;
    }

    if (should_log)
        write(level, message);
    else if (report_suppression)
        write(LogLevel::Warning, suppression_notice);
}

} // namespace erikslund::http::internal
