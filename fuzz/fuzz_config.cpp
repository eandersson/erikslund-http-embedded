// A configuration file loads or is refused; one that loads must also convert to options.

#include <cstdio>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

#include <unistd.h>

#include "erikslund/http/config.hpp"
#include "fuzz_support.hpp"

namespace erikslund::http::fuzz {
namespace {

constexpr uint8_t kJsonFlag = 0x01;

// The loader picks its reader by extension, so each format needs its own file, kept in memory.
[[nodiscard]] std::filesystem::path scratch_file(std::string_view extension) {
    return std::format("/dev/shm/fuzz-config-{}.{}", ::getpid(), extension);
}

void write_file(const std::filesystem::path& path, std::string_view text) {
    std::FILE* const file = std::fopen(path.c_str(), "wb");
    require(file != nullptr, "the harness can open its scratch file");
    const size_t written = std::fwrite(text.data(), 1, text.size(), file);
    require(std::fclose(file) == 0 && written == text.size(), "the harness can write its file");
}

void load(const std::filesystem::path& path, std::string_view format, std::string_view text) {
    write_file(path, text);
    const std::expected<ServerConfig, ConfigError> config = load_config(path);
    if (!config.has_value()) {
        require(!config_error_message(config.error()).empty(), "a refused file says why");
        return;
    }
    try {
        static_cast<void>(to_options(*config));
    } catch (const std::exception&) {
        require(false, "a loaded configuration converts to options");
    }
    require(dump_config(*config, format).has_value(), "a loaded configuration can be written");
}

} // namespace
} // namespace erikslund::http::fuzz

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace erikslund::http::fuzz;

    static const std::filesystem::path json_file = scratch_file("json");
    static const std::filesystem::path yaml_file = scratch_file("yml");

    FuzzInput input(data, size);
    if ((input.take_control_byte() & kJsonFlag) != 0)
        load(json_file, "json", input.rest());
    else
        load(yaml_file, "yaml", input.rest());
    return 0;
}
