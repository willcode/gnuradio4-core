#include <boost/ut.hpp>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>
#include <gnuradio-4.0/Runtime.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/YamlPmt.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "build_configure.hpp"
#include "settings_utils.hpp"

/**
 * A graph built and run through gr::Runtime by name, against the same graph built with the typed API. Every writable
 * member is settable through the erased path, and the two arms deliver identical samples and tags.
 *
 * gnuradio4-core carries no standard block library. The blocks are defined and registered here.
 */

namespace qa_runtime {

using namespace gr;
using boost::ut::expect;

struct TagRecord {
    std::size_t  index{};
    property_map map{};
};

struct Collected {
    std::vector<float>     samples;
    std::vector<TagRecord> tags;
};

inline std::mutex& collectorMutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::map<std::string, Collected>& collector() {
    static std::map<std::string, Collected> collected;
    return collected;
}

inline std::map<std::string, std::size_t>& counted() {
    static std::map<std::string, std::size_t> nCounted;
    return nCounted;
}

inline Collected takeCollected(const std::string& sinkName) {
    std::lock_guard guard(collectorMutex());
    auto            entry = collector().find(sinkName);
    if (entry == collector().end()) {
        return {};
    }
    Collected result = std::move(entry->second);
    collector().erase(entry);
    return result;
}

inline std::string messageOf(const auto& expected) {
    if (expected.has_value()) {
        return {};
    }
    if constexpr (std::same_as<std::remove_cvref_t<decltype(expected.error())>, gr::settings::Rejected>) {
        return gr::settings::describeRejected(expected.error());
    } else {
        return expected.error().message;
    }
}

/// whether `refused` is the one entry `<unique name>.<key>` with `reason`, the unique name of a block of type `typeName`,
/// `<typeName>#<number>`
inline bool isUniqueEntry(const gr::settings::Rejected& refused, std::string_view typeName, std::string_view key, std::string_view reason) {
    if (refused.size() != 1UZ || refused.front().reason != reason) {
        return false;
    }
    const std::string      prefix = std::format("{}#", typeName);
    const std::string_view named  = refused.front().key;
    if (!named.starts_with(prefix)) {
        return false;
    }
    const std::string_view numbered = named.substr(prefix.size());
    const std::size_t      dot      = numbered.find('.');
    return dot != std::string_view::npos && dot > 0UZ && numbered.substr(dot + 1UZ) == key && std::ranges::all_of(numbered.substr(0UZ, dot), [](char c) { return c >= '0' && c <= '9'; });
}

/// counts up from zero and tags every `tag_every` samples. Both arms see one deterministic stream.
struct RampSource : Block<RampSource> {
    PortOut<float> out;

    struct Settings {
        Annotated<gr::Size_t, Doc<"samples to emit before finishing">>            n_samples = 4096U;
        Annotated<gr::Size_t, Doc<"tag period in samples, 0 to disable tagging">> tag_every = 512U;

        GR_MAKE_REFLECTABLE(Settings, n_samples, tag_every);
    } settings;

    GR_MAKE_REFLECTABLE(RampSource, out, settings);

    gr::Size_t emitted = 0U;

    explicit RampSource(property_map init = {}) : Block<RampSource>(std::move(init)) {}

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        if (emitted >= settings.n_samples) {
            outSpan.publish(0UZ);
            return work::Status::DONE;
        }
        const std::size_t n = std::min(outSpan.size(), static_cast<std::size_t>(settings.n_samples - emitted));
        if (n == 0UZ) {
            outSpan.publish(0UZ);
            return work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        for (std::size_t i = 0UZ; i < n; ++i) {
            const gr::Size_t index = emitted + static_cast<gr::Size_t>(i);
            outSpan[i]             = static_cast<float>(index);
            if (settings.tag_every > 0U && index % settings.tag_every == 0U) {
                outSpan.publishTag(property_map{{"trigger_name", std::format("t{}", index)}}, i);
            }
        }
        emitted += static_cast<gr::Size_t>(n);
        outSpan.publish(n);
        return work::Status::OK;
    }
};

struct Scale : Block<Scale> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        Annotated<float>              gain    = 1.0f;
        Annotated<std::string>        label   = "scale";
        Annotated<bool>               enabled = true;
        Annotated<std::vector<float>> taps    = std::vector<float>{1.0f};

        GR_MAKE_REFLECTABLE(Settings, gain, label, enabled, taps);
    } settings;

    GR_MAKE_REFLECTABLE(Scale, in, out, settings);

    explicit Scale(property_map init = {}) : Block<Scale>(std::move(init)) {}

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return settings.enabled ? value * settings.gain : value; }
};

/// the shape of a multi-input arithmetic block, whose inputs are one collection port addressed as "in#0"
struct SumInputs : Block<SumInputs> {
    std::vector<PortIn<float>> in;
    PortOut<float>             out;

    struct Settings {
        Annotated<gr::Size_t, Limits<Min<1U>, Max<8U>>, PortCountFor<"in">> n_inputs = 2U;

        GR_MAKE_REFLECTABLE(Settings, n_inputs);
    } settings;

    GR_MAKE_REFLECTABLE(SumInputs, in, out, settings);

    explicit SumInputs(property_map init = {}) : Block<SumInputs>(std::move(init)) { in.resize(settings.n_inputs); }

    void applySettings(const Settings& s) { in.resize(s.n_inputs); }

    template<InputSpanLike TInSpan>
    work::Status processBulk(const std::span<TInSpan>& inSpans, OutputSpanLike auto& outSpan) const {
        std::copy(inSpans[0].begin(), inSpans[0].end(), outSpan.begin());
        for (std::size_t port = 1UZ; port < inSpans.size(); ++port) {
            std::transform(outSpan.begin(), outSpan.end(), inSpans[port].begin(), outSpan.begin(), std::plus<float>{});
        }
        return work::Status::OK;
    }
};

struct RecordingSink : Block<RecordingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(RecordingSink, in);

    explicit RecordingSink(property_map init = {}) : Block<RecordingSink>(std::move(init)) {}

    work::Status processBulk(InputSpanLike auto& inSpan) {
        const std::size_t n = inSpan.size();
        {
            std::lock_guard guard(collectorMutex());
            Collected&      collected = collector()[std::string(this->name)];
            collected.samples.insert(collected.samples.end(), inSpan.begin(), inSpan.begin() + static_cast<std::ptrdiff_t>(n));
            for (const Tag& tag : inSpan.rawTags) {
                collected.tags.push_back(TagRecord{tag.index, tag.map});
            }
        }
        inSpan.consumeTags(n);
        std::ignore = inSpan.consume(n);
        return work::Status::OK;
    }
};

/// publishes zeros until the run is stopped
struct EndlessSource : Block<EndlessSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(EndlessSource, out);

    explicit EndlessSource(property_map init = {}) : Block<EndlessSource>(std::move(init)) {}

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        std::fill(outSpan.begin(), outSpan.end(), 0.0f);
        outSpan.publish(outSpan.size());
        return work::Status::OK;
    }
};

/// counts the samples it consumes and keeps none. An endless source can feed it for a whole case.
struct CountingSink : Block<CountingSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(CountingSink, in);

    explicit CountingSink(property_map init = {}) : Block<CountingSink>(std::move(init)) {}

    work::Status processBulk(InputSpanLike auto& inSpan) {
        const std::size_t n = inSpan.size();
        {
            std::lock_guard guard(collectorMutex());
            counted()[std::string(this->name)] += n;
        }
        std::ignore = inSpan.consume(n);
        return work::Status::OK;
    }
};

/// counts the samples it consumes in a status value, which the block writes while it runs
struct TallySink : Block<TallySink> {
    PortIn<float> in;

    struct Status {
        Annotated<gr::Size_t, Doc<"samples consumed">> n_consumed = 0U;

        GR_MAKE_REFLECTABLE(Status, n_consumed);
    } status;

    GR_MAKE_REFLECTABLE(TallySink, in, status);

    explicit TallySink(property_map init = {}) : Block<TallySink>(std::move(init)) {}

    work::Status processBulk(InputSpanLike auto& inSpan) {
        const std::size_t n = inSpan.size();
        std::ignore         = inSpan.consume(n);
        status.n_consumed   = static_cast<gr::Size_t>(status.n_consumed.value + n); // the count its settings read
        return work::Status::OK;
    }
};

/// an ordinary output beside an optional one
struct DualSource : Block<DualSource> {
    PortOut<float>           out;
    PortOut<float, Optional> monitor;

    GR_MAKE_REFLECTABLE(DualSource, out, monitor);

    work::Status processBulk(OutputSpanLike auto& outSpan, OutputSpanLike auto& monitorSpan) {
        outSpan.publish(0UZ);
        monitorSpan.publish(0UZ);
        return work::Status::DONE;
    }
};

/// an asynchronous input beside a synchronous output
struct AsyncInput : Block<AsyncInput> {
    PortIn<float, Async> in;
    PortOut<float>       out;

    GR_MAKE_REFLECTABLE(AsyncInput, in, out);

    work::Status processBulk(InputSpanLike auto&, OutputSpanLike auto&) { return work::Status::OK; }
};

/// a message input beside a stream input that declares its sample counts
struct ControlledChunks : Block<ControlledChunks> {
    MsgPortIn                                  control;
    PortIn<float, RequiredSamples<64U, 1024U>> in;
    PortOut<float>                             out;

    GR_MAKE_REFLECTABLE(ControlledChunks, control, in, out);

    work::Status processBulk(InputSpanLike auto&, OutputSpanLike auto&) { return work::Status::OK; }
};

/// a source whose start() throws. Every run of its graph fails.
struct FailingStartSource : Block<FailingStartSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(FailingStartSource, out);

    explicit FailingStartSource(property_map init = {}) : Block<FailingStartSource>(std::move(init)) {}

    void start() { throw gr::exception("the source refused to start"); }

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return work::Status::DONE;
    }
};

/// a source that reports an error on the message plane once and ends
struct ReportingSource : Block<ReportingSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(ReportingSource, out);

    explicit ReportingSource(property_map init = {}) : Block<ReportingSource>(std::move(init)) {}

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        this->emitErrorMessage("processBulk", "the source reports a fault");
        outSpan.publish(0UZ);
        return work::Status::DONE;
    }
};

/// holds each GatedStopSink's stop() until a case opens it, for at most ten seconds, and counts the stops it held
struct StopGate {
    std::mutex              mutex;
    std::condition_variable changed;
    bool                    isOpen = false;
    std::size_t             nStops = 0UZ;
};

inline StopGate& stopGate() {
    static StopGate gate;
    return gate;
}

/// counts the samples it consumes as CountingSink does, and its stop() returns only once stopGate() opens
struct GatedStopSink : Block<GatedStopSink> {
    PortIn<float> in;

    GR_MAKE_REFLECTABLE(GatedStopSink, in);

    explicit GatedStopSink(property_map init = {}) : Block<GatedStopSink>(std::move(init)) {}

    void stop() {
        StopGate&        gate = stopGate();
        std::unique_lock lock(gate.mutex);
        ++gate.nStops;
        gate.changed.notify_all();
        std::ignore = gate.changed.wait_for(lock, std::chrono::seconds(10), [&gate] { return gate.isOpen; });
    }

    work::Status processBulk(InputSpanLike auto& inSpan) {
        const std::size_t n = inSpan.size();
        {
            std::lock_guard guard(collectorMutex());
            counted()[std::string(this->name)] += n;
        }
        std::ignore = inSpan.consume(n);
        return work::Status::OK;
    }
};

/// lets a LatchedStartSource's start() return once a case opens it, for at most ten seconds
struct StartLatch {
    std::mutex              mutex;
    std::condition_variable changed;
    bool                    entered = false;
    bool                    isOpen  = false;
};

inline StartLatch& startLatch() {
    static StartLatch latch;
    return latch;
}

/// an endless source whose start() returns only once startLatch() opens
struct LatchedStartSource : Block<LatchedStartSource> {
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(LatchedStartSource, out);

    explicit LatchedStartSource(property_map init = {}) : Block<LatchedStartSource>(std::move(init)) {}

    void start() {
        StartLatch&      latch = startLatch();
        std::unique_lock lock(latch.mutex);
        latch.entered = true;
        latch.changed.notify_all();
        std::ignore = latch.changed.wait_for(lock, std::chrono::seconds(10), [&latch] { return latch.isOpen; });
    }

    work::Status processBulk(OutputSpanLike auto& outSpan) {
        outSpan.publish(0UZ);
        return work::Status::OK;
    }
};

