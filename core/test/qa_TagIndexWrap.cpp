#include <boost/ut.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

/**
 * @brief Where tags and samples arrive when the stream passes sample 2^32.
 *
 * The cases move a stream or a buffer's cursors past sample 2^32 and check where its tags and samples arrive. Each
 * marker tag carries the position the source gave it. The blocks count positions in 64 bits. The framework counts them
 * in `std::size_t`, which has 32 bits on a 32-bit target.
 *
 * The blocks are defined here: gnuradio4-core carries no standard block library, so a core test may not depend on one.
 */

namespace qa_tag_index_wrap {

using namespace gr;

inline constexpr std::uint64_t kWrap       = 1ULL << 32U;
inline constexpr std::uint64_t kAfterWrap  = 1ULL << 20U;
inline constexpr std::size_t   kBufferSize = 1UZ << 22U;
inline constexpr std::size_t   kChunk      = (1UZ << 20U) + 3UZ; // no multiple of it falls on 2^32

/// the source writes, and the sink checks, the sample values from kCheckFrom to kCheckTo
inline constexpr std::uint64_t kCheckFrom = kWrap - (1ULL << 21U);
inline constexpr std::uint64_t kCheckTo   = kWrap + (1ULL << 21U);

/// `value` as `std::size_t`; the caller has bounded it by a span size
template<typename TSize = std::size_t>
[[nodiscard]] constexpr TSize toSize(std::uint64_t value) noexcept {
    if constexpr (std::same_as<TSize, std::uint64_t>) {
        return value;
    } else {
        return static_cast<TSize>(value);
    }
}

[[nodiscard]] constexpr std::uint8_t sampleAt(std::uint64_t position) noexcept { return static_cast<std::uint8_t>(position % 251U); }

/// the position a marker tag carries, or nothing for any other tag
[[nodiscard]] std::optional<std::uint64_t> markerOf(const property_map& map) {
    const auto marker = map.find("marker");
    if (marker == map.end()) {
        return std::nullopt;
    }
    return marker->second.value_or<std::uint64_t>(std::uint64_t{0});
}

/// publishes `nSamples` samples, at most `kChunk` per call, and a tag at each of `tagsAt`; it writes the sample values
/// from `kCheckFrom` to `kCheckTo` only
struct WrapSource : Block<WrapSource> {
    PortOut<std::uint8_t> out;

    GR_MAKE_REFLECTABLE(WrapSource, out);

    std::uint64_t              nSamples = 0ULL;
    std::vector<std::uint64_t> tagsAt{};
    std::uint64_t              _emitted = 0ULL;

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        const std::uint64_t n = std::min<std::uint64_t>(std::min(outSpan.size(), kChunk), nSamples - _emitted);
        for (std::uint64_t position = std::max(_emitted, kCheckFrom); position < std::min(_emitted + n, kCheckTo); ++position) {
            outSpan[toSize(position - _emitted)] = sampleAt(position);
        }
        for (const std::uint64_t tagAt : tagsAt) {
            if (tagAt >= _emitted && tagAt - _emitted < n) {
                outSpan.publishTag(property_map{{"marker", tagAt}}, toSize(tagAt - _emitted));
            }
        }
        _emitted += n;
        outSpan.publish(toSize(n));
        return _emitted == nSamples ? work::Status::DONE : work::Status::OK;
    }
};

/// copies the sample values from `kCheckFrom` to `kCheckTo` of a chunk whose first sample sits at `first`
void copyCheckedValues(std::span<const std::uint8_t> input, std::span<std::uint8_t> output, std::uint64_t first) {
    for (std::uint64_t position = std::max(first, kCheckFrom); position < std::min(first + input.size(), kCheckTo); ++position) {
        output[toSize(position - first)] = input[toSize(position - first)];
    }
}

/// passes the stream on and copies the sample values from `kCheckFrom` to `kCheckTo`; the framework forwards the tags
struct WrapPass : Block<WrapPass> {
    PortIn<std::uint8_t>  in;
    PortOut<std::uint8_t> out;

    GR_MAKE_REFLECTABLE(WrapPass, in, out);

    std::uint64_t _passed = 0ULL;

    work::Status processBulk(std::span<const std::uint8_t> input, std::span<std::uint8_t> output) {
        copyCheckedValues(input, output, _passed);
        _passed += input.size();
        return work::Status::OK;
    }
};

/// records the 64-bit stream position and the value of each marker tag it is handed, and checks the sample values the
/// source writes
struct WrapSink : Block<WrapSink> {
    PortIn<std::uint8_t> in;

    GR_MAKE_REFLECTABLE(WrapSink, in);

    std::uint64_t              nSamples    = 0ULL;
    std::uint64_t              nReceived   = 0ULL;
    std::uint64_t              nChecked    = 0ULL;
    std::uint64_t              nMismatched = 0ULL;
    std::vector<std::uint64_t> tagsAt{};
    std::vector<std::uint64_t> markers{};

