#ifndef GNURADIO_RUNTIME_TEST_HPP
#define GNURADIO_RUNTIME_TEST_HPP

#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/Runtime.hpp>
#include <gnuradio-4.0/SettingValue.hpp>

#include <chrono>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace gr::test {

/**
 * @brief A test graph wired through gr::Runtime, with its blocks still reachable as their own types.
 *
 * Wiring a test graph with gr::Graph and gr::scheduler::Simple instantiates the graph, settings and
 * scheduler templates in the test's own translation unit. It does so once for every block type the
 * test names. Wiring it here uses the copy of those templates already compiled into libgnuradio-core.
 * A test then parses its own block definitions and little else.
 *
 * A test makes the same assertions either way. emplace() builds the block and returns TBlock&.
 * Assertions read the block's own members as they do with gr::Graph. The reference is stable for the
 * lifetime of the RuntimeTest. The block lives in a heap-allocated BlockWrapper that cannot be moved.
 *
 * A test that names no block type of its own should use gr::Runtime directly. Building a block needs
 * BlockModel.hpp, and the by-name runtime path does not.
 */
class RuntimeTest {
public:
    RuntimeTest()                              = default;
    ~RuntimeTest()                             = default;
    RuntimeTest(const RuntimeTest&)            = delete;
    RuntimeTest& operator=(const RuntimeTest&) = delete;
    RuntimeTest(RuntimeTest&&)                 = delete;
    RuntimeTest& operator=(RuntimeTest&&)      = delete;

    /// Builds `TBlock` from `parameters` and adds it. `parameters` may hold "name", as for Graph::emplaceBlock.
    template<typename TBlock>
    TBlock& emplace(property_map parameters = {}) {
        auto    model = std::make_shared<BlockWrapper<TBlock>>(std::move(parameters));
        TBlock* block = static_cast<TBlock*>(model->raw());

        if (auto handle = _graph.add(model); handle.has_value()) {
            _handles.emplace_back(static_cast<const void*>(block), *handle);
        } else {
            recordError(std::move(handle.error()));
        }
        _models.push_back(std::move(model));
        return *block;
    }

    /// Connects the blocks emplace() returned, addressing their ports by name.
    template<typename TSource, typename TDestination>
    [[nodiscard]] std::expected<void, RuntimeError> connect(const TSource& source, std::string_view sourcePort, //
        const TDestination& destination, std::string_view destinationPort, EdgeSpec edge = {}) {
        const BlockHandle* from = handleOf(std::addressof(source));
        const BlockHandle* to   = handleOf(std::addressof(destination));
        if (from == nullptr || to == nullptr) {
            return std::unexpected(RuntimeError{"a block being connected was not emplaced through this RuntimeTest", "RuntimeTest::connect", 0U});
        }
        return _graph.connect(*from, sourcePort, *to, destinationPort, std::move(edge));
    }

    /// Runs to completion on the calling thread.
    [[nodiscard]] std::expected<void, RuntimeError> run(std::string_view scheduler = Runtime::kDefaultScheduler, property_map schedulerParameters = {}) {
        if (auto created = create(scheduler, std::move(schedulerParameters)); !created.has_value()) {
            return created;
        }
        return _runtime->runAndWait();
    }

    /**
     * @brief Starts the run and waits for it to end, for at most `bound`, and stops it when the bound expires.
     *
     * A graph that fails to end then fails an assertion instead of hanging the test binary.
     * Returns whether the run ended on its own, false when it did not start or a key failed at the start. refusal()
     * then says why. A run started with a failed key is stopped before the return.
     */
    [[nodiscard]] bool runWithin(std::chrono::milliseconds bound, std::string_view scheduler = Runtime::kDefaultScheduler, property_map schedulerParameters = {}) {
        if (!start(scheduler, std::move(schedulerParameters)).has_value()) {
            stop();
            return false;
        }
        if (_runtime->waitFor(bound)) {
            return true;
        }
        _runtime->stop();
        return false;
    }

    /// Starts on a thread the Runtime owns and returns, or returns why no run started or which keys failed at the start,
    /// as one text. stop() or the destructor ends the run.
    [[nodiscard]] std::expected<void, RuntimeError> start(std::string_view scheduler = Runtime::kDefaultScheduler, property_map schedulerParameters = {}) {
        _refusal.reset();
        if (auto created = create(scheduler, std::move(schedulerParameters)); !created.has_value()) {
            _refusal = created.error();
            return created;
        }
        const std::expected<settings::Values, settings::Rejected> started = _runtime->start();
        if (const settings::Rejected refused = started ? settings::detail::failedKeys(*started) : started.error(); !refused.empty()) {
            _refusal = RuntimeError{settings::describeRejected(refused), "Runtime::start", 0U};
            return std::unexpected(*_refusal);
        }
        return {};
    }

    void stop() {
        if (_runtime.has_value()) {
            _runtime->stop();
        }
    }

    [[nodiscard]] Runtime::State state() const { return _runtime.has_value() ? _runtime->state() : Runtime::State::Idle; }

    [[nodiscard]] std::vector<RuntimeEvent> pollEvents(std::size_t maxEvents = std::numeric_limits<std::size_t>::max()) { return _runtime.has_value() ? _runtime->pollEvents(maxEvents) : std::vector<RuntimeEvent>{}; }

    /// The first failure the graph reported while it was being built, if there was one.
    [[nodiscard]] const std::optional<RuntimeError>& error() const noexcept { return _error; }

    /// Why the last start() or runWithin() started no run, or which keys failed at its start. Empty after a start with no
    /// failed key.
    [[nodiscard]] const std::optional<RuntimeError>& refusal() const noexcept { return _refusal; }

private:
    [[nodiscard]] const BlockHandle* handleOf(const void* block) const {
        for (const auto& [address, handle] : _handles) {
            if (address == block) {
                return std::addressof(handle);
            }
        }
        return nullptr;
    }

    void recordError(RuntimeError error) {
        if (!_error.has_value()) {
            _error = std::move(error);
        }
    }

    [[nodiscard]] std::expected<void, RuntimeError> create(std::string_view scheduler, property_map schedulerParameters) {
        if (_error.has_value()) {
            return std::unexpected(*_error);
        }
        if (_runtime.has_value()) {
            return {}; // already created by an earlier start() or run of the same graph
        }
        auto runtime = Runtime::create(std::move(_graph), scheduler, std::move(schedulerParameters));
        if (!runtime.has_value()) {
            return std::unexpected(std::move(runtime.error()));
        }
        _runtime.emplace(std::move(*runtime));
        return {};
    }

    RuntimeGraph                                     _graph;
    std::vector<std::shared_ptr<BlockModel>>         _models;  // keeps every block alive for the assertions
    std::vector<std::pair<const void*, BlockHandle>> _handles; // the typed block address a test holds -> its handle
    std::optional<Runtime>                           _runtime;
    std::optional<RuntimeError>                      _error;
    std::optional<RuntimeError>                      _refusal;
};

} // namespace gr::test

#endif // GNURADIO_RUNTIME_TEST_HPP