/// closes startLatch(), then on its own thread asks the runtime's stop once a LatchedStartSource's start() has entered,
/// and opens the latch once the stop moved the runtime on from running or ten seconds have passed
inline std::thread stopDuringStart(gr::Runtime& runtime) {
    {
        StartLatch&     latch = startLatch();
        std::lock_guard lock(latch.mutex);
        latch.entered = false;
        latch.isOpen  = false;
    }
    return std::thread([&runtime] {
        using namespace std::chrono_literals;
        StartLatch& latch = startLatch();
        {
            std::unique_lock lock(latch.mutex);
            std::ignore = latch.changed.wait_for(lock, 10s, [&latch] { return latch.entered; });
        }
        std::ignore         = runtime.stopFor(0ns); // the request goes on on the runtime's own thread
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (runtime.state() == gr::Runtime::State::Running && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        std::lock_guard lock(latch.mutex);
        latch.isOpen = true;
        latch.changed.notify_all();
    });
}

/// a block that declares version 2
struct VersionedRelay : Block<VersionedRelay> {
    static constexpr auto attributes = gr::block::describe(2U);

    PortIn<float>  in;
    PortOut<float> out;

    GR_MAKE_REFLECTABLE(VersionedRelay, in, out);

    explicit VersionedRelay(property_map init = {}) : Block<VersionedRelay>(std::move(init)) {}

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};

/// a block without ports whose start() fails a gain above 10, which its device lacks, and which runs until stopped
struct GainCappedAtStart : Block<GainCappedAtStart> {
    struct Settings {
        float gain = 1.f;

        GR_MAKE_REFLECTABLE(Settings, gain);
    } settings;

    GR_MAKE_REFLECTABLE(GainCappedAtStart, settings);

    explicit GainCappedAtStart(property_map init = {}) : Block<GainCappedAtStart>(std::move(init)) {}

    void start() {
        if (settings.gain > 10.f) {
            this->fail("gain", "the device runs a gain of 10 at most");
        }
    }

    [[nodiscard]] work::Status processBulk() { return work::Status::OK; }
};

/// a block whose declared sample rate lies outside its limits, which is not ready until a `set` gives one
struct RateUnset : Block<RateUnset> {
    PortIn<float>  in;
    PortOut<float> out;

    struct Settings {
        Annotated<float, Limits<Min<1.f>, Max<1e7f>>> sample_rate = 0.f;

        GR_MAKE_REFLECTABLE(Settings, sample_rate);
    } settings;

    GR_MAKE_REFLECTABLE(RateUnset, in, out, settings);

    explicit RateUnset(property_map init = {}) : Block<RateUnset>(std::move(init)) {}

    [[nodiscard]] constexpr float processOne(float value) const noexcept { return value; }
};

/// a ramp through a `RateUnset` into a sink named `sinkName`, under a runtime
inline std::expected<gr::Runtime, gr::RuntimeError> rateUnsetChain(std::string_view sinkName, std::string& unsetName) {
    auto  flow   = std::make_unique<gr::Graph>();
    auto& source = flow->emplaceBlock<RampSource>({{"n_samples", gr::Size_t{16U}}});
    auto& unset  = flow->emplaceBlock<RateUnset>();
    auto& sink   = flow->emplaceBlock<RecordingSink>({{"name", std::string(sinkName)}});
    expect(flow->connect<"out", "in">(source, unset).has_value());
    expect(flow->connect<"out", "in">(unset, sink).has_value());
    unsetName = std::string(unset.unique_name);
    return Runtime::create(RuntimeGraph::adopt(std::move(flow), {}));
}

inline void registerTestBlocks() {
    static const bool registered = [] {
        BlockRegistry& registry = globalBlockRegistry();
        return registry.insert<RampSource>("=qa::RampSource") && registry.insert<Scale>("=qa::Scale")                                        //
               && registry.insert<RecordingSink>("=qa::RecordingSink") && registry.insert<SumInputs>("=qa::SumInputs")                       //
               && registry.insert<EndlessSource>("=qa::EndlessSource") && registry.insert<CountingSink>("=qa::CountingSink")                 //
               && registry.insert<FailingStartSource>("=qa::FailingStartSource") && registry.insert<TallySink>("=qa::TallySink")             //
               && registry.insert<ReportingSource>("=qa::ReportingSource") && registry.insert<LatchedStartSource>("=qa::LatchedStartSource") //
               && registry.insert<GainCappedAtStart>("=qa::GainCappedAtStart") && registry.insert<VersionedRelay>("=qa::VersionedRelay");
    }();
    expect(registered) << "the test blocks must reach the global registry";
}

/// "gr::Foo#17" -> "gr::Foo": the id is process-unique, so two arms never share one
inline std::string typeOf(std::string_view uniqueName) {
    const auto separator = uniqueName.rfind('#');
    return std::string(separator == std::string_view::npos ? uniqueName : uniqueName.substr(0UZ, separator));
}

/// the same three-block chain, built with the typed API
inline gr::Graph typedChain(std::string_view sinkName, gr::Size_t nSamples, float gain) {
    gr::Graph flow;
    auto&     source = flow.emplaceBlock<RampSource>({{"name", std::string("source")}, {"n_samples", nSamples}});
    auto&     scale  = flow.emplaceBlock<Scale>({{"name", std::string("scale")}, {"gain", gain}});
    auto&     sink   = flow.emplaceBlock<RecordingSink>({{"name", std::string(sinkName)}});
    expect(flow.connect<"out", "in">(source, scale).has_value());
    expect(flow.connect<"out", "in">(scale, sink).has_value());
    return flow;
}

inline void runTyped(gr::Graph&& flow) {
    gr::scheduler::Simple<> scheduler;
    expect(scheduler.exchange(std::move(flow)).has_value());
    expect(scheduler.runAndWait().has_value());
}

/// the same three-block chain, built through the entry
inline std::expected<gr::Runtime, gr::RuntimeError> erasedChain(std::string_view sinkName, gr::Size_t nSamples, float gain) {
    RuntimeGraph graph;
    auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", nSamples}});
    auto         scale  = graph.emplace("qa::Scale", "scale", {{"gain", gain}});
    auto         sink   = graph.emplace("qa::RecordingSink", sinkName);
    expect(source.has_value() && scale.has_value() && sink.has_value());
    expect(graph.connect(*source, "out", *scale, "in").has_value());
    expect(graph.connect(*scale, "out", *sink, "in").has_value());
    return Runtime::create(std::move(graph));
}

/// an endless source feeding a sink that counts and keeps nothing
inline std::expected<gr::Runtime, gr::RuntimeError> endlessChain(std::string_view sinkName) {
    RuntimeGraph graph;
    auto         source = graph.emplace("qa::EndlessSource", "source");
    auto         sink   = graph.emplace("qa::CountingSink", sinkName);
    expect(source.has_value() && sink.has_value());
    expect(graph.connect(*source, "out", *sink, "in").has_value());
    return Runtime::create(std::move(graph));
}

inline std::size_t countedSize(const std::string& sinkName) {
    std::lock_guard guard(collectorMutex());
    const auto      entry = counted().find(sinkName);
    return entry == counted().end() ? 0UZ : entry->second;
}

/// waits until the sink has counted more than `nBefore` samples, for at most three seconds, and returns its count
inline std::size_t awaitCountAbove(const std::string& sinkName, std::size_t nBefore) {
    const auto started = std::chrono::steady_clock::now();
    while (countedSize(sinkName) <= nBefore && std::chrono::steady_clock::now() - started < std::chrono::seconds(3)) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    return countedSize(sinkName);
}

/// closes the gate and clears its count
inline void closeStopGate() {
    StopGate&       gate = stopGate();
    std::lock_guard lock(gate.mutex);
    gate.isOpen = false;
    gate.nStops = 0UZ;
}

inline void openStopGate() {
    StopGate&       gate = stopGate();
    std::lock_guard lock(gate.mutex);
    gate.isOpen = true;
    gate.changed.notify_all();
}

/// waits until the gate has held `nStops` stops, for at most three seconds, and returns how many it held
inline std::size_t awaitHeldStops(std::size_t nStops) {
    StopGate&        gate = stopGate();
    std::unique_lock lock(gate.mutex);
    std::ignore = gate.changed.wait_for(lock, std::chrono::seconds(3), [&gate, nStops] { return gate.nStops >= nStops; });
    return gate.nStops;
}

inline std::optional<float> floatAt(const property_map& map, const std::string& key) {
    const auto entry = map.find(convert_string_domain(key));
    if (entry == map.end() || entry->second.get_if<float>() == nullptr) {
        return std::nullopt;
    }
    return *entry->second.get_if<float>();
}

inline bool sameTags(const std::vector<TagRecord>& lhs, const std::vector<TagRecord>& rhs) {
    return std::ranges::equal(lhs, rhs, [](const TagRecord& a, const TagRecord& b) { return a.index == b.index && a.map == b.map; });
}

/// a definitions root holding two recipes in a temporary directory. The exported parameter `level` of
/// `qa::LevelRecipe` has no default and is required. `qa::CountRecipe` sizes the inputs of an inner `qa::SumInputs` by
/// its exported parameter `count`
struct LevelRecipeRoot {
    std::filesystem::path path = std::filesystem::temp_directory_path() / "gr4_qa_erased_runtime_recipe";

    LevelRecipeRoot() {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
        std::ofstream(path / "index.yaml") << "assets:\n  - file: level_recipe.yaml\n    created: \"2024-01-01-00:00:00\"\n    modified: \"2024-01-01-00:00:00\"\n    block_type: qa::LevelRecipe\n"
                                              "  - file: count_recipe.yaml\n    created: \"2024-01-01-00:00:00\"\n    modified: \"2024-01-01-00:00:00\"\n    block_type: qa::CountRecipe\n";
        std::ofstream(path / "count_recipe.yaml") << R"yaml(definition_metadata:
  block_type: qa::CountRecipe
blocks:
  - id: SUBGRAPH
    parameters:
      name: count_recipe
    exported_parameters:
      - name: count
        type: uint32
    graph:
      blocks:
        - id: "qa::SumInputs"
          parameters:
            name: inner_sum
            n_inputs: "=count"
)yaml";
        std::ofstream(path / "level_recipe.yaml") << R"yaml(definition_metadata:
  block_type: qa::LevelRecipe
blocks:
  - id: SUBGRAPH
    parameters:
      name: level_recipe
    exported_parameters:
      - name: level
        type: float32
    graph:
      blocks:
        - id: "qa::Scale"
          parameters:
            name: inner
            gain: "=level"
      exported_ports:
        - [inner, INPUT, in, in]
        - [inner, OUTPUT, out, out]
)yaml";
    }

    LevelRecipeRoot(const LevelRecipeRoot&)            = delete;
    LevelRecipeRoot& operator=(const LevelRecipeRoot&) = delete;

    ~LevelRecipeRoot() { std::filesystem::remove_all(path); }
};

/// a graph holding one `qa::Scale` named `scale`, over a loader that reads `root`
inline std::expected<RuntimeGraph, RuntimeError> recipeGraph(const LevelRecipeRoot& root) {
    auto loader = std::make_shared<PluginLoader>(globalBlockRegistry(), globalSchedulerRegistry(), std::vector<std::string>{root.path.string()});
    return RuntimeGraph::fromYaml(std::move(loader), "blocks:\n  - id: qa::Scale\n    parameters:\n      name: scale\n");
}

} // namespace qa_runtime

#ifdef INTERNAL_ENABLE_BLOCK_PLUGINS
namespace qa_runtime {

inline bool setEnvironment(const char* name, const std::string& value) {
#ifdef _WIN32
    return ::_putenv_s(name, value.c_str()) == 0;
#else
    return ::setenv(name, value.c_str(), 1) == 0;
#endif
}

} // namespace qa_runtime

/**
 * A graph over a loader the program builds, which reads that loader and not the process's one.
 *
 * The suites of this file run in the order they appear, and this one runs first. The process's loader reads
 * GNURADIO4_PLUGIN_DIRECTORIES once, when a case first uses it. The case names a directory that does not exist before
 * that. The process's loader then holds no plugin.
 */
const boost::ut::suite<"a program's own loader"> programLoaderTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using qa_runtime::messageOf;

    "a document naming a plugin block loads through the program's loader and not the process's, and the graph, its runtime and its handles keep that loader"_test = [] {
        constexpr std::string_view kSourceKey       = "good::fixed_source<float32>";
        constexpr std::string_view kDocument        = "blocks:\n  - id: good::fixed_source<float32>\n    parameters:\n      name: source\n";
        constexpr gr::Size_t       kChosenTimeout   = 37U;
        const std::string          missingDirectory = std::string(TESTS_BINARY_PATH) + "/no_such_plugin_directory";
        expect(fatal(qa_runtime::setEnvironment("GNURADIO4_PLUGIN_DIRECTORIES", missingDirectory)));
        expect(fatal(!std::ranges::contains(globalPluginLoader().availableBlocks(), kSourceKey))) << "the process's loader holds the plugin block already";

        auto loader = std::make_shared<PluginLoader>(globalBlockRegistry(), globalSchedulerRegistry(), std::vector<std::string>{std::string(TESTS_BINARY_PATH) + "/plugins"});
        expect(fatal(std::ranges::contains(loader->availableBlocks(), kSourceKey))) << "the program's loader holds no plugin block";

        const auto throughProcess = RuntimeGraph::fromYaml(nullptr, kDocument);
        expect(fatal(!throughProcess.has_value())) << "the process's loader resolved a block only the program's loader holds";
        expect(throughProcess.error().message.contains(kSourceKey)) << throughProcess.error().message;

        const std::vector<std::string> schedulers = loader->availableSchedulers();
        const auto                     scheduler  = std::ranges::find_if(schedulers, [](const std::string& name) { return name.contains("GoodMathScheduler"); });
        expect(fatal(scheduler != schedulers.end())) << "the program's loader holds no plugin scheduler";
        expect(!Runtime::create(RuntimeGraph{}, *scheduler).has_value()) << "the process's loader built the plugin scheduler";

        const std::weak_ptr<PluginLoader> watched = loader;
        BlockHandle                       pluginBlock;
        BlockHandle                       pluginScheduler;
        {
            auto graph = RuntimeGraph::fromYaml(std::move(loader), kDocument);
            expect(fatal(graph.has_value())) << messageOf(graph);
            const auto found = graph->find("source");
            expect(fatal(found.has_value())) << "the loaded block is not in the graph";
            pluginBlock = *found;
            expect(!watched.expired()) << "the graph does not keep its loader";

            const auto unconverted = Runtime::create(std::move(*graph), *scheduler, {{"timeout_ms", std::string("soon")}});
            expect(fatal(!unconverted.has_value())) << "a value that does not convert to the plugin scheduler's setting was taken";
            expect(unconverted.error().message.contains("timeout_ms")) << unconverted.error().message;
            expect(fatal(graph->find("source").has_value())) << "a create that refused a value consumed the graph";

            const auto refused = Runtime::create(std::move(*graph), *scheduler, {{"process_stream_to_message_ratio", gr::Size_t{0U}}});
            expect(fatal(!refused.has_value())) << "a value the plugin scheduler's limits refuse was taken";
            expect(refused.error().message.contains("process_stream_to_message_ratio")) << refused.error().message;
            expect(fatal(graph->find("source").has_value())) << "a refused create consumed the graph";

            auto runtime = Runtime::create(std::move(*graph), *scheduler, {{"timeout_ms", kChosenTimeout}});
            expect(fatal(runtime.has_value())) << messageOf(runtime);
            expect(!watched.expired()) << "the runtime does not keep its graph's loader";
            pluginScheduler = runtime->scheduler();
        }
        const std::expected<gr::Size_t, settings::Rejected> timeout = pluginScheduler.get<gr::Size_t>("timeout_ms");
        expect(fatal(timeout.has_value())) << "the plugin scheduler's handle reports no timeout_ms: " << messageOf(timeout);
        expect(eq(*timeout, kChosenTimeout)) << "a plugin scheduler whose constructor takes no settings was not given the caller's";
        // the plugin's code stays mapped while a handle holds one of its objects
        expect(fatal(!watched.expired())) << "the handles do not keep the loader of their graph";
        expect(eq(pluginBlock.name(), std::string("source")));
        expect(pluginBlock.typeName().contains("fixed_source")) << pluginBlock.typeName();
        expect(!settings::heldValues(pluginBlock.get()).empty()) << "the plugin block's handle reads no settings";
        expect(!pluginScheduler.writableMembers().empty()) << "the plugin scheduler's handle reads no settings";

        pluginBlock = BlockHandle{};
        expect(!watched.expired()) << "the scheduler's handle does not keep the loader";
        pluginScheduler = BlockHandle{};
        expect(watched.expired()) << "the loader outlives the graph, the runtime and the handles that held it";
    };
};
#endif

