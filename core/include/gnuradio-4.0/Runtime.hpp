#ifndef GNURADIO_RUNTIME_HPP
#define GNURADIO_RUNTIME_HPP

/**
 * @brief Build and run a GNU Radio 4 flow graph without naming a framework template.
 *
 * Blocks and schedulers are selected by a string. Parameters and ports are selected by name. This header therefore
 * instantiates no `Block<T>`, `settings::BlockSettingsOf<T>`, `Port<T, ...>` or `SchedulerBase<...>`. Everything it declares is
 * compiled once into `gnuradio-core`. The typed API remains the choice where compile-time port checking matters.
 *
 * A consumer is built with the same compiler family as the installed `gnuradio-core`.
 */

#include <gnuradio-4.0/Export.hpp>
#include <gnuradio-4.0/SettingValue.hpp>
#include <gnuradio-4.0/Tag.hpp>
#include <gnuradio-4.0/Value.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gr {

/// Declared and not defined here. `RuntimeGraph::add` takes a block the caller built, which needs `BlockModel.hpp`.
class BlockModel;

/// Declared and not defined here. A program that builds its own loader includes `PluginLoader.hpp`.
class PluginLoader;
struct Graph;
class SchedulerModel;

struct GNURADIO_EXPORT RuntimeError {
    std::string        message;
    std::string        where;      // the rendered source location of a framework error, or the method that refused
    std::uint64_t      time = 0;   // ns since epoch when the framework reported it, 0 otherwise
    settings::Rejected rejected{}; // the refused settings, each key as `<unique name>.<key>`, for a refusal at load, build or create and for a start that a block that is not ready refused; empty for any other error
};

struct GNURADIO_EXPORT EdgeSpec {
    std::size_t  minBufferSize = 0; // 0 selects the framework's default for the port's value type
    std::int32_t weight        = 0;
    std::string  name{}; // empty selects the framework's default name
};

/// A message-plane command, with the enumerators and values of the framework's `message::Command`.
enum class RuntimeCommand : std::uint8_t { Invalid, Get, Set, Partial, Final, Ready, Disconnect, Subscribe, Unsubscribe, Notify, Heartbeat };

/// One report the running graph made on the message plane.
struct GNURADIO_EXPORT RuntimeEvent {
    std::string    source;   // the reporting block's unique name
    std::string    endpoint; // the endpoint it reported on
    bool           isError = false;
    std::string    text;                              // the error's message when isError
    std::string    where;                             // the rendered source location of the error when isError
    property_map   data;                              // the message payload when not an error
    std::uint64_t  time    = 0;                       // ns since epoch when the error was raised, 0 otherwise
    RuntimeCommand command = RuntimeCommand::Invalid; // Final for the reply to a request, Notify for a notification
    std::string    clientRequestID;                   // the id of the request or subscription it answers, empty for none
};

/**
 * @brief One block of a graph built by name.
 *
 * A handle is copyable and exposes no framework type. It keeps its block and its graph's plugin loader alive. It stays
 * usable after its graph moves into a `Runtime` and after that Runtime is destroyed.
 */
class GNURADIO_EXPORT BlockHandle {
public:
    BlockHandle() noexcept = default;

    [[nodiscard]] bool        valid() const noexcept;
    [[nodiscard]] std::string name() const;
    [[nodiscard]] std::string uniqueName() const;
    [[nodiscard]] std::string typeName() const;

    /// The block's settings calls, with the arguments and results of `SettingsBase`'s: `set` waits as `timeout` says,
    /// `settings::noWait` for no wait, and `get` reads each key as a marked value. An empty handle refuses every call,
    /// and the scheduler's handle refuses `set` and `check`, each with one entry that names no key: a scheduler takes
    /// its settings in `Runtime::create()`.
    [[nodiscard]] std::expected<settings::Values, settings::Rejected> set(const property_map& changes, settings::Timeout timeout = std::nullopt);
    [[nodiscard]] std::expected<settings::Values, settings::Rejected> set(std::string_view key, pmt::Value value, settings::Timeout timeout = std::nullopt);
    [[nodiscard]] std::expected<void, settings::Rejected>             check(const property_map& changes);

