#include <boost/ut.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

#include <gnuradio-4.0/RuntimeTest.hpp>

/**
 * Tests the gr::test::RuntimeTest harness. A graph wired through the harness must deliver what the
 * same graph wired with gr::Graph and gr::scheduler::Simple delivers. Both must give the same
 * samples, the same tags, the same settings on the blocks afterwards, and the same scheduler outcome
 * on a graph that fails.
 */

namespace qa_runtime_test {

using namespace gr;

inline constexpr std::size_t kSamples  = 512UZ;
inline constexpr std::size_t kTagEvery = 64UZ;

struct TagSource : Block<TagSource> {
    PortOut<float> out;

    struct Settings {
        Annotated<gr::Size_t> n_samples = static_cast<gr::Size_t>(kSamples);

        GR_MAKE_REFLECTABLE(Settings, n_samples);
    } settings;

    GR_MAKE_REFLECTABLE(TagSource, out, settings);

    std::size_t _emitted = 0UZ;

    explicit TagSource(property_map init = {}) : Block<TagSource>(std::move(init)) {}

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        if (_emitted >= static_cast<std::size_t>(settings.n_samples)) {
            outSpan.publish(0UZ);
            return work::Status::DONE;
        }
        const std::size_t n = std::min(outSpan.size(), static_cast<std::size_t>(settings.n_samples) - _emitted);
        if (n == 0UZ) {
            outSpan.publish(0UZ);
            return work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        for (std::size_t i = 0UZ; i < n; ++i) {
            const std::size_t index = _emitted + i;
            outSpan[i]              = static_cast<float>(index);
            if (index % kTagEvery == 0UZ) {
                outSpan.publishTag(property_map{{"signal_name", std::string("s") + std::to_string(index)}}, i);
            }
        }
        _emitted += n;
        outSpan.publish(n);
        return work::Status::OK;
    }
};

struct Scale : Block<Scale> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        Annotated<float>       gain  = 1.0f;
        Annotated<std::string> label = "unnamed";

        GR_MAKE_REFLECTABLE(Settings, gain, label);
    } settings;

    GR_MAKE_REFLECTABLE(Scale, in, out, settings);

    explicit Scale(property_map init = {}) : Block<Scale>(std::move(init)) {}

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value * settings.gain; }
};

struct RecordingSink : Block<RecordingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(RecordingSink, in);

    std::vector<float>       samples;
    std::vector<std::string> tagNames;

    work::Status processBulk(InputSpanLike auto& inSpan) {
        for (const Tag& tag : inSpan.rawTags) {
            if (auto it = tag.map.find("signal_name"); it != tag.map.end()) {
                tagNames.push_back(std::string(it->second.value_or(std::string_view{})));
            }
        }
        samples.insert(samples.end(), inSpan.begin(), inSpan.end());
        const std::size_t n = inSpan.size();
        inSpan.consumeTags(n);
        std::ignore = inSpan.consume(n);
        return work::Status::OK;
    }
};

/// fails once it has forwarded a couple of items, so both arms can be compared on the error path
struct FailingRelay : Block<FailingRelay> {
    PortIn<float>  in;
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(FailingRelay, in, out);

    std::size_t _nForwarded = 0UZ;

    work::Status processBulk(InputSpanLike auto& inSpan, OutputSpanLike auto& outSpan) {
        if (_nForwarded >= 2UZ) {
            std::ignore = inSpan.consume(0UZ);
            outSpan.publish(0UZ);
            return work::Status::ERROR;
        }
        const std::size_t n = std::min({inSpan.size(), outSpan.size(), 1UZ});
        for (std::size_t i = 0UZ; i < n; ++i) {
            outSpan[i] = inSpan[i];
        }
        std::ignore = inSpan.consume(n);
        outSpan.publish(n);
        _nForwarded += n;
        return work::Status::OK;
    }
};

struct DiscardingSink : Block<DiscardingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(DiscardingSink, in);

    constexpr void processOne(float /*value*/) const noexcept {}
};

/// forwards its input, and fails its gain at the start when the gain passes 10
struct GainCappedAtStart : Block<GainCappedAtStart> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        Annotated<float> gain = 1.0f;

        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;

    GR_MAKE_REFLECTABLE(GainCappedAtStart, in, out, settings);

    explicit GainCappedAtStart(property_map init = {}) : Block<GainCappedAtStart>(std::move(init)) {}

    void start() {
        if (settings.gain.value > 10.0f) {
            this->fail("gain", "the device runs a gain of 10 at most");
        }
    }

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};

struct Delivery {
    std::vector<float>       samples;
    std::vector<std::string> tagNames;
    float                    gain = 0.0f;
    std::string              label;
};

inline constexpr float kGain = 3.0f;

[[nodiscard]] property_map scaleParameters() { return {{"gain", kGain}, {"label", std::string("scaled")}}; }

[[nodiscard]] Delivery runTyped() {
    using namespace boost::ut;

    gr::Graph flow;
    auto&     source = flow.emplaceBlock<TagSource>();
    auto&     scale  = flow.emplaceBlock<Scale>(scaleParameters());
    auto&     sink   = flow.emplaceBlock<RecordingSink>();
    expect(flow.connect<"out", "in">(source, scale).has_value());
    expect(flow.connect<"out", "in">(scale, sink).has_value());

    gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler{};
    expect(scheduler.exchange(std::move(flow)).has_value());
    expect(scheduler.runAndWait().has_value());

    return {sink.samples, sink.tagNames, scale.settings.gain.value, scale.settings.label.value};
}

