#include "internal/conditional_request.hpp"

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace erikslund::http::internal {
namespace {

[[nodiscard]] std::string_view trim_optional_whitespace(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}

// Where the first member of the list ends. A comma inside a tag's quotes belongs to the tag, which
// has no escapes: every quote opens or closes one.
[[nodiscard]] size_t end_of_first_member(std::string_view list) noexcept {
    bool is_quoted = false;
    for (size_t index = 0; index < list.size(); ++index) {
        if (list[index] == '"')
            is_quoted = !is_quoted;
        else if (list[index] == ',' && !is_quoted)
            return index;
    }
    return list.size();
}

[[nodiscard]] std::string_view without_weak_marker(std::string_view tag) noexcept {
    constexpr std::string_view kWeakMarker = "W/";
    if (tag.starts_with(kWeakMarker))
        tag.remove_prefix(kWeakMarker.size());
    return tag;
}

} // namespace

bool if_none_match_matches(std::string_view field, std::string_view etag) noexcept {
    constexpr std::string_view kAnyEntity = "*";
    const std::string_view wanted = without_weak_marker(trim_optional_whitespace(etag));

    while (!field.empty()) {
        const size_t end = end_of_first_member(field);
        const std::string_view candidate = trim_optional_whitespace(field.substr(0, end));
        if (candidate == kAnyEntity ||
            (!wanted.empty() && without_weak_marker(candidate) == wanted))
            return true;
        field.remove_prefix(std::min(end + 1, field.size()));
    }
    return false;
}

} // namespace erikslund::http::internal