    [[nodiscard]] std::expected<settings::Value, settings::Rejected>  get(std::string_view key) const;
    [[nodiscard]] std::expected<settings::Values, settings::Rejected> get(std::span<const std::string> keys = {}) const;

    template<typename T>
    [[nodiscard]] std::expected<T, settings::Rejected> get(std::string_view key) const {
        return get(key).and_then([](const settings::Value& entry) { return entry.as<T>(); }).transform_error([key](settings::Rejected rejected) {
            for (settings::Rejection& entry : rejected) {
                entry.key = std::string(key);
            }
            return rejected;
        });
    }

    /// The keys the block declares as settable. The scheduler's handle lists its own keys, which only `Runtime::create()`
    /// takes.
    [[nodiscard]] std::set<std::string> writableMembers() const;

    [[nodiscard]] property_map metaInformation() const;
    /// Replaces the block's meta-information with `information`. The block keeps its `block::kAttributesMetaKey` entry,
    /// its declared attributes and version, when `information` holds no such key. Call it while no scheduler runs the
    /// block.
    void setMetaInformation(property_map information);

    /// The names `RuntimeGraph::connect()` accepts for the block's ports. An element of a port collection is named
    /// `base#index`, such as `in#1`.
    [[nodiscard]] std::vector<std::string> inputPortNames() const;
    [[nodiscard]] std::vector<std::string> outputPortNames() const;

private:
    friend class RuntimeGraph;
    friend class Runtime;
    explicit BlockHandle(std::shared_ptr<void> model, std::shared_ptr<PluginLoader> loader, bool isScheduler = false) noexcept;

    std::shared_ptr<PluginLoader> _loader; // declared first to outlive a block built from one of its plugins
    std::shared_ptr<void>         _model;  // aliases the graph's shared_ptr<BlockModel>
    bool                          _isScheduler = false;
};

/// One edge of a graph. Each port carries the name `connect()` accepts, also for an edge made by index.
/// `edge.minBufferSize` is the minimum the edge records, and `edge.name` is "unnamed edge" when none was given.
struct GNURADIO_EXPORT RuntimeEdge {
    BlockHandle sourceBlock;
    std::string sourcePort;
    BlockHandle destinationBlock;
    std::string destinationPort;
    EdgeSpec    edge;
};

/// One port of a block, as `RuntimeGraph::inputPorts()` and `outputPorts()` describe it. A setting that resizes a port
/// collection lists the block's ports again. `minSamples` and `maxSamples` are the requirement the port declared when
/// its block's ports were last listed.
struct GNURADIO_EXPORT RuntimePort {
    std::string name;     // the name connect() accepts, such as "out", or "in#1" for element 1 of a collection
    std::string typeName; // the value type, as the port spells it
    bool        isInput       = false;
    bool        isMessage     = false;
    bool        isOptional    = false;
    bool        isSynchronous = false;
    bool        isConnected   = false; // true while a running scheduler holds the port connected
    std::string domain;
    std::string collection;     // the collection's name for one of its elements, empty otherwise
    std::size_t index      = 0; // the element's position in its collection, 0 otherwise
    std::size_t minSamples = 0;
    std::size_t maxSamples = 0;
};

/// What a plugin loader holds from one directory, as `RuntimeGraph::loadPlugins()` reports it.
struct GNURADIO_EXPORT RuntimePluginDirectory {
    struct BlockLibrary {
        std::string file;
        std::size_t nBlockRegistrations = 0; // block registrations the file added when it loaded
    };

    /// a registration of one of these files that an earlier registration in the search order holds
    struct Refused {
        std::string   key;
        std::uint32_t version = 1; // the block version the registration states
        std::string   file;        // the file that offered the registration
        std::string   holder;      // the file of the registration that holds the key at that version, empty where none is named
    };