const boost::ut::suite<"erased runtime"> erasedRuntimeTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "a graph built by name runs and produces the expected stream"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("basic", 1024U, 2.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());

        const Collected collected = takeCollected("basic");
        expect(fatal(eq(collected.samples.size(), 1024UZ)));
        expect(eq(collected.samples.front(), 0.0f));
        expect(eq(collected.samples.back(), 2.0f * 1023.0f));
    };

    "an unknown type and a mistyped port name are reported, not thrown"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;

        const auto missing = graph.emplace("qa::NoSuchBlock", "nope");
        expect(fatal(!missing.has_value()));
        expect(missing.error().message.contains("qa::NoSuchBlock")) << missing.error().message;

        const auto source = graph.emplace("qa::RampSource", "source");
        const auto sink   = graph.emplace("qa::RecordingSink", "sink");
        expect(fatal(source.has_value() && sink.has_value()));

        const auto typo = graph.connect(*source, "outt", *sink, "in");
        expect(fatal(!typo.has_value()));
        expect(typo.error().message.contains("[out]")) << "the refusal lists the ports the block has: " << typo.error().message;
    };

    "a setting the block does not declare is emplace()'s error, and nothing throws"_test = [] {
        registerTestBlocks();
        using Emplaced = std::expected<BlockHandle, RuntimeError>;
        RuntimeGraph graph;

        std::optional<Emplaced> misspelled;
        expect(nothrow([&] { misspelled.emplace(graph.emplace("qa::Scale", "scale", {{"gian", 2.0f}})); })) << "the refusal left emplace() as an exception";
        expect(fatal(misspelled.has_value() && !misspelled->has_value())) << "emplace() accepted a key the block does not declare";
        expect(misspelled->error().message.contains("gian")) << misspelled->error().message;
        expect(eq(misspelled->error().where, std::string("RuntimeGraph::emplace")));
        expect(graph.blocks().empty()) << "a refused block stayed in the graph";
    };

    "a block's port names are read from its handle, also after its graph moved into a runtime"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        const auto   source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{16U}}});
        const auto   scale  = graph.emplace("qa::Scale", "scale");
        const auto   sink   = graph.emplace("qa::RecordingSink", "port-names");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));

        expect(scale->inputPortNames() == std::vector<std::string>{"in"});
        expect(scale->outputPortNames() == std::vector<std::string>{"out"});
        expect(source->inputPortNames().empty());
        expect(graph.connect(*source, source->outputPortNames().front(), *scale, scale->inputPortNames().front()).has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(scale->inputPortNames() == std::vector<std::string>{"in"}) << "the handle lost its port names when the graph moved";
        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("port-names").samples.size(), 16UZ));
    };

    // A block the caller built is indistinguishable from an emplaced one. A factory therefore keeps its own typed
    // pointer and passes the graph the erased one.
    "an added block behaves exactly as an emplaced one"_test = [] {
        registerTestBlocks();
        runTyped(typedChain("add-reference", 4096U, 3.0f));
        const Collected reference = takeCollected("add-reference");

        auto         scaleBlock = std::make_shared<BlockWrapper<Scale>>(property_map{{"gain", 3.0f}});
        Scale* const typedScale = static_cast<Scale*>(scaleBlock->raw());
        auto         sinkBlock  = std::make_shared<BlockWrapper<RecordingSink>>();

        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{4096U}}});
        auto         scale  = graph.add(std::shared_ptr<BlockModel>(scaleBlock), "scale");
        auto         sink   = graph.add(std::shared_ptr<BlockModel>(sinkBlock), "add-erased");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value())) << messageOf(scale);

        expect(eq(scale->name(), std::string("scale"))) << "add() must name the block before init() runs";
        expect(!scale->uniqueName().empty());
        expect(scale->typeName().contains("Scale")) << scale->typeName();

        // a staged value lands on the caller's own object when the run applies it
        expect(settings::heldValues(scale->get()).contains(convert_string_domain(std::string("gain"))));
        expect(scale->set(property_map{{"taps", std::vector<float>{2.0f}}}).has_value());
        expect(scale->set(property_map{{"label", std::string("adopted")}}).has_value());

        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());
        expect(graph.find(scale->uniqueName(), RuntimeGraph::Recursive::No).has_value());
        expect(eq(graph.blocks().size(), 3UZ));

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        expect(runtime->state() == Runtime::State::Stopped) << "the run must settle stopped";

        const Collected added = takeCollected("add-erased");
        expect(reference.samples == added.samples) << "an added block changed the stream";
        expect(sameTags(reference.tags, added.tags)) << "an added block changed the tag sequence";
        expect(eq(typedScale->settings.label.value, std::string("adopted")));
        expect(eq(typedScale->settings.gain.value, 3.0f));
    };

    "add refuses a null block"_test = [] {
        RuntimeGraph graph;
        const auto   added = graph.add(nullptr);
        expect(fatal(!added.has_value()));
        expect(added.error().message.contains("null")) << added.error().message;
    };

    "a collection input port is addressed element by element"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{1024U}}});
        auto         sum    = graph.emplace("qa::SumInputs", "sum", {{"n_inputs", gr::Size_t{2U}}});
        auto         sink   = graph.emplace("qa::RecordingSink", "collection");
        expect(fatal(source.has_value() && sum.has_value() && sink.has_value()));

        expect(sum->inputPortNames() == std::vector<std::string>{"in#0", "in#1"}) << "the listed names must be the ones connect accepts";

        // the base name of a collection resolves to nothing, here and when the graph starts alike
        const auto bare = graph.connect(*source, "out", *sum, "in");
        expect(fatal(!bare.has_value())) << "the base name of a collection must be refused at connect(), not at start()";
        expect(bare.error().message.contains("in#0")) << bare.error().message;

        expect(graph.connect(*source, "out", *sum, "in#0").has_value());
        expect(graph.connect(*source, "out", *sum, "in#1").has_value());
        expect(graph.connect(*sum, "out", *sink, "in").has_value());

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());

        const Collected collected = takeCollected("collection");
        expect(fatal(eq(collected.samples.size(), 1024UZ)));
        expect(eq(collected.samples.back(), 2.0f * 1023.0f)) << "both elements of the collection must have carried the stream";
    };

    "every writable member of every registered block is read and staged through a handle"_test = [] {
        registerTestBlocks();

        std::vector<std::string> skipped;
        for (const std::string& key : globalBlockRegistry().keys()) {
            RuntimeGraph graph;
            auto         handle = graph.emplace(key, "probe");
            if (!handle.has_value()) {
                skipped.push_back(key);
                continue;
            }

            const std::set<std::string> writable = handle->writableMembers();
            const property_map          active   = settings::heldValues(handle->get());
            expect(!writable.empty()) << key << " reports no writable members";

            for (const std::string& member : writable) {
                const auto value = active.find(convert_string_domain(member));
                expect(value != active.end()) << std::format("{}: writable member '{}' is not in get()", key, member);
                if (value == active.end()) {
                    continue;
                }
                const auto staged = handle->set(property_map{{convert_string_domain(member), value->second}}, settings::noWait);
                expect(staged.has_value()) << std::format("{}: writable member '{}' was refused: {}", key, member, messageOf(staged));
            }
        }
        expect(skipped.empty()) << std::format("registered but not constructible through the entry: {}", skipped);
    };

    "typed and erased graphs deliver identical samples and tags"_test = [] {
        registerTestBlocks();
        runTyped(typedChain("parity-typed", 4096U, 3.0f));
        const Collected fromTyped = takeCollected("parity-typed");

        auto runtime = erasedChain("parity-erased", 4096U, 3.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        const Collected fromErased = takeCollected("parity-erased");

        expect(eq(fromTyped.samples.size(), 4096UZ));
        expect(fromTyped.samples == fromErased.samples) << "sample streams differ";
        expect(!fromTyped.tags.empty()) << "the source must have tagged the stream";
        expect(sameTags(fromTyped.tags, fromErased.tags)) << "tag sequences differ";
    };

    "settings given to fromYaml replace the document's, and a name no block carries is an error"_test = [] {
        registerTestBlocks();
        constexpr std::string_view document = "blocks:\n  - id: qa::Scale\n    parameters:\n      name: scale\n      gain: 3.0\n      label: from-the-document\n";

        auto loaded = RuntimeGraph::fromYaml(nullptr, document, {{"scale", {{"gain", 5.0f}}}});
        expect(fatal(loaded.has_value())) << messageOf(loaded);
        const std::vector<BlockHandle> blocks = loaded->blocks();
        expect(fatal(eq(blocks.size(), 1UZ)));
        expect(blocks.front().get<float>("gain") == 5.0f);
        expect(blocks.front().get<std::string>("label") == std::string("from-the-document"));

        std::optional<std::expected<RuntimeGraph, RuntimeError>> unknownName;
        expect(nothrow([&] { unknownName.emplace(RuntimeGraph::fromYaml(nullptr, document, {{"scal", {{"gain", 5.0f}}}})); }));
        expect(fatal(unknownName.has_value() && !unknownName->has_value()));
        expect(unknownName->error().message.contains("block 'scal'")) << unknownName->error().message;
        expect(eq(unknownName->error().where, std::string("RuntimeGraph::fromYaml")));
    };

    "a document value a block refuses is an error that holds the block's refusal"_test = [] {
        registerTestBlocks();
        constexpr std::string_view                      document = "blocks:\n  - id: qa::SumInputs\n    parameters:\n      name: sum\n      n_inputs: 9\n";
        const std::expected<RuntimeGraph, RuntimeError> loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(!loaded.has_value())) << "a value outside the limits loaded";
        expect(isUniqueEntry(loaded.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << loaded.error().message;
        expect(loaded.error().message.contains("block 'sum'")) << loaded.error().message;

        constexpr std::string_view                      unknownType = "blocks:\n  - id: qa::NoSuchBlock\n    parameters:\n      name: nope\n";
        const std::expected<RuntimeGraph, RuntimeError> unknown     = RuntimeGraph::fromYaml(nullptr, unknownType);
        expect(fatal(!unknown.has_value()));
        expect(unknown.error().rejected.empty()) << "an error that no setting caused holds no refusal";
    };

    "every key a block or a scheduler does not declare is an entry of one refusal, whose message names each"_test = [] {
        registerTestBlocks();
        const auto namesBoth = [](const RuntimeError& error) {
            const auto entryOf = [&error](std::string_view key) { return std::ranges::count_if(error.rejected, [key](const gr::settings::Rejection& entry) { return entry.key.ends_with(std::format(".{}", key)) && entry.reason == "unknown setting"; }); };
            return error.rejected.size() == 2UZ && entryOf("absent_a") == 1 && entryOf("absent_b") == 1 && error.message.contains("'absent_a'") && error.message.contains("'absent_b'");
        };
        constexpr std::string_view                      document = "blocks:\n  - id: qa::SumInputs\n    parameters:\n      name: sum\n      absent_a: 1\n      absent_b: 2\n";
        const std::expected<RuntimeGraph, RuntimeError> loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(!loaded.has_value())) << "a document with keys the block does not declare loaded";
        expect(namesBoth(loaded.error())) << loaded.error().message;

        const std::expected<Runtime, RuntimeError> created = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, {{"absent_a", gr::Size_t{1U}}, {"absent_b", gr::Size_t{2U}}});
        expect(fatal(!created.has_value())) << "create() took keys the scheduler does not declare";
        expect(namesBoth(created.error())) << created.error().message;
    };

    "a value a block or a scheduler refuses is an error that holds the refusal on every path that builds one"_test = [] {
        registerTestBlocks();
        {
            RuntimeGraph                                   graph;
            const std::expected<BlockHandle, RuntimeError> emplaced = graph.emplace("qa::SumInputs", "sum", {{"n_inputs", gr::Size_t{9U}}});
            expect(fatal(!emplaced.has_value())) << "emplace() took a value outside the limits";
            expect(isUniqueEntry(emplaced.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << emplaced.error().message;

            const auto                                     block = std::make_shared<BlockWrapper<SumInputs>>(property_map{{"n_inputs", gr::Size_t{9U}}});
            const std::expected<BlockHandle, RuntimeError> added = graph.add(block, "sum");
            expect(fatal(!added.has_value())) << "add() took a value outside the limits";
            expect(added.error().rejected == gr::settings::Rejected{{.key = std::format("{}.n_inputs", block->uniqueName()), .reason = "out of range [1, 8]: 9"}}) << added.error().message;
        }
        const std::expected<Runtime, RuntimeError> undeclared = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, {{"name", std::string("sched")}, {"no_such_key", gr::Size_t{1U}}});
        expect(fatal(!undeclared.has_value())) << "create() took a key the scheduler does not declare";
        expect(isUniqueEntry(undeclared.error().rejected, gr::meta::type_name<gr::scheduler::Simple<>>(), "no_such_key", "unknown setting")) << undeclared.error().message;

        const std::expected<Runtime, RuntimeError> refused = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, {{"name", std::string("sched")}, {"process_stream_to_message_ratio", gr::Size_t{0U}}});
        expect(fatal(!refused.has_value())) << "create() took a value outside the scheduler's limits";
        expect(isUniqueEntry(refused.error().rejected, gr::meta::type_name<gr::scheduler::Simple<>>(), "process_stream_to_message_ratio", "out of range [1, inf): 0")) << refused.error().message;
    };

    "a value refused in a block definition is an error that holds the refusal"_test = [] {
        registerTestBlocks();
        const LevelRecipeRoot root;
        auto                  loader = std::make_shared<PluginLoader>(globalBlockRegistry(), globalSchedulerRegistry(), std::vector<std::string>{root.path.string()});

        constexpr std::string_view                      innerDocument = "blocks:\n  - id: qa::CountRecipe\n    parameters:\n      name: counts\n      count: !!uint32 9\n";
        const std::expected<RuntimeGraph, RuntimeError> inner         = RuntimeGraph::fromYaml(loader, innerDocument);
        expect(fatal(!inner.has_value())) << "an inner block took a value outside its limits";
        expect(isUniqueEntry(inner.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << inner.error().message;
        expect(inner.error().message.contains("inner_sum")) << inner.error().message;

        constexpr std::string_view                      remainingDocument = "blocks:\n  - id: qa::CountRecipe\n    parameters:\n      name: counts\n      count: !!uint32 2\n      compute_domain: 7.0\n";
        const std::expected<RuntimeGraph, RuntimeError> remaining         = RuntimeGraph::fromYaml(loader, remainingDocument);
        expect(fatal(!remaining.has_value())) << "the definition took a setting of the wrong type";
        expect(fatal(eq(remaining.error().rejected.size(), 1UZ))) << remaining.error().message;
        expect(isUniqueEntry(remaining.error().rejected, gr::meta::type_name<gr::Graph>(), "compute_domain", remaining.error().rejected.front().reason)) << remaining.error().message;

        auto graph = recipeGraph(root);
        expect(fatal(graph.has_value())) << messageOf(graph);
        const std::expected<BlockHandle, RuntimeError> emplaced = graph->emplace("qa::CountRecipe", "counts", {{"count", gr::Size_t{9U}}});
        expect(fatal(!emplaced.has_value())) << "emplace() built a definition whose inner block refused its value";
        expect(isUniqueEntry(emplaced.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << emplaced.error().message;
    };

    "an entry refused inside a subgraph names the inner block by its unique name"_test = [] {
        registerTestBlocks();
        constexpr std::string_view                      document = "blocks:\n  - id: SUBGRAPH\n    parameters:\n      name: a\n    graph:\n      blocks:\n"
                                                                   "        - id: qa::SumInputs\n          parameters:\n            name: g\n            n_inputs: 2\n"
                                                                   "  - id: SUBGRAPH\n    parameters:\n      name: b\n    graph:\n      blocks:\n"
                                                                   "        - id: qa::SumInputs\n          parameters:\n            name: g\n            n_inputs: 9\n";
        const std::expected<RuntimeGraph, RuntimeError> loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(!loaded.has_value())) << "an inner block took a value outside its limits";
        expect(isUniqueEntry(loaded.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << loaded.error().message;
    };

    "a value refused under a scheduler nested in a subgraph is an error that holds its entry"_test = [] {
        registerTestBlocks();
        const std::string                               document = std::format("blocks:\n  - id: SUBGRAPH\n    parameters:\n      name: a\n    graph:\n      blocks:\n"
                                                                                                             "        - id: SUBGRAPH\n          parameters:\n            name: s\n          scheduler:\n            id: {}\n"
                                                                                                             "          graph:\n            blocks:\n              - id: qa::SumInputs\n                parameters:\n                  name: g\n                  n_inputs: 9\n",
                                          Runtime::kDefaultScheduler);
        const std::expected<RuntimeGraph, RuntimeError> loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(!loaded.has_value())) << "a block under a nested scheduler took a value outside its limits";
        expect(isUniqueEntry(loaded.error().rejected, gr::meta::type_name<SumInputs>(), "n_inputs", "out of range [1, 8]: 9")) << loaded.error().message;
    };

    "a document the reader refuses is an error, never an exception"_test = [] {
        registerTestBlocks();
        using Loaded = std::expected<RuntimeGraph, RuntimeError>;

        // the quote on the fourth line never closes
        constexpr std::string_view malformed = "blocks:\n  - id: qa::Scale\n    parameters:\n      name: \"scale\n";
        std::optional<Loaded>      fromMalformed;
        expect(nothrow([&] { fromMalformed.emplace(RuntimeGraph::fromYaml(nullptr, malformed)); }));
        expect(fatal(fromMalformed.has_value() && !fromMalformed->has_value()));
        const auto parsed = pmt::yaml::deserialize(malformed);
        expect(fatal(!parsed.has_value()));
        const RuntimeError& parseError = fromMalformed->error();
        expect(parseError.message.starts_with(std::format("line {}, column {}: ", parsed.error().line, parsed.error().column))) << parseError.message;
        expect(parseError.message.contains(parsed.error().message)) << parseError.message;
        expect(eq(parseError.where, std::string("RuntimeGraph::fromYaml")));

        constexpr std::string_view unknownType = "blocks:\n  - id: qa::NoSuchBlock\n    parameters:\n      name: nope\n";
        std::optional<Loaded>      fromUnknownType;
        expect(nothrow([&] { fromUnknownType.emplace(RuntimeGraph::fromYaml(nullptr, unknownType)); }));
        expect(fatal(fromUnknownType.has_value() && !fromUnknownType->has_value()));
        expect(fromUnknownType->error().message.contains("qa::NoSuchBlock")) << fromUnknownType->error().message;
        expect(eq(fromUnknownType->error().where, std::string("RuntimeGraph::fromYaml")));
    };

    "the scheduler's own settings are read through its handle, which outlives the runtime"_test = [] {
        registerTestBlocks();
        const auto timeoutOf = [](const BlockHandle& scheduler) {
            const std::expected<gr::Size_t, settings::Rejected> value = scheduler.get<gr::Size_t>("timeout_ms");
            return value.has_value() ? std::optional<gr::Size_t>(*value) : std::nullopt;
        };

        auto withDefaults = Runtime::create(RuntimeGraph{});
        expect(fatal(withDefaults.has_value())) << messageOf(withDefaults);
        const std::optional<gr::Size_t> defaultTimeout = timeoutOf(withDefaults->scheduler());
        expect(fatal(defaultTimeout.has_value())) << "the scheduler handle reports no timeout_ms";

        const gr::Size_t chosenTimeout = *defaultTimeout + 23U;
        auto             runtime       = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, {{"timeout_ms", chosenTimeout}});
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(timeoutOf(runtime->scheduler()) == chosenTimeout) << "the handle reports the timeout the scheduler was created with";

        BlockHandle outliving;
        {
            Runtime moved = std::move(*runtime);
            expect(!runtime->scheduler().valid()) << "a moved-from Runtime has a scheduler";
            outliving = moved.scheduler();
        }
        expect(fatal(outliving.valid())) << "a scheduler handle does not outlive its Runtime";
        expect(timeoutOf(outliving) == chosenTimeout) << "a scheduler handle reads other settings after its Runtime is destroyed";
    };

    "find() takes a unique name or a name, and refuses a name two blocks share"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         scale  = graph.emplace("qa::Scale", "gain-stage");
        auto         first  = graph.emplace("qa::RecordingSink", "twin");
        auto         second = graph.emplace("qa::RecordingSink", "twin");
        expect(fatal(scale.has_value() && first.has_value() && second.has_value()));

        const auto byName = graph.find("gain-stage");
        expect(fatal(byName.has_value())) << "a name one block carries is not found";
        expect(eq(byName->uniqueName(), scale->uniqueName()));
        const auto byUniqueName = graph.find(second->uniqueName());
        expect(byUniqueName.has_value() && byUniqueName->uniqueName() == second->uniqueName()) << "a unique name does not find its block among blocks sharing a name";

        const auto shared = graph.find("twin");
        expect(fatal(!shared.has_value())) << "a name two blocks share found one of them";
        expect(shared.error().message.contains("'twin'")) << shared.error().message;
        const auto absent = graph.find("absent");
        expect(fatal(!absent.has_value())) << "a name no block carries found a block";
        expect(absent.error().message.contains("'absent'")) << absent.error().message;
    };

    "find() takes the unique_name a document gives a block"_test = [] {
        registerTestBlocks();
        constexpr std::string_view document = "blocks:\n"
                                              "  - id: qa::Scale\n    unique_name: left\n    parameters:\n      name: twin\n"
                                              "  - id: qa::Scale\n    unique_name: right\n    parameters:\n      name: twin\n";
        auto                       loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);

        const auto left  = loaded->find("left");
        const auto right = loaded->find("right");
        expect(fatal(left.has_value() && right.has_value())) << "a document's unique_name does not find its block";
        expect(left->uniqueName() != right->uniqueName()) << "two document names found one block";
        expect(eq(left->name(), std::string("twin")));
        expect(!loaded->find("twin").has_value()) << "a name two blocks share found one of them";
    };

    "blocks() without an argument lists the blocks of a nested graph, whose scheduler comes from a document"_test = [] {
        registerTestBlocks();
        const std::string document = std::format("blocks:\n  - id: SUBGRAPH\n    parameters:\n      name: group\n    scheduler:\n      id: {}\n"
                                                 "    graph:\n      blocks:\n        - id: qa::Scale\n          parameters:\n            name: inner\n",
            Runtime::kDefaultScheduler);
        auto              loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);

        const std::vector<BlockHandle> topLevel = loaded->blocks(RuntimeGraph::Recursive::No);
        expect(fatal(eq(topLevel.size(), 1UZ))) << "the document's top level holds one block";
        expect(eq(topLevel.front().name(), std::string("group")));

        const std::vector<BlockHandle> all = loaded->blocks();
        expect(eq(all.size(), topLevel.size() + 1UZ)) << "blocks() without an argument left out the nested block";
        expect(std::ranges::any_of(all, [](const BlockHandle& block) { return block.name() == "inner"; })) << "the nested block is not listed";
        expect(loaded->find("inner").has_value()) << "find() does not reach the nested block";
    };

    "name() returns a copy, and a rename the run applies is read after it"_test = [] {
        static_assert(std::same_as<decltype(std::declval<const BlockHandle&>().name()), std::string>);
        static_assert(std::same_as<decltype(std::declval<const BlockHandle&>().uniqueName()), std::string>);
        static_assert(std::same_as<decltype(std::declval<const BlockHandle&>().typeName()), std::string>);
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{16U}}});
        auto         scale  = graph.emplace("qa::Scale", "before");
        auto         sink   = graph.emplace("qa::RecordingSink", "renamed");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        const auto nameBefore = scale->name();
        expect(fatal(scale->set({{"name", std::string("after")}}).has_value()));
        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        std::ignore = takeCollected("renamed");

        expect(eq(scale->name(), std::string("after"))) << "the run did not apply the staged name";
        expect(eq(nameBefore, std::string("before"))) << "a name read before the rename changed with the block";
    };

    "get() after a run reads the value a block wrote while it ran"_test = [] {
        registerTestBlocks();
        static constexpr gr::Size_t kSamples = 1000U;
        const auto                  tallyRun = [](std::string_view tallyName) {
            RuntimeGraph graph;
            auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", kSamples}});
            auto         tally  = graph.emplace("qa::TallySink", tallyName);
            expect(fatal(source.has_value() && tally.has_value()));
            expect(graph.connect(*source, "out", *tally, "in").has_value());
            expect(tally->get<gr::Size_t>("n_consumed") == gr::Size_t{0U});
            auto runtime = Runtime::create(std::move(graph));
            expect(fatal(runtime.has_value())) << messageOf(runtime);
            return std::pair{std::move(*runtime), *tally};
        };

        auto [foreground, foregroundTally]          = tallyRun("tally-foreground");
        const std::expected<void, RuntimeError> ran = foreground.runAndWait();
        expect(fatal(ran.has_value())) << messageOf(ran);
        expect(foregroundTally.get<gr::Size_t>("n_consumed") == kSamples) << "runAndWait() returned before the settings held the count the block wrote";

        auto [background, backgroundTally] = tallyRun("tally-background");
        expect(fatal(background.start().has_value()));
        expect(fatal(background.waitFor(std::chrono::seconds(10)))) << "the finite run did not end";
        expect(backgroundTally.get<gr::Size_t>("n_consumed") == kSamples) << "the run's end did not refresh the settings";
    };
};