[[nodiscard]] Delivery runErased() {
    using namespace boost::ut;

    gr::test::RuntimeTest test;
    auto&                 source = test.emplace<TagSource>();
    auto&                 scale  = test.emplace<Scale>(scaleParameters());
    auto&                 sink   = test.emplace<RecordingSink>();
    expect(test.connect(source, "out", scale, "in").has_value());
    expect(test.connect(scale, "out", sink, "in").has_value());

    expect(test.run().has_value());

    return {sink.samples, sink.tagNames, scale.settings.gain.value, scale.settings.label.value};
}

} // namespace qa_runtime_test

const boost::ut::suite<"erased test harness"> _runtimeTest = [] {
    using namespace boost::ut;
    using namespace qa_runtime_test;

    "the erased and the typed arm deliver the same stream and tags, and apply the same settings"_test = [] {
        const Delivery typed  = runTyped();
        const Delivery erased = runErased();

        expect(eq(typed.samples.size(), kSamples)) << "the typed arm must deliver the whole stream";
        expect(eq(erased.samples.size(), typed.samples.size())) << "the arms deliver a different number of samples";
        expect(std::ranges::equal(erased.samples, typed.samples)) << "the arms deliver different samples";

        expect(eq(typed.tagNames.size(), kSamples / kTagEvery)) << "the typed arm must carry every tag";
        expect(std::ranges::equal(erased.tagNames, typed.tagNames)) << "the arms carry different tags";

        expect(eq(typed.gain, kGain) && eq(typed.label, std::string("scaled"))) << "the typed arm must apply the settings given at construction";
        expect(eq(erased.gain, typed.gain) && eq(erased.label, typed.label)) << "the arms applied different settings";
    };

    "a graph that fails drives both arms to the same state"_test = [] {
        gr::Graph flow;
        auto&     typedSource = flow.emplaceBlock<TagSource>();
        auto&     typedRelay  = flow.emplaceBlock<FailingRelay>();
        auto&     typedSink   = flow.emplaceBlock<RecordingSink>();
        expect(flow.connect<"out", "in">(typedSource, typedRelay).has_value());
        expect(flow.connect<"out", "in">(typedRelay, typedSink).has_value());

        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::single_threaded> scheduler{};
        expect(scheduler.exchange(std::move(flow)).has_value());
        expect(!scheduler.runAndWait().has_value()) << "a run ending in ERROR is reported as failed";
        const bool typedFailed = scheduler.state() == gr::lifecycle::State::ERROR;

        gr::test::RuntimeTest test;
        auto&                 source = test.emplace<TagSource>();
        auto&                 relay  = test.emplace<FailingRelay>();
        auto&                 sink   = test.emplace<RecordingSink>();
        expect(test.connect(source, "out", relay, "in").has_value());
        expect(test.connect(relay, "out", sink, "in").has_value());
        expect(!test.run().has_value()) << "the erased arm reports the failed run the same way";
        const bool erasedFailed = test.state() == gr::Runtime::State::Error;

        expect(typedFailed) << "the typed arm must reach the error state";
        expect(eq(erasedFailed, typedFailed)) << "the arms disagree on whether the graph failed";
        expect(eq(relay._nForwarded, typedRelay._nForwarded)) << "the arms forwarded a different number of items before failing";
    };

    "runWithin() keeps why no run started, and a later run that starts clears it"_test = [] {
        constexpr std::string_view kUnknownScheduler = "qa::NoSuchScheduler";
        gr::test::RuntimeTest      test;
        auto&                      source = test.emplace<TagSource>();
        auto&                      sink   = test.emplace<RecordingSink>();
        expect(test.connect(source, "out", sink, "in").has_value());

        expect(!test.runWithin(std::chrono::seconds(5), kUnknownScheduler)) << "a run on a scheduler nothing registers reported that it ended";
        expect(test.refusal().has_value() && test.refusal()->message.contains(kUnknownScheduler)) << "the reason does not name the scheduler";

        expect(test.runWithin(std::chrono::seconds(5))) << "the graph did not end on the default scheduler";
        expect(!test.refusal().has_value()) << "a run that started kept the earlier reason";
        expect(eq(sink.samples.size(), kSamples)) << "the run after the refusal did not deliver every sample";
    };

    "a key that fails at the start is an error of start() and of runWithin()"_test = [] {
        const auto wire = [](gr::test::RuntimeTest& test) {
            auto& source = test.emplace<TagSource>();
            auto& capped = test.emplace<GainCappedAtStart>({{"gain", 30.0f}});
            auto& sink   = test.emplace<DiscardingSink>();
            expect(test.connect(source, "out", capped, "in").has_value());
            expect(test.connect(capped, "out", sink, "in").has_value());
        };

        gr::test::RuntimeTest started;
        wire(started);
        const std::expected<void, gr::RuntimeError> result = started.start();
        expect(fatal(!result.has_value())) << "a start with a failed key returned success";
        expect(result.error().message.contains("gain")) << result.error().message;
        expect(started.refusal().has_value() && started.refusal()->message == result.error().message) << "start() kept no reason, or another than it returned";
        started.stop();

        gr::test::RuntimeTest test;
        wire(test);
        expect(!test.runWithin(std::chrono::seconds(5))) << "runWithin() reported a run with a failed key as one that ended";
        expect(test.refusal().has_value() && test.refusal()->message.contains("gain")) << "runWithin() kept no reason for the failed key";
        expect(test.state() != gr::Runtime::State::Running) << "runWithin() left the run with the failed key running";
    };
};

int main() { /* tests are statically registered */ }