    std::string                                      directory;      // as the caller named it
    std::vector<std::string>                         plugins;        // the files that loaded as plugins
    std::vector<BlockLibrary>                        blockLibraries; // the files that offered block registrations without being plugins
    std::vector<std::pair<std::string, std::string>> failed;         // each file that did not load, with the loader's reason
    std::vector<std::string>                         skipped;        // the entries named like a shared object that were not opened
    std::vector<std::string>                         blockTypes;     // the block types these files supplied before any other file, sorted
    std::vector<Refused>                             refused;        // the registrations of these files that were refused, as the whole search left them
    std::string                                      error;          // why the directory could not be read, empty when it was read
};

/**
 * @brief A flow graph built by name, before it runs.
 *
 * A graph takes its blocks and its scheduler from a plugin loader: the process's loader, `gr::globalPluginLoader()`,
 * or the loader `fromYaml()` is given. `Runtime::create()` takes the graph over.
 *
 * A RuntimeGraph either owns its graph or views one a subgraph block or a scheduler owns. `interior()` returns a
 * view. A view does not destroy what it names, and an edit through a view edits the viewed graph. Another thread may
 * call `edges()`, `inputPorts()` and `outputPorts()` on a running graph only while no edit is in flight.
 */
class GNURADIO_EXPORT RuntimeGraph {
public:
    enum class Recursive : bool { No = false, Yes = true };

    /// An empty graph over the process's plugin loader.
    RuntimeGraph();

    /// Adopt a caller-built native graph; the runtime retains its plugin loader.
    [[nodiscard]] static RuntimeGraph adopt(std::unique_ptr<Graph> graph, std::shared_ptr<PluginLoader> loader);

    /// An empty graph whose blocks and scheduler come from `loader`, the process's loader when it is null. The graph and
    /// a Runtime created from it share ownership of the loader.
    explicit RuntimeGraph(std::shared_ptr<PluginLoader> loader);

    ~RuntimeGraph();
    RuntimeGraph(RuntimeGraph&&) noexcept;
    RuntimeGraph& operator=(RuntimeGraph&&) noexcept;
    RuntimeGraph(const RuntimeGraph&)            = delete;
    RuntimeGraph& operator=(const RuntimeGraph&) = delete;

    /// Builds a block of `type` through the graph's loader, names it and adds it. A type the loader does not know is an
    /// error naming the type. A known type that cannot be built is an error with the loader's reason. A parameter the
    /// block does not declare or refuses is an error whose `rejected` holds the block's refusal. A recipe takes the parameters its
    /// definition exports when it is built and the other keys as settings. A scheduler type is an error: a nested
    /// scheduler comes from a graph document through `fromYaml()`.
    [[nodiscard]] std::expected<BlockHandle, RuntimeError> emplace(std::string_view type, std::string_view name, property_map parameters = {});

    /// Adds a block the caller built, which can keep its own typed pointer. `name` renames the block when it is not
    /// empty. A block whose settings refuse the name, a key or a value when the graph initializes it is an error whose
    /// `rejected` holds the refusal.
    [[nodiscard]] std::expected<BlockHandle, RuntimeError> add(std::shared_ptr<BlockModel> block, std::string_view name = {});

    /// Adds a nested graph. The handle names it as a block here, and `interior()` opens it for wiring. The nested graph
    /// builds its blocks through this graph's loader. A parameter the graph refuses is an error.
    [[nodiscard]] std::expected<BlockHandle, RuntimeError> emplaceSubgraph(std::string_view name, property_map parameters = {});

    /// A view of the interior of a subgraph, or of the graph a nested scheduler holds.
    [[nodiscard]] std::expected<RuntimeGraph, RuntimeError> interior(const BlockHandle& block) const;

    /// The blocks of the graph and of its nested graphs, or with `Recursive::No` those of the graph alone.
    [[nodiscard]] std::vector<BlockHandle> blocks(Recursive recursive = Recursive::Yes) const;

    /// Removes `block` and the edges that end at it. A block the graph does not hold is an error.
    [[nodiscard]] std::expected<void, RuntimeError> remove(const BlockHandle& block);