const boost::ut::suite<"background run"> backgroundRunTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;
    using namespace std::chrono_literals;

    "a finite graph started in the background ends by itself, and its result is success"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("background-finite", 1024U, 2.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        const std::expected<gr::settings::Values, gr::settings::Rejected> started = runtime->start();
        expect(fatal(started.has_value())) << (started ? std::string{} : gr::settings::describeRejected(started.error()));
        expect(fatal(runtime->waitFor(10s))) << "the finite run did not end";
        const std::expected<void, RuntimeError> result = runtime->result();
        expect(result.has_value()) << messageOf(result);
        expect(runtime->state() == Runtime::State::Stopped) << "a run that ended by itself settles stopped";
        expect(eq(takeCollected("background-finite").samples.size(), 1024UZ));
    };

    "start() returns its refusal as an expected error"_test = [] {
        static_assert(std::same_as<decltype(std::declval<Runtime&>().start()), std::expected<gr::settings::Values, gr::settings::Rejected>>);
        registerTestBlocks();
        auto runtime = endlessChain("start-refused");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));

        const std::expected<gr::settings::Values, gr::settings::Rejected> second = runtime->start();
        expect(fatal(!second.has_value())) << "a second start() during the run was accepted";
        expect(fatal(eq(second.error().size(), 1UZ)));
        expect(second.error().front().reason.contains("a run is in progress")) << second.error().front().reason;
        runtime->stop();
    };

    "start() returns once the scheduler runs"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("start-running");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        for (std::size_t run = 0UZ; run < 3UZ; ++run) {
            expect(fatal(runtime->start().has_value()));
            expect(runtime->state() == Runtime::State::Running) << std::format("run {}: start() returned before the scheduler was running", run);
            runtime->stop();
        }
    };

    auto latchedRuntime = [](std::string_view sinkName) {
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::LatchedStartSource", "latched");
        auto         sink   = graph.emplace("qa::CountingSink", sinkName);
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        return Runtime::create(std::move(graph));
    };

    "a stop asked while a block's start hook runs leaves the graph stopped, start() returns the refusal and the result is success"_test = [&latchedRuntime] {
        registerTestBlocks();
        auto runtime = latchedRuntime("stop-during-start");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        std::thread                                                       stopper = stopDuringStart(*runtime);
        const std::expected<gr::settings::Values, gr::settings::Rejected> started = runtime->start();
        stopper.join();
        expect(fatal(!started.has_value())) << "a start that a stop ended before the graph ran returned values";
        expect(fatal(eq(started.error().size(), 1UZ))) << gr::settings::describeRejected(started.error());
        expect(eq(started.error().front().reason, std::string("stopped during the start")));
        expect(fatal(runtime->waitFor(10s))) << "the stopped run did not end";
        const std::expected<void, RuntimeError> result = runtime->result();
        expect(result.has_value()) << "a stop during the start failed the run: " << messageOf(result);
        expect(runtime->state() == Runtime::State::Stopped) << "a stop during the start must leave the scheduler stopped, not in error";
        expect(eq(countedSize("stop-during-start"), 0UZ)) << "a sample flowed after the stop";
    };

    "a key a start hook fails is a failed value of start(), named by its block, and the graph runs"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         capped = graph.emplace("qa::GainCappedAtStart", "capped", {{"gain", 30.f}});
        expect(fatal(capped.has_value()));
        const std::string key     = std::format("{}.gain", capped->uniqueName());
        auto              runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        const std::expected<gr::settings::Values, gr::settings::Rejected> started = runtime->start();
        expect(fatal(started.has_value())) << (started ? std::string{} : gr::settings::describeRejected(started.error()));
        expect(fatal(started->contains(key))) << std::format("start() returned no entry {}", key);
        expect(started->at(key).state == gr::settings::Value::State::failed);
        expect(started->at(key).reason.contains("at most")) << started->at(key).reason;
        expect(runtime->state() == Runtime::State::Running) << "a key failed at the start stopped the graph";
        runtime->stop();
    };

    "start() returns the values of the blocks of a nested scheduler"_test = [] {
        registerTestBlocks();
        const std::string document = std::format("blocks:\n  - id: SUBGRAPH\n    parameters:\n      name: group\n    scheduler:\n      id: {}\n"
                                                 "    graph:\n      blocks:\n        - id: qa::GainCappedAtStart\n          parameters:\n            name: inner\n            gain: 30.0\n",
            Runtime::kDefaultScheduler);
        auto              loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);
        const auto inner = loaded->find("inner");
        expect(fatal(inner.has_value()));
        const std::string key     = std::format("{}.gain", inner->uniqueName());
        auto              runtime = Runtime::create(std::move(*loaded));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        const std::expected<gr::settings::Values, gr::settings::Rejected> started = runtime->start();
        expect(fatal(started.has_value())) << (started ? std::string{} : gr::settings::describeRejected(started.error()));
        expect(fatal(started->contains(key))) << std::format("start() returned no entry {} for the nested block", key);
        expect(started->at(key).state == gr::settings::Value::State::failed);
        runtime->stop();
    };

    "a start that a block that is not ready refused returns its entries as <unique name>.<key>, from start() and from runAndWait()"_test = [] {
        constexpr std::string_view reason = "default out of range [1, 1e+07]: 0";
        std::string                unsetName;
        auto                       background = rateUnsetChain("not-ready-background", unsetName);
        expect(fatal(background.has_value())) << messageOf(background);
        const std::expected<gr::settings::Values, gr::settings::Rejected> started = background->start();
        expect(fatal(!started.has_value())) << "a graph started with a block that is not ready";
        expect(fatal(background->waitFor(10s))) << "the refused run did not end";
        const gr::settings::Rejected entries{{.key = std::format("{}.sample_rate", unsetName), .reason = std::string(reason)}};
        expect(started.error() == entries) << gr::settings::describeRejected(started.error());
        const std::expected<void, RuntimeError> result = background->result();
        expect(fatal(!result.has_value())) << "a refused start reported success";
        expect(result.error().rejected == entries) << gr::settings::describeRejected(result.error().rejected);

        auto foreground = rateUnsetChain("not-ready-foreground", unsetName);
        expect(fatal(foreground.has_value())) << messageOf(foreground);
        const std::expected<void, RuntimeError> ran = foreground->runAndWait();
        expect(fatal(!ran.has_value())) << "a graph ran with a block that is not ready";
        expect(ran.error().rejected == gr::settings::Rejected{{.key = std::format("{}.sample_rate", unsetName), .reason = std::string(reason)}}) << gr::settings::describeRejected(ran.error().rejected);
        expect(ran.error().message.contains(std::format("block '{}': start refused: ", unsetName))) << ran.error().message;
        std::ignore = takeCollected("not-ready-background");
        std::ignore = takeCollected("not-ready-foreground");
    };

    "a start's refusal is one entry naming the scheduler with the error of the start"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::FailingStartSource", "failing");
        auto         sink   = graph.emplace("qa::RecordingSink", "start-refusal");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(fatal(graph.connect(*source, "out", *sink, "in").has_value()));
        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        const std::expected<gr::settings::Values, gr::settings::Rejected> started = runtime->start();
        expect(fatal(!started.has_value())) << "a start that left the graph not running returned values";
        expect(fatal(runtime->waitFor(10s))) << "the failing run did not end";
        runtime->stop();
        std::ignore = takeCollected("start-refusal");
        expect(fatal(eq(started.error().size(), 1UZ))) << gr::settings::describeRejected(started.error());
        expect(eq(started.error().front().key, runtime->scheduler().uniqueName()));
        expect(started.error().front().reason.contains("the source refused to start")) << started.error().front().reason;
    };

    "a failed run's result carries the block's error"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::FailingStartSource", "failing");
        auto         sink   = graph.emplace("qa::RecordingSink", "background-failed");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        const std::string sourceName(source->uniqueName());
        auto              runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        const std::expected<gr::settings::Values, gr::settings::Rejected> started = runtime->start();
        expect(fatal(!started.has_value())) << "a start that left the graph not running returned values";
        expect(std::ranges::any_of(started.error(), [](const gr::settings::Rejection& entry) { return entry.reason.contains("the source refused to start"); })) << gr::settings::describeRejected(started.error());
        expect(fatal(runtime->waitFor(10s))) << "the failing run did not end";
        const std::expected<void, RuntimeError> result = runtime->result();
        expect(fatal(!result.has_value())) << "a run whose block could not start reported success";
        expect(result.error().message.contains("the source refused to start")) << result.error().message;
        expect(result.error().message.contains(sourceName)) << result.error().message;
        expect(runtime->state() == Runtime::State::Error);
        runtime->stop();
        expect(runtime->state() == Runtime::State::Error) << "a stop after the failed run changed the state";
        expect(eq(takeCollected("background-failed").samples.size(), 0UZ));
    };

    "a stop before any run leaves the next run whole"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("stopped-first", 1024U, 1.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        runtime->stop();
        expect(runtime->state() == Runtime::State::Idle) << "a stop without a run changed the state";
        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("stopped-first").samples.size(), 1024UZ)) << "the run after a stop without a run delivered less than the stream";
    };

    "a second stop and a stop after the run ended leave the scheduler stopped"_test = [] {
        registerTestBlocks();
        auto endless = endlessChain("stopped-endless");
        expect(fatal(endless.has_value())) << messageOf(endless);
        expect(fatal(endless->start().has_value()));
        expect(gt(awaitCountAbove("stopped-endless", 0UZ), 0UZ)) << "the endless run delivered nothing";
        endless->stop();
        expect(endless->waitFor(0ns)) << "stop() returned before the run ended";
        expect(endless->state() == Runtime::State::Stopped);
        endless->stop();
        expect(endless->state() == Runtime::State::Stopped) << "a second stop changed the state";
        expect(endless->result().has_value()) << "a stopped run is a successful run";

        auto foreground = erasedChain("stopped-foreground", 256U, 1.0f);
        expect(fatal(foreground.has_value())) << messageOf(foreground);
        expect(foreground->runAndWait().has_value());
        foreground->stop();
        expect(foreground->state() == Runtime::State::Stopped) << "a stop after runAndWait() returned changed the state";
        std::ignore = takeCollected("stopped-foreground");
    };

    "a run after a stop runs the graph again"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("run-again");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("run-again", 0UZ), 0UZ)) << "the first run delivered nothing";
        runtime->stop();
        const std::size_t nFirst = countedSize("run-again");
        expect(fatal(runtime->start().has_value())) << "a start after a stop was refused";
        expect(gt(awaitCountAbove("run-again", nFirst), nFirst)) << "the second run delivered nothing";
        runtime->stop();
        expect(runtime->state() == Runtime::State::Stopped);
        expect(runtime->result().has_value());
    };

    "a start or a foreground run while a run is in progress is refused"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("in-progress");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("in-progress", 0UZ), 0UZ)) << "the run delivered nothing";

        const std::expected<void, RuntimeError> foreground = runtime->runAndWait();
        expect(fatal(!foreground.has_value())) << "runAndWait() during the run was accepted";
        expect(foreground.error().message.contains("a run is in progress")) << foreground.error().message;
        expect(!runtime->waitFor(0ns)) << "a refused run ended the run in progress";
        expect(!runtime->result().has_value()) << "result() reported a run in progress as ended";

        runtime->stop();
        expect(runtime->result().has_value()) << "the refusal changed the result of the run it did not start";
    };

    "a timed wait returns false while the run goes on and true once it is stopped"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("timed-wait");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));

        constexpr std::chrono::milliseconds kShortWait{20};
        const auto                          beforeShortWait = std::chrono::steady_clock::now();
        expect(!runtime->waitFor(kShortWait)) << "an endless run read as ended";
        expect(std::chrono::steady_clock::now() - beforeShortWait >= kShortWait) << "the timed wait returned before its timeout";

        constexpr std::chrono::seconds kLongWait{10};
        std::thread                    stopper([&runtime] { runtime->stop(); });
        const auto                     beforeLongWait = std::chrono::steady_clock::now();
        const bool                     ended          = runtime->waitFor(kLongWait);
        const auto                     waited         = std::chrono::steady_clock::now() - beforeLongWait;
        stopper.join();
        expect(ended) << "the wait timed out although another thread stopped the run";
        expect(waited < kLongWait) << "the wait did not return when the run ended";
        expect(runtime->waitFor(0ms)) << "a wait after the run ended returned false";
    };

    "a wait and a stop at the largest timeout wait for the end of the run"_test = [] {
        registerTestBlocks();
        constexpr std::chrono::nanoseconds kForever = std::chrono::nanoseconds::max();
        auto                               runtime  = endlessChain("largest-timeout");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->waitFor(kForever)) << "a wait without a run returned false";

        expect(fatal(runtime->start().has_value()));
        std::thread stopper([&runtime] {
            std::ignore = awaitCountAbove("largest-timeout", 0UZ);
            runtime->stop();
        });
        const bool  ended = runtime->waitFor(kForever);
        stopper.join();
        expect(ended) << "a wait at the largest timeout returned before the run ended";

        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("largest-timeout", countedSize("largest-timeout")), 0UZ));
        expect(runtime->stopFor(kForever)) << "a stop at the largest timeout returned before the run ended";
        expect(runtime->waitFor(0ns));
    };

    "a runtime destroyed during a run stops the run and joins its thread"_test = [] {
        registerTestBlocks();
        std::optional<Runtime> runtime;
        {
            auto created = endlessChain("destroyed");
            expect(fatal(created.has_value())) << messageOf(created);
            runtime.emplace(std::move(*created));
        }
        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("destroyed", 0UZ), 0UZ)) << "the run delivered nothing";
        runtime.reset(); // a joinable thread destroyed unjoined terminates the process, and an unstopped run never ends
    };

    "a timed stop of an endless graph ends it and returns true"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("timed-stop");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(gt(awaitCountAbove("timed-stop", 0UZ), 0UZ)) << "the endless run delivered nothing";
        expect(runtime->stopFor(10s)) << "a timed stop did not end an endless run";
        expect(runtime->waitFor(0ns)) << "stopFor() returned true before the run ended";
        expect(runtime->state() == Runtime::State::Stopped);
        expect(runtime->result().has_value()) << "a stopped run is a successful run";
    };

    "a timed stop without a run returns true and changes nothing"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("no-run", 1024U, 1.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->stopFor(0ns)) << "a timed stop before any run returned false";
        expect(runtime->state() == Runtime::State::Idle) << "a timed stop without a run changed the state";
        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("no-run").samples.size(), 1024UZ)) << "the run after a timed stop without a run delivered less than the stream";
        expect(runtime->stopFor(0ns)) << "a timed stop after the run ended returned false";
        expect(runtime->state() == Runtime::State::Stopped) << "a timed stop after the run ended changed the state";
    };

    "a stop held in a block's stop() past the timeout returns false, and a later call waits for the same stop"_test = [] {
        registerTestBlocks();
        closeStopGate();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::EndlessSource", "source");
        auto         sink   = graph.add(std::make_shared<BlockWrapper<GatedStopSink>>(), "gated");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(fatal(gt(awaitCountAbove("gated", 0UZ), 0UZ))) << "the gated sink consumed nothing, and its stop() would not run";

        constexpr std::chrono::milliseconds kTimeout{20};
        expect(!runtime->stopFor(kTimeout)) << "a stop held in a block's stop() read as ended";
        expect(eq(awaitHeldStops(1UZ), 1UZ)) << "the stop did not reach the block";
        const auto beforeLaterCall = std::chrono::steady_clock::now();
        expect(!runtime->stopFor(kTimeout)) << "a later call read the held stop as ended";
        expect(std::chrono::steady_clock::now() - beforeLaterCall < 5s) << "a later call waited for the held stop() past its own timeout";
        expect(!runtime->waitFor(0ns)) << "the run ended while its block was inside stop()";

        openStopGate();
        expect(runtime->stopFor(10s)) << "the run did not end once the block's stop() returned";
        expect(eq(awaitHeldStops(1UZ), 1UZ)) << "the block's stop() ran more than once";
        expect(runtime->state() == Runtime::State::Stopped);
        expect(runtime->result().has_value()) << "a stopped run is a successful run";
    };
};

