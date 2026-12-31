#pragma once
// Shared by the fuzz targets: a broken promise aborts, which libFuzzer records as a crash.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <string_view>

namespace erikslund::http::fuzz {

inline void require(bool held, const char* promise,
                    std::source_location where = std::source_location::current()) {
    if (held)
        return;
    std::fprintf(stderr, "%s:%u: broken promise: %s\n", where.file_name(), where.line(), promise);
    std::abort();
}

// Hands out leading control bytes; the rest stays in place, so ASan still guards its exact end.
class FuzzInput {
public:
    FuzzInput(const uint8_t* data, size_t size) noexcept
        : bytes_(reinterpret_cast<const char*>(data), size) {}

    [[nodiscard]] uint8_t take_control_byte() noexcept {
        if (bytes_.empty())
            return 0;
        const auto control = static_cast<uint8_t>(bytes_.front());
        bytes_.remove_prefix(1);
        return control;
    }

    [[nodiscard]] std::string_view rest() const noexcept { return bytes_; }

private:
    std::string_view bytes_;
};

} // namespace erikslund::http::fuzz