    /// The block whose unique name is `name`, else the one block whose name is `name`. A block `fromYaml()` read from a
    /// document entry that carries a `unique_name` also answers to that name. A name no block carries and a name two
    /// blocks share are errors.
    [[nodiscard]] std::expected<BlockHandle, RuntimeError> find(std::string_view name, Recursive recursive = Recursive::Yes) const;

    /// Connects two ports by the names `BlockHandle::inputPortNames()` and `outputPortNames()` list. A name the block
    /// does not have is an error that lists the names it has.
    [[nodiscard]] std::expected<void, RuntimeError> connect(const BlockHandle& sourceBlock, std::string_view sourcePort, //
        const BlockHandle& destinationBlock, std::string_view destinationPort, EdgeSpec edge = {});

    /// Removes the edge between two ports, named as `edges()` lists them. A port name the block does not have is an
    /// error.
    [[nodiscard]] std::expected<void, RuntimeError> disconnect(const BlockHandle& sourceBlock, std::string_view sourcePort, //
        const BlockHandle& destinationBlock, std::string_view destinationPort);

    /// The edges of this level of the graph. A subgraph's own edges are read through `interior()`.
    [[nodiscard]] std::vector<RuntimeEdge> edges() const;

    /// Describes each port `BlockHandle::inputPortNames()` and `outputPortNames()` list, in the same order.
    [[nodiscard]] std::vector<RuntimePort> inputPorts(const BlockHandle& block) const;
    [[nodiscard]] std::vector<RuntimePort> outputPorts(const BlockHandle& block) const;

    /// Exports the port `portName` of `innerBlock` as `exportedName`. Call it on the view `interior()` returned. The
    /// exported port then appears on the subgraph's own handle in the parent.
    [[nodiscard]] std::expected<void, RuntimeError> exportPort(const BlockHandle& innerBlock, bool isInput, std::string_view portName, std::string_view exportedName);

    [[nodiscard]] std::expected<void, RuntimeError> unexportPort(const BlockHandle& innerBlock, bool isInput, std::string_view portName);

    /// The ports the subgraph exports, for the view `interior()` returned: block unique name, then the block's port
    /// name, then a map holding `exportedName`. The view of a graph that is no subgraph's interior has none.
    [[nodiscard]] property_map exportedInputPorts() const;
    [[nodiscard]] property_map exportedOutputPorts() const;

    /// Loads a graph document as `gr::loadGrc` does, through `loader`, the process's loader when it is null.
    ///
    /// The graph and a Runtime created from it share ownership of the loader. A document the reader refuses is an error
    /// carrying the reader's message, headed by the line and column for a document that does not parse. A block type
    /// the loader does not know is an error naming the type. A block or a scheduler whose settings refuse a value of the
    /// document is an error whose `rejected` holds the refusal.
    ///
    /// `overrides` puts the caller's settings in place of the document's. Each key names a block at the document's top
    /// level by its `unique_name` or name. Its values replace those of the block's parameters before the block reads
    /// them. A name no block carries, a name two blocks share and a key a block does not declare are errors.
    [[nodiscard]] static std::expected<RuntimeGraph, RuntimeError> fromYaml(std::shared_ptr<PluginLoader> loader, std::string_view document, const std::map<std::string, property_map, std::less<>>& overrides = {});

    /// `fromYaml` through the process's loader.
    [[nodiscard]] static std::expected<RuntimeGraph, RuntimeError> fromYaml(std::string_view document);

    /// `fromYaml` through the process's loader, with the caller's settings in place of the document's.
    [[nodiscard]] static std::expected<RuntimeGraph, RuntimeError> fromYaml(std::string_view document, const std::map<std::string, property_map, std::less<>>& overrides);

    /// Writes the graph as a graph document, as `gr::saveGrc` does, for an owning graph and for a view. Call it only on
    /// a graph no scheduler is running. For a running graph, the reply to a `Get` on the scheduler's `kGraphGRCEndpoint`
    /// holds the document under `value`.
    [[nodiscard]] std::expected<std::string, RuntimeError> toYaml() const;