const boost::ut::suite<"events and send"> eventTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "the endpoint names are the framework's"_test = [] {
        expect(eq(Runtime::kSettingsEndpoint, std::string_view(block::property::kSetting)));
        expect(eq(Runtime::kGraphGRCEndpoint, std::string_view(gr::scheduler::property::kGraphGRC)));
    };

    "the scheduler answers a Get on the graph endpoint with the running graph as a document"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("graph-document", 256U, 1.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        expect(runtime->send(RuntimeCommand::Get, "", Runtime::kGraphGRCEndpoint).has_value());
        expect(runtime->runAndWait().has_value());
        std::ignore = takeCollected("graph-document");

        const std::vector<RuntimeEvent> events = runtime->pollEvents();
        const auto                      reply  = std::ranges::find_if(events, [](const RuntimeEvent& event) { return event.endpoint == Runtime::kGraphGRCEndpoint; });
        expect(fatal(reply != events.end())) << "the scheduler did not answer on the graph endpoint";
        expect(!reply->isError) << reply->text;
        const auto document = reply->data.find(convert_string_domain(std::string("value")));
        expect(fatal(document != reply->data.end())) << "the reply carried no graph document";
        expect(document->second.value_or(std::string_view{}).contains("qa::Scale")) << "the document does not name the graph's block type";
    };

    // a reply is told from a notification by its command and matched to its request by its id
    "an event carries its message's command and request id"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::EndlessSource", "source");
        auto         scale  = graph.emplace("qa::Scale", "scale");
        auto         sink   = graph.emplace("qa::CountingSink", "event-ids");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        // the scheduler takes the lifecycle endpoint's messages itself; the requests queued before the run are handled
        // by its first sweeps, and the stop notifies the subscription of the states it passes
        const std::string lifecycle(block::property::kLifeCycleState);
        expect(runtime->send(RuntimeCommand::Get, "", lifecycle, {}, "get-1").has_value());
        expect(runtime->send(RuntimeCommand::Subscribe, "", lifecycle, {}, "subscribe-2").has_value());
        expect(runtime->send(RuntimeCommand::Get, "", lifecycle).has_value());
        const property_map absentEdge{{std::pmr::string(serialization_fields::EDGE_SOURCE_BLOCK), std::string("qa_no_such_block")}, {std::pmr::string(serialization_fields::EDGE_SOURCE_PORT), std::string("out")}};
        expect(runtime->send(RuntimeCommand::Set, "", gr::scheduler::property::kRemoveEdge, absentEdge, "remove-3").has_value());
        expect(fatal(runtime->start().has_value()));

        std::vector<RuntimeEvent> events;
        const auto                fromLifecycle = [&events, &lifecycle](RuntimeCommand command, std::string_view id) {
            std::vector<RuntimeEvent> matching;
            std::ranges::copy_if(events, std::back_inserter(matching), [&](const RuntimeEvent& event) { return event.endpoint == lifecycle && event.command == command && event.clientRequestID == id; });
            return matching;
        };
        for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10); fromLifecycle(RuntimeCommand::Final, "").empty() && std::chrono::steady_clock::now() < deadline;) {
            std::ranges::move(runtime->pollEvents(), std::back_inserter(events));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        runtime->stop();
        std::ranges::move(runtime->pollEvents(), std::back_inserter(events));
        expect(!fromLifecycle(RuntimeCommand::Notify, "subscribe-2").empty()) << "a Notify carries the subscription's id";

        const std::vector<RuntimeEvent> replies = fromLifecycle(RuntimeCommand::Final, "get-1");
        expect(fatal(eq(replies.size(), 1UZ))) << "a Get with an id is answered exactly once, by a Final carrying that id";
        expect(!replies.front().isError) << replies.front().text;
        expect(replies.front().data.contains("state")) << "the reply holds the scheduler's state";
        expect(fromLifecycle(RuntimeCommand::Final, "subscribe-2").empty()) << "a Subscribe got a reply";
        expect(eq(fromLifecycle(RuntimeCommand::Final, "").size(), 1UZ)) << "the reply to a Get sent without an id carries an empty id";

        const auto refused = std::ranges::find_if(events, [](const RuntimeEvent& event) { return event.isError && event.clientRequestID == "remove-3"; });
        expect(fatal(refused != events.end())) << "an error reply carries the id of its request";
        expect(refused->command == RuntimeCommand::Final) << "an error reply is a Final";
    };

    "an error event carries the block's message, and the source location apart from it"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::ReportingSource", "reporting");
        auto         sink   = graph.emplace("qa::RecordingSink", "error-event");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        const std::string sourceName(source->uniqueName());
        auto              runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        std::ignore = runtime->runAndWait();

        const std::vector<RuntimeEvent> events   = runtime->pollEvents();
        const auto                      reported = std::ranges::find_if(events, [&sourceName](const RuntimeEvent& event) { return event.isError && event.source == sourceName; });
        expect(fatal(reported != events.end())) << "the block's error reached no event";
        expect(eq(reported->text, std::string("the source reports a fault")));
        expect(eq(reported->endpoint, std::string("processBulk")));
        expect(!reported->where.empty()) << "the event carries no source location";
        expect(gt(reported->time, 0ULL)) << "the event carries no time";
        std::ignore = takeCollected("error-event");
    };

    "pollEvents() without a count takes every pending event, and with one takes at most that many"_test = [] {
        registerTestBlocks();
        constexpr std::size_t kRequests = 200UZ;
        RuntimeGraph          graph;
        auto                  source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{1U << 20U}}, {"tag_every", gr::Size_t{0U}}});
        auto                  sink   = graph.emplace("qa::RecordingSink", "all-pending");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        const std::string sinkName(sink->uniqueName());
        auto              runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        for (std::size_t request = 0UZ; request < kRequests; ++request) {
            expect(fatal(runtime->send(RuntimeCommand::Set, sinkName, block::property::kEcho, {}, std::format("poll-{}", request)).has_value()));
        }
        expect(runtime->runAndWait().has_value());
        std::ignore = takeCollected("all-pending");

        const auto                      isReply = [](const RuntimeEvent& event) { return event.command == RuntimeCommand::Final && event.clientRequestID.starts_with("poll-"); };
        const std::vector<RuntimeEvent> first   = runtime->pollEvents(1UZ);
        expect(fatal(eq(first.size(), 1UZ))) << "a poll with a count of one took another number of events";
        const std::vector<RuntimeEvent> rest     = runtime->pollEvents();
        const std::size_t               nReplies = static_cast<std::size_t>(std::ranges::count_if(first, isReply) + std::ranges::count_if(rest, isReply));
        expect(eq(nReplies, kRequests)) << "a poll without a count left replies pending";
        expect(runtime->pollEvents().empty()) << "a poll after the one that took everything found events";
    };

    // The requests number fewer than the 1024 events the Runtime keeps. A burst of replies then loses none.
    "requests several threads send at once each reach the block and are answered once"_test = [] {
        registerTestBlocks();
        constexpr std::size_t kThreads           = 8UZ;
        constexpr std::size_t kRequestsPerThread = 120UZ;
        constexpr std::size_t kRequests          = kThreads * kRequestsPerThread;
        const std::string     sinkName("concurrent-send");
        auto                  runtime = endlessChain(sinkName);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));

        std::atomic<std::size_t> nRefused{0UZ};
        std::latch               allReady(static_cast<std::ptrdiff_t>(kThreads));
        std::vector<std::thread> senders;
        senders.reserve(kThreads);
        for (std::size_t thread = 0UZ; thread < kThreads; ++thread) {
            senders.emplace_back([&runtime, &nRefused, &allReady, &sinkName, thread] {
                allReady.arrive_and_wait();
                for (std::size_t request = 0UZ; request < kRequestsPerThread; ++request) {
                    if (!runtime->send(RuntimeCommand::Set, sinkName, block::property::kEcho, {}, std::format("send-{}-{}", thread, request))) {
                        nRefused.fetch_add(1UZ, std::memory_order_relaxed);
                    }
                }
            });
        }

        std::map<std::string, std::size_t> nAnswers;
        const auto                         takeAnswers = [&runtime, &nAnswers] {
            for (const RuntimeEvent& event : runtime->pollEvents()) {
                if (event.command == RuntimeCommand::Final && event.clientRequestID.starts_with("send-")) {
                    ++nAnswers[event.clientRequestID];
                }
            }
        };
        const auto started = std::chrono::steady_clock::now();
        while (nAnswers.size() < kRequests && std::chrono::steady_clock::now() - started < std::chrono::seconds(5)) {
            takeAnswers();
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        for (std::thread& sender : senders) {
            sender.join();
        }
        runtime->stop();
        takeAnswers();

        std::size_t nAnsweredOnce = 0UZ;
        for (std::size_t thread = 0UZ; thread < kThreads; ++thread) {
            for (std::size_t request = 0UZ; request < kRequestsPerThread; ++request) {
                const auto answered = nAnswers.find(std::format("send-{}-{}", thread, request));
                nAnsweredOnce += answered != nAnswers.end() && answered->second == 1UZ ? 1UZ : 0UZ;
            }
        }
        expect(eq(nRefused.load(), 0UZ)) << "a send to an input with room was refused";
        expect(eq(nAnsweredOnce, kRequests)) << "a request was lost or answered twice";
        expect(eq(nAnswers.size(), kRequests)) << "a reply carried an id no thread sent";
    };

    "a message the full scheduler input drops is send()'s error, and every message it takes is a success"_test = [] {
        auto runtime = Runtime::create(RuntimeGraph{});
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        const auto nDropped = [] { return message::droppedMessageCount().load(std::memory_order_relaxed); };

        // No run drains the scheduler's input. The loop ends at the first drop. The cap stops it if nothing drops.
        constexpr std::size_t             kMaxSends     = 1UZ << 16U;
        std::size_t                       nSent         = 0UZ;
        std::size_t                       nTakenRefused = 0UZ;
        bool                              dropped       = false;
        std::expected<void, RuntimeError> sentAtDrop;
        while (!dropped && nSent < kMaxSends) {
            const std::size_t                 nDroppedBefore = nDropped();
            std::expected<void, RuntimeError> sent           = runtime->send(RuntimeCommand::Heartbeat, "", "qa_flood");
            ++nSent;
            dropped = nDropped() != nDroppedBefore;
            if (dropped) {
                sentAtDrop = sent;
            } else if (!sent) {
                ++nTakenRefused;
            }
        }
        expect(fatal(dropped)) << std::format("{} sends filled no input", nSent);
        expect(eq(nTakenRefused, 0UZ)) << "a message the input took was reported as an error";
        expect(fatal(!sentAtDrop.has_value())) << std::format("send {} was dropped and returned success", nSent);
        expect(sentAtDrop.error().message.contains("full")) << sentAtDrop.error().message;

        const std::size_t nDroppedBefore = nDropped();
        expect(!runtime->send(RuntimeCommand::Set, "", "qa_flood", {{"gain", 1.0f}}).has_value()) << "a second send to the full input returned success";
        expect(eq(nDropped() - nDroppedBefore, 1UZ)) << "the refused send was not counted as one drop";
    };

    "RuntimeCommand::Invalid is refused, not sent"_test = [] {
        auto runtime = Runtime::create(RuntimeGraph{});
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        const std::expected<void, RuntimeError> refused = runtime->send(RuntimeCommand::Invalid, "", Runtime::kSettingsEndpoint);
        expect(fatal(!refused.has_value()));
        expect(eq(refused.error().where, std::string("Runtime::send")));
    };
};

