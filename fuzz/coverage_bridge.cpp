// Feeds GCC's coverage to libFuzzer, whose own trace-pc handler only prints a refusal.
// GCC has no inline counters, so each edge increments a slot in a table libFuzzer already reads.

#include <array>
#include <cstddef>
#include <cstdint>

namespace {

// libFuzzer scans every counter after each input, so the table stays small enough to scan quickly.
constexpr unsigned kCounterIndexBits = 17;
constexpr size_t kCounterCount = size_t{1} << kCounterIndexBits;
constexpr unsigned kHashBits = 64;
constexpr uint64_t kGoldenRatioMultiplier = 0x9E37'79B9'7F4A'7C15ULL;

// Matches the layout libFuzzer expects of a PC table entry.
struct PcTableEntry {
    uintptr_t pc = 0;
    uintptr_t flags = 0;
};

constinit std::array<uint8_t, kCounterCount> edge_counters{};
constinit std::array<PcTableEntry, kCounterCount> edge_pcs{};

} // namespace

extern "C" {

extern const char __executable_start;

void __sanitizer_cov_8bit_counters_init(uint8_t* start, uint8_t* stop);
void __sanitizer_cov_pcs_init(const uintptr_t* start, const uintptr_t* stop);

[[gnu::no_sanitize("address", "undefined"), gnu::no_sanitize_coverage]]
void __wrap___sanitizer_cov_trace_pc() {
    const auto pc = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    // Hash the offset, not the address: ASLR differs between the processes that share a corpus.
    const uint64_t offset = pc - reinterpret_cast<uintptr_t>(&__executable_start);
    const size_t index = (offset * kGoldenRatioMultiplier) >> (kHashBits - kCounterIndexBits);
    ++edge_counters.data()[index];
    edge_pcs.data()[index].pc = pc;
}

// GCC also reports floating-point comparisons, which libFuzzer has no handler for.
[[gnu::no_sanitize_coverage]] void __sanitizer_cov_trace_cmpf(float, float) {}
[[gnu::no_sanitize_coverage]] void __sanitizer_cov_trace_cmpd(double, double) {}

[[gnu::constructor, gnu::no_sanitize_coverage]] void register_edge_tables() {
    __sanitizer_cov_8bit_counters_init(edge_counters.data(), edge_counters.data() + kCounterCount);
    const auto* const entries = reinterpret_cast<const uintptr_t*>(edge_pcs.data());
    __sanitizer_cov_pcs_init(entries, entries + kCounterCount * 2);
}

} // extern "C"