    /// The block types `loader` can build, sorted.
    [[nodiscard]] static std::vector<std::string> availableBlockTypes(const PluginLoader& loader);

    /// `availableBlockTypes` of the process's loader, which is built on the first call that uses it.
    [[nodiscard]] static std::vector<std::string> availableBlockTypes();

    /// The scheduler types `loader` can build, the ones `Runtime::create` takes for a graph over it, sorted. The call
    /// registers the shipped schedulers into `gr::globalSchedulerRegistry()` first, so the list holds them when `loader`
    /// reads that registry, and it holds the schedulers of the loader's plugins.
    [[nodiscard]] static std::vector<std::string> availableSchedulerTypes(const PluginLoader& loader);

    /// `availableSchedulerTypes` of the process's loader, which is built on the first call that uses it.
    [[nodiscard]] static std::vector<std::string> availableSchedulerTypes();

    /**
     * @brief Searches each directory with `loader` and reports what the loader holds from each, in the order given.
     *
     * The search finds YAML block definitions, plugins and block libraries. A directory the loader searched before, at
     * its construction or in an earlier call, is not searched again. Its report lists what the first search found. A
     * directory that does not exist reports nothing. A directory the file system does not let the search read reports
     * why in `error`. The search goes on with the next one.
     *
     * A graph built through the loader takes a block type from the block registry first, then from the plugins, then
     * from the YAML definitions. The block registry holds the program's own blocks and then the block libraries in the
     * order they load. The first registration of a key at a version in that search order holds it. Each later one is
     * listed in `refused` under the directory of the file that offered it, once every directory is searched. A different
     * version of the key coexists with it. The files of one directory load in the order the file system lists them.
     *
     * The loader holds no lock. Call this while no other thread uses the loader. That includes a running scheduler
     * whose graph came through the loader.
     */
    [[nodiscard]] static std::vector<RuntimePluginDirectory> loadPlugins(PluginLoader& loader, std::span<const std::string> directories);

    /// `loadPlugins` with the process's loader, the one `fromYaml()` and `emplace()` use when given none. That loader
    /// searched the directories of `GNURADIO4_PLUGIN_DIRECTORIES` at its construction.
    [[nodiscard]] static std::vector<RuntimePluginDirectory> loadPlugins(std::span<const std::string> directories);

private:
    friend class Runtime;
    struct Impl;
    explicit RuntimeGraph(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> _impl;
};

/**
 * @brief A scheduler running a graph built by name.
 *
 * A Runtime holds one run of its graph at a time. `runAndWait()` makes the run on the calling thread, and `start()`
 * makes it on a thread of its own. When a run ends, each block's settings are refreshed from its members.
 * `BlockHandle::get()` then reads what the run left. The Runtime keeps the last run's result. The destructor stops the
 * run in progress and waits for it to end.
 *
 * The Runtime adds no threading rule of its own: its calls follow the rules of the scheduler and block calls they make.
 * `stop()`, `stopFor()`, `waitFor()` and `result()` may be called from any thread outside the run. A thread of the run,
 * such as a block's or a callback's, requests the stop with `stopFor(std::chrono::nanoseconds::zero())`, which does not
 * wait. On such a thread `stop()`, `waitFor()` and the destructor wait for a run that cannot end, and `stopFor()` with
 * a timeout returns false at that timeout.
 */
class GNURADIO_EXPORT Runtime {
public:
    enum class State : std::uint8_t { Idle, Initialized, Running, RequestedPause, Paused, RequestedStop, Stopped, Error };

    static constexpr std::string_view kDefaultScheduler = "gr::scheduler::Simple<single_threaded>";