const boost::ut::suite<"refusals return"> refusalTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "a recipe missing a required parameter is reported with its reason, not as an unknown type"_test = [] {
        registerTestBlocks();
        const LevelRecipeRoot root;
        auto                  graph = recipeGraph(root);
        expect(fatal(graph.has_value())) << messageOf(graph);

        const auto refused = graph->emplace("qa::LevelRecipe", "recipe");
        expect(fatal(!refused.has_value())) << "a recipe missing a required parameter was built";
        expect(!refused.error().message.contains("unknown block type")) << refused.error().message;
        expect(refused.error().message.contains("level")) << refused.error().message;
        expect(eq(graph->blocks(RuntimeGraph::Recursive::No).size(), 1UZ)) << "a refused recipe joined the graph";

        expect(graph->emplace("qa::LevelRecipe", "recipe", {{"level", 2.0f}}).has_value()) << "the recipe with its parameter is built";
    };

    // the recipe is built from the parameters its definition exports and takes the other keys as settings
    "a recipe takes its exported parameter and a setting its definition does not export"_test = [] {
        registerTestBlocks();
        const LevelRecipeRoot root;
        auto                  graph = recipeGraph(root);
        expect(fatal(graph.has_value())) << messageOf(graph);

        const auto refused = graph->emplace("qa::LevelRecipe", "refused", {{"level", 2.0f}, {"compute_domain", 7.0f}});
        expect(fatal(!refused.has_value())) << "a setting of the wrong type was taken";
        expect(refused.error().message.contains("compute_domain")) << refused.error().message;
        expect(eq(graph->blocks(RuntimeGraph::Recursive::No).size(), 1UZ)) << "a recipe whose setting was refused joined the graph";

        const auto recipe = graph->emplace("qa::LevelRecipe", "recipe", {{"level", 2.0f}, {"disconnect_on_done", false}});
        expect(fatal(recipe.has_value())) << messageOf(recipe);
        const std::expected<bool, settings::Rejected> disconnects = recipe->get<bool>("disconnect_on_done");
        expect(disconnects.has_value() && !*disconnects) << "the setting the recipe does not export is not in force";
        const auto inner = graph->find("inner");
        expect(fatal(inner.has_value())) << messageOf(inner);
        expect(eq(floatAt(settings::heldValues(inner->get()), "gain").value_or(0.0f), 2.0f)) << "the exported parameter did not reach the interior setting";
    };

    "a staged value the block cannot convert is an error, not an exception"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         scale = graph.emplace("qa::Scale", "scale");
        expect(fatal(scale.has_value()));
        std::optional<std::expected<settings::Values, settings::Rejected>> refused;
        expect(nothrow([&] { refused.emplace(scale->set({{"gain", std::string("loud")}})); }));
        expect(fatal(refused.has_value() && !refused->has_value())) << "a value that does not convert was taken";
        expect(fatal(eq(refused->error().size(), 1UZ)));
        expect(eq(refused->error().front().key, std::string("gain"))) << messageOf(*refused);
    };

    "a staged key the block does not declare is an error naming the key, and nothing is staged"_test = [] {
        registerTestBlocks();
        auto         scaleBlock = std::make_shared<BlockWrapper<Scale>>();
        RuntimeGraph graph;
        auto         scale = graph.add(std::shared_ptr<BlockModel>(scaleBlock), "scale");
        expect(fatal(scale.has_value())) << messageOf(scale);

        const std::expected<settings::Values, settings::Rejected> refused = scale->set({{"gain", 5.0f}, {"qa_undeclared", 1.0f}});
        expect(fatal(!refused.has_value())) << "a key the block does not declare was taken";
        expect(std::ranges::any_of(refused.error(), [](const settings::Rejection& entry) { return entry.key == "qa_undeclared"; })) << messageOf(refused);
        expect(scaleBlock->get<float>("gain") != 5.0f) << "a refused call staged the declared key beside the undeclared one";

        expect(scale->set({{"gain", 5.0f}}).has_value()) << "a declared key alone is refused";
        expect(scaleBlock->get<float>("gain") == 5.0f) << "a declared key was not staged";
    };

    "a staged value the block cannot convert stages none of the keys beside it"_test = [] {
        registerTestBlocks();
        auto         scaleBlock = std::make_shared<BlockWrapper<Scale>>();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{16U}}});
        auto         scale  = graph.add(std::shared_ptr<BlockModel>(scaleBlock), "scale");
        auto         sink   = graph.emplace("qa::RecordingSink", "refused-sink");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        // The map's key order is not fixed. Each key takes a turn as the refused one, so in some call a key whose value
        // converts comes before it.
        const property_map accepted{{"gain", 5.0f}, {"enabled", false}, {"taps", std::vector<float>{2.0f}}};
        const property_map before = settings::heldValues(scale->get());
        for (const std::string refusedKey : {"gain", "enabled", "taps"}) {
            property_map parameters = accepted;
            parameters.insert_or_assign(std::pmr::string(refusedKey), std::string("loud"));
            const std::expected<settings::Values, settings::Rejected> refused = scale->set(parameters);
            expect(fatal(!refused.has_value())) << refusedKey << ": a value that does not convert was taken";
            expect(settings::heldValues(scale->get()) == before) << refusedKey << ": a refused call staged the keys whose values converted";
        }

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        std::ignore = takeCollected("refused-sink");
        for (const auto& [key, value] : before) {
            expect(scale->get<pmt::Value>(std::string_view(key)) == value) << key << ": the run applied a value of a refused call";
        }
    };

    "a block built with a value it refuses is refused by add()"_test = [] {
        RuntimeGraph                                            graph;
        std::optional<std::expected<BlockHandle, RuntimeError>> refused;
        expect(nothrow([&] { refused.emplace(graph.add(std::make_shared<BlockWrapper<Scale>>(property_map{{"gain", std::string("loud")}}), "refused")); }));
        expect(fatal(refused.has_value() && !refused->has_value())) << "a block that refused its parameters was added";
        expect(graph.blocks().empty()) << "a refused block stayed in the graph";
    };

    "a scheduler setting that is misspelled or refused is refused by create()"_test = [] {
        registerTestBlocks();
        const auto misspelled = Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, property_map{{"timeout_msx", gr::Size_t{10U}}});
        expect(fatal(!misspelled.has_value())) << "a key the scheduler does not declare was dropped";
        expect(misspelled.error().message.contains("timeout_msx")) << "the refusal names the key: " << misspelled.error().message;

        RuntimeGraph kept;
        expect(fatal(kept.emplace("qa::Scale", "scale").has_value()));
        expect(!Runtime::create(std::move(kept), Runtime::kDefaultScheduler, property_map{{"timeout_msx", gr::Size_t{10U}}}).has_value());
        expect(eq(kept.blocks().size(), 1UZ)) << "a refused create() took the caller's graph";
        expect(Runtime::create(std::move(kept)).has_value()) << "the graph a refused create() left is not taken by a good one";

        std::optional<std::expected<Runtime, RuntimeError>> refused;
        expect(nothrow([&] { refused.emplace(Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, property_map{{"timeout_ms", std::string("soon")}})); }));
        expect(fatal(refused.has_value() && !refused->has_value())) << "a value the scheduler refuses was taken";

        expect(!Runtime::create(RuntimeGraph{}, "gr::scheduler::NoSuchScheduler").has_value()) << "an unknown scheduler type was built";
        expect(Runtime::create(RuntimeGraph{}, Runtime::kDefaultScheduler, property_map{{"timeout_ms", gr::Size_t{10U}}}).has_value()) << "a declared key with a good value is refused";
    };

    "emplace() refuses a scheduler type and names fromYaml() as the place for a nested scheduler"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        const auto   nested = graph.emplace(Runtime::kDefaultScheduler, "nested");
        expect(fatal(!nested.has_value())) << "emplace() built a scheduler as a nested block";
        expect(nested.error().message.contains("fromYaml()")) << nested.error().message;
        expect(graph.blocks().empty()) << "a refused scheduler stayed in the graph";
    };

    "the scheduler's handle refuses a staged setting and names create() as the place for it"_test = [] {
        registerTestBlocks();
        auto runtime = Runtime::create(RuntimeGraph{});
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        BlockHandle                                         scheduler = runtime->scheduler();
        const std::expected<gr::Size_t, settings::Rejected> before    = scheduler.get<gr::Size_t>("timeout_ms");
        expect(fatal(before.has_value())) << messageOf(before);
        expect(scheduler.writableMembers().contains("timeout_ms")) << "the scheduler does not list its own setting";

        const std::expected<settings::Values, settings::Rejected> refused = scheduler.set({{"timeout_ms", gr::Size_t{77U}}});
        expect(fatal(!refused.has_value())) << "the scheduler's handle set a setting outside Runtime::create()";
        expect(fatal(eq(refused.error().size(), 1UZ)));
        expect(refused.error().front().key.empty()) << "the handle's own refusal names a key";
        expect(refused.error().front().reason.contains("Runtime::create()")) << messageOf(refused);
        expect(!scheduler.check({{"timeout_ms", gr::Size_t{77U}}}).has_value()) << "the scheduler's handle checked a setting outside Runtime::create()";
        expect(scheduler.get<gr::Size_t>("timeout_ms") == before) << "the refused call changed the scheduler's setting";
    };

    "a block's handle sets, checks and reads as the block's settings do, and an empty handle refuses each call"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::EndlessSource", "source");
        auto         scale  = graph.emplace("qa::Scale", "scale", {{"gain", 2.0f}});
        auto         sink   = graph.emplace("qa::CountingSink", "handle-forms");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *scale, "in").has_value());
        expect(graph.connect(*scale, "out", *sink, "in").has_value());

        const std::expected<settings::Values, settings::Rejected> stopped = scale->set("gain", 3.0f, settings::noWait);
        expect(fatal(stopped.has_value() && stopped->contains("gain"))) << messageOf(stopped);
        expect(eq(stopped->at("gain").reason, std::string(settings::kPendingNotRunning)));
        expect(scale->get<float>("gain") == 3.0f) << "a read does not give the value that waits for the start";
        const std::expected<settings::Value, settings::Rejected> undeclared = scale->get("qa_undeclared");
        expect(fatal(!undeclared.has_value()));
        expect(eq(undeclared.error().front().key, std::string("qa_undeclared")));
        const std::expected<void, settings::Rejected> checked = scale->check({{"gain", std::string("loud")}});
        expect(fatal(!checked.has_value())) << "the check took a value that does not convert";
        expect(eq(checked.error().front().key, std::string("gain")));
        expect(scale->get<float>("gain") == 3.0f) << "a check stored its value";

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        // with no timeout the call waits for the running block's apply, so the key settles and the result holds no entry
        const std::expected<settings::Values, settings::Rejected> applied = scale->set({{"gain", 5.0f}});
        expect(applied.has_value() && applied->empty()) << messageOf(applied);
        const std::expected<settings::Values, settings::Rejected> read = scale->get();
        expect(fatal(read.has_value())) << messageOf(read);
        const std::expected<settings::Values, settings::Rejected> restored = scale->set(gr::testing::writableValues(*scale, read), std::chrono::milliseconds(30000));
        expect(restored.has_value() && restored->empty()) << messageOf(restored);
        expect(scale->get<float>("gain") == 5.0f);
        runtime->stop();

        BlockHandle                                               empty;
        const std::expected<settings::Values, settings::Rejected> setEmpty = empty.set({{"gain", 1.0f}});
        expect(fatal(!setEmpty.has_value() && eq(setEmpty.error().size(), 1UZ)));
        expect(setEmpty.error().front().key.empty());
        expect(!empty.check({}).has_value());
        expect(!empty.get().has_value());
        expect(!empty.get<float>("gain").has_value());
    };
};