    work::Status processBulk(InputSpanLike auto& inSpan) {
        for (std::uint64_t position = std::max(nReceived, kCheckFrom); position < std::min(nReceived + inSpan.size(), kCheckTo); ++position) {
            ++nChecked;
            nMismatched += inSpan[toSize(position - nReceived)] == sampleAt(position) ? 0ULL : 1ULL;
        }
        for (const auto& [relIndex, map] : inSpan.tags()) {
            if (const std::optional<std::uint64_t> marker = markerOf(map.get()); marker.has_value()) {
                tagsAt.push_back(static_cast<std::uint64_t>(static_cast<std::int64_t>(nReceived) + std::int64_t{relIndex}));
                markers.push_back(*marker);
            }
        }
        nReceived += inSpan.size();
        std::ignore = inSpan.consume(inSpan.size());
        return nReceived >= nSamples ? work::Status::DONE : work::Status::OK;
    }
};

struct WrapCase {
    std::uint64_t              nSamples = 0ULL;
    std::vector<std::uint64_t> tagsAt{};
};

struct SinkRecord {
    std::uint64_t              nReceived   = 0ULL;
    std::uint64_t              nChecked    = 0ULL;
    std::uint64_t              nMismatched = 0ULL;
    std::vector<std::uint64_t> tagsAt{};
    std::vector<std::uint64_t> markers{};
};

struct WrapRun {
    bool       completed = false;
    SinkRecord sink{};
};

[[nodiscard]] SinkRecord recordOf(const WrapSink& sink) { return {.nReceived = sink.nReceived, .nChecked = sink.nChecked, .nMismatched = sink.nMismatched, .tagsAt = sink.tagsAt, .markers = sink.markers}; }

[[nodiscard]] WrapRun runPast(const WrapCase& wrapCase) {
    Graph      flow;
    auto&      source = flow.emplaceBlock<WrapSource>();
    auto&      sink   = flow.emplaceBlock<WrapSink>();
    const auto edge   = EdgeParameters{.minBufferSize = kBufferSize};
    source.nSamples   = wrapCase.nSamples;
    source.tagsAt     = wrapCase.tagsAt;
    sink.nSamples     = wrapCase.nSamples;

    auto& pass = flow.emplaceBlock<WrapPass>();
    boost::ut::expect(flow.connect<"out", "in">(source, pass, edge).has_value());
    boost::ut::expect(flow.connect<"out", "in">(pass, sink, edge).has_value());

    gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler{};
    boost::ut::expect(scheduler.exchange(std::move(flow)).has_value());
    WrapRun run;
    run.completed = scheduler.runAndWait().has_value();
    run.sink      = recordOf(sink);
    return run;
}

[[nodiscard]] std::string fromWrap(std::uint64_t position) { return std::format("2^32{:+}", static_cast<std::int64_t>(position) - static_cast<std::int64_t>(kWrap)); }

[[nodiscard]] std::string describe(const std::vector<std::uint64_t>& positions) {
    std::string described;
    for (const std::uint64_t position : positions) {
        described += std::format("{}{}", described.empty() ? "" : ", ", fromWrap(position));
    }
    return std::format("[{}]", described);
}

[[nodiscard]] std::string describe(const WrapCase& wrapCase) { return std::format("tags at {}", describe(wrapCase.tagsAt)); }

[[nodiscard]] std::string describe(const SinkRecord& record) { return std::format("received {} = {}, tags at {} carrying {}, {} of {} values differ", record.nReceived, fromWrap(record.nReceived), describe(record.tagsAt), describe(record.markers), record.nMismatched, record.nChecked); }

/// every sample arrives and the values around 2^32 are unchanged
void expectSamples(const SinkRecord& record, std::uint64_t nExpected, const std::string& where) {
    using namespace boost::ut;
    expect(eq(record.nReceived, nExpected)) << where;
    const std::uint64_t checkTo = std::min(nExpected, kCheckTo);
    expect(eq(record.nChecked, checkTo > kCheckFrom ? checkTo - kCheckFrom : 0ULL)) << where;
    expect(eq(record.nMismatched, 0ULL)) << where;
}

void expectTagsOnceAt(const WrapCase& wrapCase) {
    using namespace boost::ut;
    const WrapRun run   = runPast(wrapCase);
    const auto    where = std::format("{}: completed {}, sink {}", describe(wrapCase), run.completed, describe(run.sink));
    std::println("{}", where);
    expect(run.completed) << where;
    expectSamples(run.sink, wrapCase.nSamples, where);
    expect(run.sink.tagsAt == wrapCase.tagsAt) << where;
    expect(run.sink.markers == wrapCase.tagsAt) << where;
}

[[nodiscard]] std::uint64_t nearWrap(std::int64_t offset) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(kWrap) + offset); }

} // namespace qa_tag_index_wrap

const boost::ut::suite<"tag index at 2^32"> tagIndexWrapTests = [] {
    using namespace boost::ut;
    using namespace qa_tag_index_wrap;

    "a tag near 2^32 reaches the sink once at its position"_test = [] { expectTagsOnceAt({.nSamples = kWrap + kAfterWrap, .tagsAt = {nearWrap(-std::int64_t{kChunk / 2U}), nearWrap(-3), nearWrap(0), nearWrap(3)}}); };
};

int main() { /* not needed by the UT framework */ }