    /// A block's settings endpoint. It takes a `Set` alone, which gets no reply, with a request id or without; a key it
    /// refuses arrives on `kSettingsNotificationEndpoint`. `BlockHandle::get()` reads the settings, and
    /// `BlockHandle::set()` returns a call's result.
    static constexpr std::string_view kSettingsEndpoint = "Settings";
    /// The endpoint the scheduler's notifications of its blocks' settings arrive on, one per event: the event's data
    /// holds `level`, `what`, `block`, `key`, `reason` and `replaced`. At most 16 wait unread; a host that reads late
    /// reads the latest of each block, key and level.
    static constexpr std::string_view kSettingsNotificationEndpoint = "SettingsNotification";
    /// The scheduler's endpoint that answers a `Get` with the running graph as a graph document under `value`.
    static constexpr std::string_view kGraphGRCEndpoint = "GraphGRC";

    /// Builds the scheduler `type` through the graph's loader with `schedulerParameters` and hands it the graph. A
    /// parameter the scheduler does not declare is an error. So is a value it refuses, in its constructor or when
    /// `create()` applies the parameters to it. The error's `rejected` holds the refused keys. `graph` is consumed when a Runtime is returned and left as it was on an
    /// error. The shipped `Simple` schedulers are registered in `gr::globalSchedulerRegistry()` alone, and a loader over
    /// another scheduler registry does not find them.
    [[nodiscard]] static std::expected<Runtime, RuntimeError> create(RuntimeGraph&& graph, std::string_view type = kDefaultScheduler, property_map schedulerParameters = {});

    ~Runtime();
    Runtime(Runtime&&) noexcept;
    Runtime& operator=(Runtime&&) noexcept;
    Runtime(const Runtime&)            = delete;
    Runtime& operator=(const Runtime&) = delete;

    /// Runs to completion on the calling thread and returns the run's result. Refused while a run is in progress. A stop
    /// asked while the start is under way ends the run, and the result is success. A start that a block that is not
    /// ready refused is an error whose `rejected` holds what holds each such block not ready.
    [[nodiscard]] std::expected<void, RuntimeError> runAndWait();

    /// Runs the graph as `runAndWait()` does, on a thread the Runtime owns. Returns once the scheduler is running or the
    /// run has ended. `result()` reports how the run ended. The values hold, as `<unique name>.<key>`, each change that
    /// waited for the start and failed or is still pending, and each key the start hook failed; a key in force as given
    /// has no entry. The
    /// refusal holds one entry for a call made while a run is in progress, the entries of `RuntimeError::rejected` for a
    /// start that a block that is not ready refused, and otherwise one entry naming the scheduler: "stopped during the
    /// start" when a stop ended the run before the graph ran, or the error of a start that left the graph not running.
    [[nodiscard]] std::expected<settings::Values, settings::Rejected> start();

    /// Pauses the run in progress and returns once it is paused. A change set while paused waits for `resume()`. The
    /// error says why a graph that is not running does not pause.
    [[nodiscard]] std::expected<void, RuntimeError> pause();

    /// Resumes a paused run and returns once the graph runs again and each change held while paused has applied, or
    /// the scheduler's settings timeout has passed. The values hold, as `<unique name>.<key>`, each change held while
    /// paused that failed or is still pending; a failed change leaves the graph running. The refusal holds one entry naming the
    /// scheduler, for a graph that is not paused or that the resume leaves not running.
    [[nodiscard]] std::expected<settings::Values, settings::Rejected> resume();

    /// Returns once no run is in progress.
    void wait() const;

    /// Requests the stop of the run in progress, by `start()` or by `runAndWait()` on another thread, and returns once
    /// the run has ended. Without a run in progress it does nothing.
    void stop();

    /// Requests the stop as `stop()` does and returns once the run has ended or `timeout` has passed. Returns whether
    /// the run has ended, true without a run in progress. The request stands after a return at the timeout, and a later
    /// call waits for the same stop.
    [[nodiscard]] bool stopFor(std::chrono::nanoseconds timeout);

    /// Returns once no run is in progress or `timeout` has passed, and whether no run is in progress. A timeout of
    /// `std::chrono::nanoseconds::max()` waits for the end of the run.
    [[nodiscard]] bool waitFor(std::chrono::nanoseconds timeout) const;

    /// The last run's result, as `runAndWait()` returns it. Success before the first run, and an error while a run is
    /// in progress.
    [[nodiscard]] std::expected<void, RuntimeError> result() const;