const boost::ut::suite<"native graph adoption"> nativeAdoptionTests = [] {
    using namespace boost::ut;
    using namespace gr;
    "adopt preserves typed blocks and runs through Runtime"_test = [] {
        auto  graph  = std::make_unique<Graph>();
        auto& source = graph->emplaceBlock<qa_runtime::RampSource>({{"n_samples", gr::Size_t{64}}});
        auto& sink   = graph->emplaceBlock<qa_runtime::RecordingSink>({{"name", "adopted_sink"}});
        expect(graph->connect<"out", "in">(source, sink).has_value());
        auto adopted = RuntimeGraph::adopt(std::move(graph), {});
        expect(eq(adopted.blocks().size(), std::size_t{2}));
        auto runtime = Runtime::create(std::move(adopted));
        expect(runtime.has_value()) << fatal;
        bool called = false;
        runtime->withScheduler([&](SchedulerModel& scheduler) {
            called = true;
            expect(scheduler.asBlockModel() != nullptr);
        });
        expect(called);
        expect(eq(runtime->blocks().size(), std::size_t{2}));
        expect(runtime->runAndWait().has_value());
        expect(eq(qa_runtime::takeCollected("adopted_sink").samples.size(), std::size_t{64}));
    };
    "null native graph is refused"_test = [] { expect(throws<std::invalid_argument>([] { std::ignore = RuntimeGraph::adopt({}, {}); })); };
};

const boost::ut::suite<"graph structure"> graphStructureTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "a subgraph exports the ports of its interior and delivers the stream of the flat chain"_test = [] {
        registerTestBlocks();
        runTyped(typedChain("nested-flat", 4096U, 3.0f));
        const Collected flat = takeCollected("nested-flat");

        RuntimeGraph graph;
        auto         source   = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{4096U}}});
        auto         subgraph = graph.emplaceSubgraph("inner");
        auto         sink     = graph.emplace("qa::RecordingSink", "nested-erased");
        expect(fatal(source.has_value() && subgraph.has_value() && sink.has_value()));

        auto inner = graph.interior(*subgraph);
        expect(fatal(inner.has_value())) << messageOf(inner);
        auto scale = inner->emplace("qa::Scale", "scale", {{"gain", 3.0f}});
        expect(fatal(scale.has_value()));
        expect(subgraph->inputPortNames().empty() && subgraph->outputPortNames().empty()) << "an unexported subgraph has no ports";
        expect(inner->exportPort(*scale, true, "in", "in").has_value());
        expect(inner->exportPort(*scale, false, "out", "out").has_value());
        expect(subgraph->inputPortNames() == std::vector<std::string>{"in"});
        expect(subgraph->outputPortNames() == std::vector<std::string>{"out"});

        expect(graph.connect(*source, "out", *subgraph, "in").has_value());
        expect(graph.connect(*subgraph, "out", *sink, "in").has_value());

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());

        const Collected nested = takeCollected("nested-erased");
        expect(eq(nested.samples.size(), flat.samples.size()));
        expect(flat.samples == nested.samples) << "a subgraph changed the stream";
        expect(sameTags(flat.tags, nested.tags)) << "a subgraph changed the tag sequence";
    };

    "unexporting a port takes it off the subgraph's handle"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         subgraph = graph.emplaceSubgraph("inner");
        expect(fatal(subgraph.has_value()));
        auto inner = graph.interior(*subgraph);
        expect(fatal(inner.has_value()));
        auto scale = inner->emplace("qa::Scale", "scale");
        expect(fatal(scale.has_value()));

        expect(inner->exportPort(*scale, false, "out", "exported").has_value());
        expect(subgraph->outputPortNames() == std::vector<std::string>{"exported"});
        expect(!inner->exportedOutputPorts().empty()) << "the interior lists the port it exports";
        expect(inner->exportedInputPorts().empty());
        expect(graph.exportedOutputPorts().empty()) << "a graph that is no subgraph's interior exports none";
        auto sink = graph.emplace("qa::RecordingSink", "unexport-sink");
        expect(fatal(sink.has_value()));
        expect(graph.connect(*subgraph, "exported", *sink, "in").has_value());

        expect(inner->unexportPort(*scale, false, "out").has_value());
        expect(subgraph->outputPortNames().empty());
        expect(inner->exportedOutputPorts().empty());
        expect(!graph.interior(*sink).has_value()) << "a block that is no graph opened as one";
        expect(!graph.exportPort(*scale, false, "out", "again").has_value()) << "exportPort() on a graph that is no subgraph's interior";
    };

    "a view lists the blocks of its subgraph and agrees with the framework's own flatten"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source   = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{64U}}});
        auto         subgraph = graph.emplaceSubgraph("inner");
        expect(fatal(source.has_value() && subgraph.has_value()));

        auto inner = graph.interior(*subgraph);
        expect(fatal(inner.has_value()));
        expect(inner->emplace("qa::Scale", "innerScale").has_value());
        auto deeper = inner->emplaceSubgraph("deeper");
        expect(fatal(deeper.has_value()));
        auto deepest = inner->interior(*deeper);
        expect(fatal(deepest.has_value()));
        expect(deepest->emplace("qa::Scale", "deepestScale").has_value());

        expect(eq(graph.blocks(RuntimeGraph::Recursive::No).size(), 2UZ));
        expect(eq(inner->blocks(RuntimeGraph::Recursive::No).size(), 2UZ));

        std::vector<std::string> fromEntry;
        for (const BlockHandle& handle : graph.blocks()) {
            fromEntry.push_back(typeOf(handle.uniqueName()));
        }

        gr::Graph reference;
        reference.emplaceBlock<RampSource>({{"name", std::string("source")}});
        auto  referenceSubgraph = std::make_shared<GraphWrapper<gr::Graph>>();
        auto& referenceInner    = *referenceSubgraph->graph();
        referenceInner.emplaceBlock<Scale>({{"name", std::string("innerScale")}});
        auto  referenceDeeper  = std::make_shared<GraphWrapper<gr::Graph>>();
        auto& referenceDeepest = *referenceDeeper->graph();
        referenceDeepest.emplaceBlock<Scale>({{"name", std::string("deepestScale")}});
        referenceInner.addBlock(referenceDeeper);
        reference.addBlock(referenceSubgraph);

        std::vector<std::string> fromFlatten;
        const gr::Graph          flattened = graph::flatten<block::Category::All>(reference);
        for (const std::shared_ptr<BlockModel>& block : flattened.blocks()) {
            fromFlatten.push_back(typeOf(block->uniqueName()));
        }
        std::ranges::sort(fromEntry);
        std::ranges::sort(fromFlatten);
        expect(fromEntry == fromFlatten) << std::format("entry saw [{}], flatten saw [{}]", fromEntry, fromFlatten);
    };

    "a nested graph that refuses its parameters is refused by emplaceSubgraph()"_test = [] {
        RuntimeGraph graph;
        expect(nothrow([&] { std::ignore = graph.emplaceSubgraph("sub", property_map{{"qa_undeclared", 1.0f}}); }));
        const auto refused = graph.emplaceSubgraph("refused", property_map{{"qa_undeclared", 1.0f}});
        expect(!refused.has_value()) << "a nested graph that refused its parameters was added";
        expect(graph.blocks().empty()) << "a refused nested graph stayed in the graph";
        expect(graph.emplaceSubgraph("sub").has_value()) << "a nested graph with no parameters is added";
    };

    "remove() takes a block and its edges out, and its document name stops finding it"_test = [] {
        registerTestBlocks();
        constexpr std::string_view document = "blocks:\n"
                                              "  - id: qa::Scale\n    unique_name: left\n    parameters:\n      name: twin\n"
                                              "  - id: qa::Scale\n    unique_name: right\n    parameters:\n      name: twin\n";
        auto                       loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);
        const auto left  = loaded->find("left");
        const auto right = loaded->find("right");
        expect(fatal(left.has_value() && right.has_value()));
        expect(loaded->connect(*left, "out", *right, "in").has_value());
        expect(eq(loaded->edges().size(), 1UZ));

        expect(fatal(loaded->remove(*left).has_value()));
        expect(!loaded->find("left").has_value()) << "a removed block still answers to its document name";
        expect(loaded->find("twin").has_value()) << "the name the remaining block carries alone does not find it";
        expect(loaded->edges().empty()) << "an edge outlived the block it started at";
        expect(!loaded->remove(*left).has_value()) << "a block removed twice";
        expect(!loaded->remove(BlockHandle{}).has_value());
    };

    "a graph lists its edges by the port names connect() accepts, with the spec each was made with"_test = [] {
        registerTestBlocks();
        const auto edgeInto = [](const std::vector<RuntimeEdge>& edges, std::string_view block, std::string_view port) {
            const auto found = std::ranges::find_if(edges, [&](const RuntimeEdge& edge) { return edge.destinationBlock.uniqueName() == block && edge.destinationPort == port; });
            return found == edges.end() ? std::optional<RuntimeEdge>{} : std::optional<RuntimeEdge>(*found);
        };

        constexpr gr::Size_t kSamples = 4096U;
        RuntimeGraph         graph;
        auto                 source = graph.emplace("qa::RampSource", "source", {{"n_samples", kSamples}, {"tag_every", gr::Size_t{0U}}});
        auto                 sum    = graph.emplace("qa::SumInputs", "sum", {{"n_inputs", gr::Size_t{2U}}});
        auto                 sink   = graph.emplace("qa::RecordingSink", "edges-sink");
        auto                 tap    = graph.emplace("qa::RecordingSink", "edges-tap");
        expect(fatal(source.has_value() && sum.has_value() && sink.has_value() && tap.has_value()));

        const EdgeSpec explicitSpec{.minBufferSize = 8192UZ, .weight = 7, .name = "explicit"};
        expect(graph.connect(*source, "out", *sum, "in#1", explicitSpec).has_value());
        expect(graph.connect(*source, "out", *sum, "in#0").has_value());
        expect(graph.connect(*sum, "out", *sink, "in").has_value());
        expect(graph.connect(*source, "out", *tap, "in").has_value());

        const std::vector<RuntimeEdge> edges = graph.edges();
        expect(eq(edges.size(), 4UZ));
        const std::optional<RuntimeEdge> withSpec = edgeInto(edges, sum->uniqueName(), "in#1");
        expect(fatal(withSpec.has_value())) << "a collection element's edge is listed by the element's name";
        expect(eq(withSpec->sourceBlock.uniqueName(), source->uniqueName()));
        expect(eq(withSpec->sourcePort, std::string("out")));
        expect(eq(withSpec->edge.minBufferSize, explicitSpec.minBufferSize));
        expect(eq(withSpec->edge.weight, explicitSpec.weight));
        expect(eq(withSpec->edge.name, explicitSpec.name));

        const std::optional<RuntimeEdge> withoutSpec = edgeInto(edges, sum->uniqueName(), "in#0");
        expect(fatal(withoutSpec.has_value()));
        expect(eq(withoutSpec->edge.weight, 0));
        expect(eq(withoutSpec->edge.name, std::string("unnamed edge")));
        expect(gt(withoutSpec->edge.minBufferSize, 0UZ)) << "an edge given no size reports the size the framework chose";

        // a block whose input no edge feeds never finishes, so the tap leaves the graph before the run
        const std::optional<RuntimeEdge> toTap = edgeInto(edges, tap->uniqueName(), "in");
        expect(fatal(toTap.has_value()));
        const auto disconnected = graph.disconnect(toTap->sourceBlock, toTap->sourcePort, toTap->destinationBlock, toTap->destinationPort);
        expect(fatal(disconnected.has_value())) << messageOf(disconnected);
        expect(!edgeInto(graph.edges(), tap->uniqueName(), "in").has_value()) << "a disconnected edge is not listed";
        expect(eq(graph.edges().size(), 3UZ));
        expect(!graph.disconnect(*source, "nowhere", *sum, "in#0").has_value()) << "a port name the block does not have is refused";
        expect(eq(graph.edges().size(), 3UZ)) << "and removes no edge";
        expect(fatal(graph.remove(*tap).has_value()));

        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("edges-sink").samples.size(), std::size_t{kSamples}));
    };

    "a loaded document's edges by index are listed by port name"_test = [] {
        registerTestBlocks();
        constexpr std::string_view document = R"yaml(blocks:
  - id: qa::RampSource
    parameters:
      name: source
  - id: qa::SumInputs
    parameters:
      name: sum
  - id: qa::RecordingSink
    parameters:
      name: sink
connections:
  - [source, 0, sum, [0, 0]]
  - [source, 0, sum, [0, 1]]
  - [sum, 0, sink, 0]
)yaml";
        auto                       loaded   = RuntimeGraph::fromYaml(nullptr, document);
        expect(fatal(loaded.has_value())) << messageOf(loaded);

        std::vector<std::string> spelled;
        for (const RuntimeEdge& edge : loaded->edges()) {
            spelled.push_back(std::format("{}.{} -> {}.{}", edge.sourceBlock.name(), edge.sourcePort, edge.destinationBlock.name(), edge.destinationPort));
            const std::vector<std::string> outputs = edge.sourceBlock.outputPortNames();
            const std::vector<std::string> inputs  = edge.destinationBlock.inputPortNames();
            expect(std::ranges::find(outputs, edge.sourcePort) != outputs.end()) << edge.sourcePort;
            expect(std::ranges::find(inputs, edge.destinationPort) != inputs.end()) << edge.destinationPort;
        }
        std::ranges::sort(spelled);
        expect(spelled == std::vector<std::string>{"source.out -> sum.in#0", "source.out -> sum.in#1", "sum.out -> sink.in"}) << std::format("{}", spelled);
    };

    "a block's ports are described one by one, as the name lists give them"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         scale        = graph.emplace("qa::Scale", "scale");
        auto         sum          = graph.emplace("qa::SumInputs", "sum");
        auto         dual         = graph.add(std::make_shared<BlockWrapper<DualSource>>(), "dual");
        auto         async        = graph.add(std::make_shared<BlockWrapper<AsyncInput>>(), "async");
        auto         chunkedModel = std::make_shared<BlockWrapper<ControlledChunks>>();
        auto         chunked      = graph.add(chunkedModel, "chunked");
        expect(fatal(scale.has_value() && sum.has_value() && dual.has_value() && async.has_value() && chunked.has_value()));

        const auto describedAsListed = [&graph](const BlockHandle& block, bool isInput) {
            const std::vector<std::string> names = isInput ? block.inputPortNames() : block.outputPortNames();
            const std::vector<RuntimePort> ports = isInput ? graph.inputPorts(block) : graph.outputPorts(block);
            expect(fatal(eq(ports.size(), names.size()))) << block.name();
            for (std::size_t i = 0UZ; i < ports.size(); ++i) {
                expect(eq(ports[i].name, names[i])) << block.name();
                expect(ports[i].isInput == isInput) << names[i];
            }
            return ports;
        };
        for (const BlockHandle& block : graph.blocks()) {
            std::ignore = describedAsListed(block, true);
            std::ignore = describedAsListed(block, false);
        }

        const std::vector<RuntimePort> elements = describedAsListed(*sum, true);
        expect(fatal(!elements.empty()));
        for (std::size_t i = 0UZ; i < elements.size(); ++i) {
            expect(eq(elements[i].collection, std::string("in"))) << elements[i].name;
            expect(eq(elements[i].index, i)) << elements[i].name;
        }
        const std::vector<RuntimePort> scaleInputs = describedAsListed(*scale, true);
        expect(fatal(eq(scaleInputs.size(), 1UZ)));
        expect(scaleInputs.front().collection.empty()) << "a port outside a collection names none";
        expect(scaleInputs.front().isSynchronous && !scaleInputs.front().isOptional);

        const auto flagOf = [](const std::vector<RuntimePort>& ports, std::string_view name, bool RuntimePort::*flag) -> std::optional<bool> {
            const auto found = std::ranges::find_if(ports, [name](const RuntimePort& port) { return port.name == name; });
            return found == ports.end() ? std::nullopt : std::optional<bool>((*found).*flag);
        };
        const std::vector<RuntimePort> dualOutputs = describedAsListed(*dual, false);
        expect(flagOf(dualOutputs, "monitor", &RuntimePort::isOptional) == std::optional<bool>(true)) << "a port declared Optional reports so";
        expect(flagOf(dualOutputs, "out", &RuntimePort::isOptional) == std::optional<bool>(false));
        expect(flagOf(describedAsListed(*async, true), "in", &RuntimePort::isSynchronous) == std::optional<bool>(false)) << "a port declared Async reports so";
        expect(flagOf(describedAsListed(*async, false), "out", &RuntimePort::isSynchronous) == std::optional<bool>(true));

        const std::vector<RuntimePort> chunkedInputs = describedAsListed(*chunked, true);
        expect(flagOf(chunkedInputs, "control", &RuntimePort::isMessage) == std::optional<bool>(true)) << "a message port reports so";
        expect(flagOf(chunkedInputs, "in", &RuntimePort::isMessage) == std::optional<bool>(false));
        const auto chunkedIn = std::ranges::find_if(chunkedInputs, [](const RuntimePort& port) { return port.name == "in"; });
        expect(fatal(chunkedIn != chunkedInputs.end()));
        const ControlledChunks& chunkedBlock = chunkedModel->blockRef();
        expect(eq(chunkedIn->minSamples, chunkedBlock.in.min_samples)) << "the minimum the port declares";
        expect(eq(chunkedIn->maxSamples, chunkedBlock.in.max_samples)) << "the maximum the port declares";
        expect(eq(chunkedIn->domain, std::string(chunkedBlock.in.domain()))) << "the port's compute domain";
    };

    "setMetaInformation() replaces the meta-information of a block that declares no attributes"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         scale = graph.emplace("qa::Scale", "scale", {{"gain", 2.0f}});
        expect(fatal(scale.has_value()));

        scale->setMetaInformation({{"qa_meta", std::string("kept")}});
        const property_map meta = scale->metaInformation();
        expect(eq(meta.size(), 1UZ));
        const auto kept = meta.find(convert_string_domain(std::string("qa_meta")));
        expect(fatal(kept != meta.end()));
        expect(eq(kept->second.value_or(std::string_view{}), std::string_view("kept")));

        BlockHandle empty;
        expect(nothrow([&] { empty.setMetaInformation({}); }));
        expect(empty.metaInformation().empty());
    };

    "setMetaInformation() keeps the attributes and version a block declares"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         relay = graph.emplace("qa::VersionedRelay", "relay");
        expect(fatal(relay.has_value()));
        const property_map declared = relay->metaInformation();
        expect(fatal(declared.contains(gr::block::kAttributesMetaKey))) << "the block carries no declared attributes";

        relay->setMetaInformation({{"qa_meta", std::string("kept")}});
        const property_map meta = relay->metaInformation();
        expect(eq(meta.size(), 2UZ));
        expect(meta.contains(convert_string_domain(std::string("qa_meta")))) << "the caller's key is missing";
        const auto attributes = meta.find(gr::block::kAttributesMetaKey);
        expect(fatal(attributes != meta.end())) << "the call dropped the declared attributes";
        expect(attributes->second == declared.find(gr::block::kAttributesMetaKey)->second) << "the declared attributes changed";
        const property_map* fields = attributes->second.get_if<property_map>();
        expect(fatal(fields != nullptr && fields->contains(gr::block::kVersionKey))) << "the attributes carry no version";
        expect(eq(gr::block::detail::versionFrom(fields->find(gr::block::kVersionKey)->second).value_or(0U), 2U)) << "the version is not the declared one";
    };
};