    [[nodiscard]] State state() const noexcept;

    /// Asks the scheduler to move to `newState`. A transition the scheduler refuses is an error.
    [[nodiscard]] std::expected<void, RuntimeError> requestState(State newState);

    /// A view of the graph the scheduler runs. `create()` moved the graph into the scheduler, so the view is of that
    /// graph and not of the RuntimeGraph the Runtime was created from. It is empty on a moved-from Runtime.
    [[nodiscard]] RuntimeGraph graph() const;

    /// The scheduler as a block handle. Its settings, such as `timeout_ms`, are read like any block's. The handle keeps
    /// the scheduler and the graph's plugin loader alive after the Runtime is destroyed, and it is invalid on a
    /// moved-from Runtime.
    [[nodiscard]] BlockHandle scheduler() const;

    /// Native integration callback. The reference must not escape. The caller serializes
    /// lifecycle and graph edits; this does not create or run a second scheduler.
    void withScheduler(const std::function<void(SchedulerModel&)>& operation);

    /// Snapshot the current native graph's blocks, including composed branches.
    /// The caller serializes this with graph edits. Handles retain the returned blocks.
    [[nodiscard]] std::vector<BlockHandle> blocks() const;

    /// The reports the graph made since the last call, oldest first, at most `maxEvents` of them. Between calls the
    /// scheduler's message output holds as many reports as its buffer has slots. A notification that finds no free slot
    /// is dropped and counted by `gr::message::droppedMessageCount()`. A block's error is such a notification. A reply
    /// waits for a free slot. When more replies wait than the output has slots, the oldest is dropped and counted. The
    /// Runtime keeps at most the last 1024 reports it has read and not handed out.
    [[nodiscard]] std::vector<RuntimeEvent> pollEvents(std::size_t maxEvents = std::numeric_limits<std::size_t>::max());

    /// Sends a request to the scheduler's message input.
    ///
    /// The message reaches the endpoint `endpoint` of every block whose unique name or name is `serviceName`. An empty
    /// `serviceName` reaches every block and the scheduler. A reply or a notification arrives through `pollEvents()`
    /// with `clientRequestID`. A message no block answers gets no reply.
    ///
    /// `send()` is the path for requests and subscriptions. `BlockHandle::set()` is the path for changing a
    /// setting: it returns the call's result, as the block's settings object does.
    ///
    /// A message to a graph that does not run waits in the input and reaches its block once the graph starts.
    ///
    /// The call never waits for the run. When the input is full, the call drops the message and returns an error, and
    /// `gr::message::droppedMessageCount()` counts the drop.
    [[nodiscard]] std::expected<void, RuntimeError> send(RuntimeCommand command, std::string_view serviceName, std::string_view endpoint, property_map payload = {}, std::string_view clientRequestID = {});

    /// Holds the workers out of `work()` for the length of a live graph edit. Destroying the guard lets them back in,
    /// also after the Runtime is moved or destroyed. Until then the guard keeps the scheduler and its graph alive.
    class GNURADIO_EXPORT QuiescenceGuard {
    public:
        ~QuiescenceGuard();
        QuiescenceGuard(QuiescenceGuard&& other) noexcept;
        QuiescenceGuard& operator=(QuiescenceGuard&&)      = delete;
        QuiescenceGuard(const QuiescenceGuard&)            = delete;
        QuiescenceGuard& operator=(const QuiescenceGuard&) = delete;

    private:
        friend class Runtime;
        explicit QuiescenceGuard(std::shared_ptr<SchedulerModel> scheduler) noexcept;
        std::shared_ptr<SchedulerModel> _scheduler;
    };

    /// Waits until no worker is inside `work()` and holds them out until the guard is destroyed. The message plane's
    /// edit messages are not held back.
    [[nodiscard]] QuiescenceGuard quiesce();

private:
    struct Impl;
    explicit Runtime(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> _impl;
};

} // namespace gr

#endif // GNURADIO_RUNTIME_HPP