const boost::ut::suite<"runtime additions"> runtimeAdditionTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    "wait() returns once the run has ended, and at once without a run"_test = [] {
        registerTestBlocks();
        auto runtime = erasedChain("wait-sink", 4096U, 2.0f);
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        runtime->wait();
        expect(runtime->waitFor(std::chrono::nanoseconds::zero())) << "no run is in progress before the first start";

        expect(fatal(runtime->start().has_value()));
        runtime->wait();
        expect(runtime->waitFor(std::chrono::nanoseconds::zero())) << "wait() returned while the run went on";
        expect(runtime->result().has_value());
        expect(eq(takeCollected("wait-sink").samples.size(), 4096UZ));

        Runtime empty = std::move(*runtime);
        expect(nothrow([&] { runtime->wait(); })) << "wait() on a moved-from Runtime";
    };

    "requestState() moves the scheduler of a running graph and reports a refused transition"_test = [] {
        registerTestBlocks();
        auto runtime = endlessChain("state-sink");
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(fatal(gt(awaitCountAbove("state-sink", 0UZ), 0UZ))) << "the endless run delivered nothing";

        const std::expected<void, RuntimeError> refused = runtime->requestState(Runtime::State::Idle);
        expect(!refused.has_value()) << "a running scheduler moved to Idle";
        expect(runtime->state() != Runtime::State::Idle);

        const std::expected<void, RuntimeError> stopping = runtime->requestState(Runtime::State::RequestedStop);
        expect(stopping.has_value()) << messageOf(stopping);
        expect(runtime->waitFor(std::chrono::seconds(10))) << "the requested stop did not end the run";
        expect(runtime->state() == Runtime::State::Stopped);

        Runtime moved = std::move(*runtime);
        expect(!runtime->requestState(Runtime::State::Running).has_value()) << "requestState() on a moved-from Runtime";
    };

    "graph() views the graph the scheduler runs, edges and ports included"_test = [] {
        registerTestBlocks();
        const auto connectedOf = [](const std::vector<RuntimePort>& ports) { return !ports.empty() && ports.front().isConnected; };

        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{4096U}}, {"tag_every", gr::Size_t{0U}}});
        auto         sink   = graph.emplace("qa::RecordingSink", "view-sink");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);

        RuntimeGraph view = runtime->graph();
        expect(eq(view.blocks().size(), 2UZ));
        const std::vector<RuntimeEdge> edges = view.edges();
        expect(fatal(eq(edges.size(), 1UZ)));
        expect(eq(edges.front().sourceBlock.uniqueName(), source->uniqueName()));
        expect(eq(edges.front().destinationPort, std::string("in")));
        expect(!connectedOf(view.outputPorts(*source))) << "an output reads connected before the run";
        expect(!Runtime::create(std::move(view)).has_value()) << "a view created a second runtime";

        expect(runtime->runAndWait().has_value());
        expect(eq(takeCollected("view-sink").samples.size(), 4096UZ));
        expect(!connectedOf(runtime->graph().outputPorts(*source))) << "an output reads connected after its blocks stopped";
        expect(!connectedOf(runtime->graph().inputPorts(*sink))) << "an input reads connected after its block stopped";

        const Runtime moved = std::move(*runtime);
        expect(runtime->graph().blocks().empty()) << "the view of a moved-from Runtime holds blocks";
    };

    "a port reads connected while a running scheduler holds it"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         source = graph.emplace("qa::EndlessSource", "source");
        auto         sink   = graph.emplace("qa::CountingSink", "connected-sink");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        auto runtime = Runtime::create(std::move(graph));
        expect(fatal(runtime.has_value())) << messageOf(runtime);
        expect(fatal(runtime->start().has_value()));
        expect(fatal(gt(awaitCountAbove("connected-sink", 0UZ), 0UZ))) << "no sample reached the sink";

        const RuntimeGraph view = runtime->graph();
        expect(view.outputPorts(*source).front().isConnected) << "a running scheduler holds the output connected";
        expect(view.inputPorts(*sink).front().isConnected) << "a running scheduler holds the input connected";
        runtime->stop();
    };

    "a quiescence guard dropped after its runtime moved releases the workers of the runtime it moved to"_test = [] {
        registerTestBlocks();
        std::optional<Runtime> moved;
        std::size_t            nQuiesced = 0UZ;
        {
            auto runtime = endlessChain("quiesced-move");
            expect(fatal(runtime.has_value()));
            expect(fatal(runtime->start().has_value()));
            expect(fatal(gt(awaitCountAbove("quiesced-move", 0UZ), 0UZ))) << "the endless run delivered nothing";
            std::optional<Runtime::QuiescenceGuard> guard(runtime->quiesce());
            nQuiesced = countedSize("quiesced-move");
            moved.emplace(std::move(*runtime));
            guard.reset();
        }
        expect(gt(awaitCountAbove("quiesced-move", nQuiesced), nQuiesced)) << "the workers stayed out of work() after the guard was dropped";
        moved->stop();
        expect(moved->state() == Runtime::State::Stopped);
    };
};

const boost::ut::suite<"graph documents and type lists"> documentTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace qa_runtime;

    // each block's settings by its name, less the process-unique name no loaded copy can share
    const auto settingsByName = [](const RuntimeGraph& graph) {
        std::map<std::string, property_map> settings;
        for (const BlockHandle& block : graph.blocks()) {
            property_map values = settings::heldValues(block.get());
            values.erase(convert_string_domain(std::string("unique_name")));
            settings.emplace(block.name(), std::move(values));
        }
        return settings;
    };

    "a graph document saved and loaded again runs the same"_test = [settingsByName] {
        registerTestBlocks();
        RuntimeGraph original;
        auto         source = original.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{4096U}}});
        auto         scale  = original.emplace("qa::Scale", "scale", {{"gain", 3.0f}, {"label", std::string("saved")}, {"taps", std::vector<float>{0.5f, 0.25f}}});
        auto         sink   = original.emplace("qa::RecordingSink", "saved-document");
        expect(fatal(source.has_value() && scale.has_value() && sink.has_value()));
        expect(original.connect(*source, "out", *scale, "in").has_value());
        expect(original.connect(*scale, "out", *sink, "in").has_value());

        const auto saved = original.toYaml();
        expect(fatal(saved.has_value())) << messageOf(saved);
        auto loaded = RuntimeGraph::fromYaml(*saved);
        expect(fatal(loaded.has_value())) << messageOf(loaded);
        const bool sameSettings = settingsByName(*loaded) == settingsByName(original);
        expect(sameSettings) << "a loaded block holds other settings than the one saved";

        auto originalRuntime = Runtime::create(std::move(original));
        expect(fatal(originalRuntime.has_value()));
        expect(originalRuntime->runAndWait().has_value());
        const Collected fromOriginal = takeCollected("saved-document");

        const auto resaved = originalRuntime->graph().toYaml();
        expect(fatal(resaved.has_value())) << messageOf(resaved);
        expect(*resaved == *saved) << std::format("saved before the run:\n{}\nsaved after it:\n{}", *saved, *resaved);

        auto loadedRuntime = Runtime::create(std::move(*loaded));
        expect(fatal(loadedRuntime.has_value())) << messageOf(loadedRuntime);
        expect(loadedRuntime->runAndWait().has_value());
        const Collected fromLoaded = takeCollected("saved-document");

        expect(eq(fromOriginal.samples.size(), 4096UZ));
        expect(fromOriginal.samples == fromLoaded.samples) << "the loaded graph changed the stream";
        expect(sameTags(fromOriginal.tags, fromLoaded.tags)) << "the loaded graph changed the tag sequence";
    };

    "toYaml() writes a view of a subgraph's interior and refuses an empty graph"_test = [] {
        registerTestBlocks();
        RuntimeGraph graph;
        auto         subgraph = graph.emplaceSubgraph("inner");
        expect(fatal(subgraph.has_value()));
        auto inner = graph.interior(*subgraph);
        expect(fatal(inner.has_value()));
        expect(inner->emplace("qa::Scale", "innerScale").has_value());

        const auto written = inner->toYaml();
        expect(fatal(written.has_value())) << messageOf(written);
        expect(written->contains("qa::Scale") && written->contains("innerScale")) << *written;

        RuntimeGraph moved = std::move(graph);
        const auto   empty = graph.toYaml(); // NOLINT(bugprone-use-after-move)
        expect(!empty.has_value()) << "toYaml() wrote a moved-from graph";
    };

    "the schedulers a graph can name include the breadth-first and depth-first ones"_test = [] {
        registerTestBlocks();
        const std::vector<std::string> types = RuntimeGraph::availableSchedulerTypes();
        expect(std::ranges::is_sorted(types));
        for (const std::string_view key : {"gr::scheduler::Simple<single_threaded>", "gr::scheduler::BreadthFirst<single_threaded>", "gr::scheduler::DepthFirst<multi_threaded>"}) {
            expect(std::ranges::contains(types, key)) << key;
        }

        RuntimeGraph graph;
        auto         source = graph.emplace("qa::RampSource", "source", {{"n_samples", gr::Size_t{256U}}});
        auto         sink   = graph.emplace("qa::RecordingSink", "scheduler-type-sink");
        expect(fatal(source.has_value() && sink.has_value()));
        expect(graph.connect(*source, "out", *sink, "in").has_value());
        auto created = Runtime::create(std::move(graph), "gr::scheduler::DepthFirst<multi_threaded>");
        expect(fatal(created.has_value())) << messageOf(created);
        expect(created->runAndWait().has_value());
        expect(eq(takeCollected("scheduler-type-sink").samples.size(), 256UZ));
    };

#ifdef INTERNAL_ENABLE_BLOCK_PLUGINS
    "a graph built over a loader reaches the loader's plugin block, and one over the process's loader does not"_test = [] {
        constexpr std::string_view     kSourceKey = "good::fixed_source<float32>";
        auto                           loader     = std::make_shared<PluginLoader>(globalBlockRegistry(), globalSchedulerRegistry(), std::vector<std::string>{std::string(TESTS_BINARY_PATH) + "/plugins"});
        const std::vector<std::string> blocks     = RuntimeGraph::availableBlockTypes(*loader);
        expect(fatal(std::ranges::contains(blocks, kSourceKey))) << "the loader holds no plugin block";
        expect(std::ranges::is_sorted(blocks));

        RuntimeGraph viaLoader(loader);
        expect(viaLoader.emplace(kSourceKey, "source").has_value());
        RuntimeGraph viaProcess;
        expect(!viaProcess.emplace(kSourceKey, "source").has_value()) << "the process's loader built a block only the program's loader holds";
    };
#endif
};
