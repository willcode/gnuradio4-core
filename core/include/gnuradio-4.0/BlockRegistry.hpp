#ifndef GNURADIO_BLOCK_REGISTRY_HPP
#define GNURADIO_BLOCK_REGISTRY_HPP

#include <gnuradio-4.0/meta/simd.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>

#include <gnuradio-4.0/config.hpp>
#include <gnuradio-4.0/meta/utils.hpp>

#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/SchedulerModel.hpp>

#include <gnuradio-4.0/BlockRegistration.hpp>
#include <gnuradio-4.0/Export.hpp>

/**
 *  namespace gr {
 *  template<typename T> struct AlgoImpl1 {};
 *  template<typename T> struct AlgoImpl2 {};
 *
 *  // register block with arbitrary NTTPs (here: 3UZ) and expand T in [float,double], U in [short, int, long, long long]
 *  GR_REGISTER_BLOCK(gr::basic::BlockN, ([T], [U], 3UZ), [ float, double ], [ short, int, long, long long ])
 *  // register block with arbitrary NTTPs (here: 4UZ) and expand T for [short], U for [short] only
 *  GR_REGISTER_BLOCK("CustomBlockNameN", gr::basic::BlockN, ([T], [U], 4UZ, gr::basic::AlgoImpl2<[T]>), [ short ], [ short ])
 *
 *  template<typename T, typename U, std::size_t N, typename Alog = AlgoImpl1<T>>
 *  struct BlockN : public gr::IBlock { ... };
 *
 *  } // namespace gr::basic
 *
 * other macro variants options:
 * GR_REGISTER_BLOCK("MyBlockName", gr::basic::Block1, ([T], [U]), [ float, double ], [int])
 * GR_REGISTER_BLOCK(gr::basic::Block0)
 * GR_REGISTER_BLOCK("blockN.hpp", gr::basic::BlockN, ([T],[U],3UZ,SomeAlgo<[T]>), [ short, int], [double])
 */
#define GR_REGISTER_BLOCK(...) /* Marker macro for parse_registrations */

namespace gr {

using namespace std::string_literals;
using namespace std::string_view_literals;

using BlockFactory = std::unique_ptr<BlockModel> (*)(property_map);

/**
 * @brief What a generated definition unit exports beside its factory.
 *
 * `name` and `alias` are the strings the typed `insert<TBlock>()` path would have derived for the
 * same block, so a declaration-only registration unit can hand them to `insertBlockFactory()`
 * without naming the type. `version` and `status` are read in `makeBlockRegistration<TBlock>()`,
 * where the type is still named, so the unit that carries them names none either.
 */
struct BlockRegistration {
    std::string    name;
    std::string    alias;
    BlockFactory   factory = nullptr;
    block::Version version = block::kDefaultVersion;
    block::Status  status{};
};

/// The registry alias for a block registered as `alias` with template parameters `aliasParameters`.
[[nodiscard]] inline std::string makeRegistryAlias(std::string_view alias, std::string_view aliasParameters) {
    if (alias.empty()) {
        return std::string{};
    }
    if (alias[0] == '=') {
        return std::string(alias.substr(1));
    }
    if (aliasParameters.empty()) {
        return meta::detail::makePortableTypeName(alias);
    }
    return meta::detail::makePortableTypeName(std::string{alias} + "<" + std::string{aliasParameters} + ">");
}

template<typename TModel, template<typename...> typename TWrapper>
class GeneralRegistry {
    using this_t = GeneralRegistry<TModel, TWrapper>;
    static std::unique_ptr<TModel> factoryProto(property_map params);

    template<typename TBlock>
    static std::unique_ptr<TModel> defaultFactory(property_map params) { //
        return std::make_unique<TWrapper<TBlock>>(std::move(params));
    }

    /// one registered revision of one key: its factory and what the type declares
    struct TVersionHandler {
        decltype(this_t::factoryProto)* createFunction = nullptr;
        block::Status                   status{};
    };

    struct TTypeHandler {
        std::string                     alias;
        decltype(this_t::factoryProto)* createFunction = nullptr; ///< the factory of the newest version
    };

    // a version belongs to the factory it was recorded with, so an entry a later insertion replaced without recording
    // one reads as unversioned
    struct RecordedAbiVersion {
        decltype(this_t::factoryProto)* createFunction = nullptr;
        std::uint8_t                    abiVersion     = 0;
    };

    /// `TVersions` holds every version registered under one key, oldest first. Two registrations of one key and one
    /// version collide, the last winning.
    using TVersions = std::map<block::Version, TVersionHandler>;

    // `_blockTypeHandlers`, `_generation` and `_abiVersions` keep the layout of a registry that records one factory per
    // key. A shared object built against that layout inserts into them through its own inline copy of `insert()`, and a
    // loader refuses it. `_versions` holds every version of a key. A host built against that layout cannot load a
    // shared object built against this one. The shared object's static initializers write `_versions` and the members
    // after it past the end of the host's registry object.
    std::map<std::string, TTypeHandler, std::less<>>       _blockTypeHandlers;
    std::size_t                                            _generation = 0UZ;
    std::map<std::string, RecordedAbiVersion, std::less<>> _abiVersions;
    std::map<std::string, TVersions, std::less<>>          _versions;

    [[nodiscard]] const TVersionHandler* versionHandlerFor(std::string_view blockName, block::Version version) const {
        const auto versionsIt = _versions.find(blockName);
        if (versionsIt == _versions.cend()) {
            return nullptr;
        }
        const auto versionIt = versionsIt->second.find(version);
        return versionIt == versionsIt->second.cend() ? nullptr : std::addressof(versionIt->second);
    }

    /// files `entry` under `key` at `version` and points the key's handler at the factory of its newest version
    bool addVersion(std::string_view key, block::Version version, const TVersionHandler& entry) {
        auto [versionsIt, keyAdded]                          = _versions.try_emplace(std::string(key));
        const bool versionAdded                              = versionsIt->second.insert_or_assign(version, entry).second;
        _blockTypeHandlers[versionsIt->first].createFunction = std::prev(versionsIt->second.cend())->second.createFunction;
        return keyAdded || versionAdded;
    }

public:
    /// the version an entry records when the code that registered it named none; `abiVersion()` reads it as empty
    static constexpr std::uint8_t kNoAbiVersion = 0U;

    /// every entry of a registry, as `takeEntries()` moves them out and `restoreEntries()` puts them back
    struct Entries {
        std::map<std::string, TTypeHandler, std::less<>>       handlers;
        std::map<std::string, RecordedAbiVersion, std::less<>> abiVersions;
        std::map<std::string, TVersions, std::less<>>          versions;
    };

    GeneralRegistry()                               = default;
    GeneralRegistry(const this_t& other)            = delete;
    GeneralRegistry& operator=(const this_t& other) = delete;

    GeneralRegistry(this_t&& other) noexcept : _blockTypeHandlers(std::exchange(other._blockTypeHandlers, {})), _abiVersions(std::exchange(other._abiVersions, {})), _versions(std::exchange(other._versions, {})) {}
    GeneralRegistry& operator=(this_t&& other) noexcept {
        auto tmp = std::move(other);
        std::swap(_blockTypeHandlers, tmp._blockTypeHandlers);
        std::swap(_abiVersions, tmp._abiVersions);
        std::swap(_versions, tmp._versions);
        return *this;
    }
    ~GeneralRegistry() = default;

#ifdef GR_ENABLE_BLOCK_REGISTRY
    /// Adds an entry a generated definition unit already produced: nothing here names the block type. The entry
    /// records `abiVersion`. Its default argument is evaluated at the call site. The entry therefore records the
    /// `GR_PLUGIN_CURRENT_ABI_VERSION` of the translation unit that registers, whichever copy of this function runs.
    /// Reports whether it added anything: a key, or a version under an existing key.
    bool insert(std::string_view name, std::string_view alias, decltype(this_t::factoryProto)* factory, block::Version version = block::kDefaultVersion, block::Status status = {}, std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION) {
        const TVersionHandler entry{.createFunction = factory, .status = status};

        const bool nameAdded                        = addVersion(name, version, entry);
        _blockTypeHandlers.find(name)->second.alias = std::string(alias); // the last registration of a key names its alias
        _abiVersions.insert_or_assign(std::string(name), RecordedAbiVersion{.createFunction = factory, .abiVersion = abiVersion});
        ++_generation;

        bool aliasAdded = false;
        if (!alias.empty()) {
            // the alias entry carries no alias of its own: typeName() reads the alias off the key it was asked about
            aliasAdded = addVersion(alias, version, entry);
            _abiVersions.insert_or_assign(std::string(alias), RecordedAbiVersion{.createFunction = factory, .abiVersion = abiVersion});
            ++_generation;
        }

        return nameAdded || aliasAdded;
    }

    template<BlockLike TBlock>
    bool insert(std::string_view alias = "", std::string_view aliasParameters = "", std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION) {
        return insert(gr::meta::type_name<TBlock>(), makeRegistryAlias(alias, aliasParameters), defaultFactory<TBlock>, block::versionOf<TBlock>(), block::statusOf<TBlock>(), abiVersion);
    }
#else
    bool insert([[maybe_unused]] std::string_view name, [[maybe_unused]] std::string_view alias, [[maybe_unused]] decltype(this_t::factoryProto)* factory, [[maybe_unused]] block::Version version = block::kDefaultVersion, [[maybe_unused]] block::Status status = {}, [[maybe_unused]] std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION) { return false; }

    template<BlockLike TBlock>
    requires std::is_constructible_v<TBlock, property_map>
    bool insert([[maybe_unused]] std::string_view alias = "", [[maybe_unused]] std::string_view aliasParameters = "", [[maybe_unused]] std::uint8_t abiVersion = GR_PLUGIN_CURRENT_ABI_VERSION) {
        return false;
        // disables plugin system in favour of faster compile-times and when runtime or Python wrapping APIs are not requrired
        // e.g. for compile-time only flow-graphs or for CI runners
    }
#endif

    /// the newest version registered under `blockName`
    [[nodiscard]] std::unique_ptr<TModel> create(std::string_view blockName, property_map blockParams) const {
        if (auto blockIt = _blockTypeHandlers.find(blockName); blockIt != _blockTypeHandlers.end()) {
            return blockIt->second.createFunction(std::move(blockParams));
        }

        return nullptr;
    }

    /// the one version named, or nothing; the instance records that it was pinned
    [[nodiscard]] std::unique_ptr<TModel> create(std::string_view blockName, block::Version version, property_map blockParams) const {
        const TVersionHandler* entry = versionHandlerFor(blockName, version);
        if (entry == nullptr) {
            return nullptr;
        }
        auto created = entry->createFunction(std::move(blockParams));
        // only a block model records the pin; a scheduler model has no such state
        if constexpr (requires { created->setPinnedVersion(version); }) {
            if (created) {
                created->setPinnedVersion(version);
            }
        }
        return created;
    }

    /// every version registered under `blockName`, oldest first; empty for a key that is not registered
    [[nodiscard]] std::vector<block::Version> versions(std::string_view blockName) const {
        const auto versionsIt = _versions.find(blockName);
        if (versionsIt == _versions.cend()) {
            return {};
        }
        auto view = versionsIt->second | std::views::keys;
        return {view.begin(), view.end()};
    }

    [[nodiscard]] std::optional<block::Version> newestVersion(std::string_view blockName) const {
        const auto versionsIt = _versions.find(blockName);
        if (versionsIt == _versions.cend() || versionsIt->second.empty()) {
            return std::nullopt;
        }
        return std::prev(versionsIt->second.cend())->first;
    }

    /// what that one registration declares, or nothing when the key or the version is not registered
    [[nodiscard]] std::optional<block::Status> status(std::string_view blockName, block::Version version) const {
        const TVersionHandler* entry = versionHandlerFor(blockName, version);
        return entry == nullptr ? std::nullopt : std::optional<block::Status>{entry->status};
    }

    [[nodiscard]] std::vector<std::string> keys() const {
        auto view = _blockTypeHandlers | std::views::keys;
        return {view.begin(), view.end()};
    }

    /// increments once per registered key, whether the key is new or replaces one already held
    [[nodiscard]] std::size_t generation() const noexcept { return _generation; }

    [[nodiscard]] bool contains(std::string_view blockName) const { return _blockTypeHandlers.contains(blockName); }

    /// the plugin ABI version the entry under `key` was registered at. Empty for a key the registry does not hold.
    /// Empty as well for an entry that code built against a registry without versions registered, and for one that
    /// recorded `kNoAbiVersion`.
    [[nodiscard]] std::optional<std::uint8_t> abiVersion(std::string_view key) const {
        const auto handler  = _blockTypeHandlers.find(key);
        const auto recorded = _abiVersions.find(key);
        if (handler == _blockTypeHandlers.end() || recorded == _abiVersions.end() || recorded->second.abiVersion == kNoAbiVersion) {
            return std::nullopt;
        }
        const auto versionsIt        = _versions.find(key);
        const auto isRecordedFactory = [&recorded](const TVersionHandler& entry) { return entry.createFunction == recorded->second.createFunction; };
        const bool heldByAnyVersion  = versionsIt != _versions.end() && std::ranges::any_of(versionsIt->second | std::views::values, isRecordedFactory);
        if (recorded->second.createFunction != handler->second.createFunction && !heldByAnyVersion) {
            return std::nullopt;
        }
        return recorded->second.abiVersion;
    }

    /// Moves every entry out and leaves the generation as it is. Until `restoreEntries()` puts the taken entries back,
    /// the registry holds only what is registered after this call.
    [[nodiscard]] Entries takeEntries() { return {.handlers = std::exchange(_blockTypeHandlers, {}), .abiVersions = std::exchange(_abiVersions, {}), .versions = std::exchange(_versions, {})}; }

    /// Puts back the entries `takeEntries()` returned. With `keepRegistered`, an entry registered since then stays and
    /// replaces a taken one under the same key. Without it, every such entry is dropped.
    void restoreEntries(Entries taken, bool keepRegistered) {
        if (keepRegistered) {
            for (auto& [key, handler] : _blockTypeHandlers) {
                taken.handlers.insert_or_assign(key, std::move(handler));
            }
            for (const auto& [key, recorded] : _abiVersions) {
                taken.abiVersions.insert_or_assign(key, recorded);
            }
            for (auto& [key, versions] : _versions) {
                taken.versions.insert_or_assign(key, std::move(versions));
            }
        }
        _blockTypeHandlers = std::move(taken.handlers);
        _abiVersions       = std::move(taken.abiVersions);
        _versions          = std::move(taken.versions);
    }

    std::string typeName(const std::shared_ptr<BlockModel>& block) {
        auto name = block->typeName();
        auto it   = _blockTypeHandlers.find(name);
        if (it != _blockTypeHandlers.end() && !it->second.alias.empty()) {
            return it->second.alias;
        }
        return std::string(name);
    }

    void merge(this_t& anotherRegistry) {
        if (this == std::addressof(anotherRegistry)) {
            return;
        }

        _blockTypeHandlers.insert(anotherRegistry._blockTypeHandlers.cbegin(), anotherRegistry._blockTypeHandlers.cend());
        _abiVersions.insert(anotherRegistry._abiVersions.cbegin(), anotherRegistry._abiVersions.cend());
        _versions.insert(anotherRegistry._versions.cbegin(), anotherRegistry._versions.cend());
    }
};

class BlockRegistry : public GeneralRegistry<BlockModel, BlockWrapper> {
    friend GNURADIO_EXPORT BlockRegistry& globalBlockRegistry(std::source_location location);
};

class SchedulerRegistry : public GeneralRegistry<SchedulerModel, SchedulerWrapper> {
    friend GNURADIO_EXPORT SchedulerRegistry& globalSchedulerRegistry(std::source_location location);
};

/**
 * @brief The entry `registerBlock<TBlock, OverrideName>()` would produce, for a factory the caller
 * owns.
 *
 * This is what a generated definition unit exports: it derives the key and the alias through the
 * same `meta::type_name<TBlock>()` and `makeRegistryAlias()` the `insert<TBlock>()` path uses, so a
 * registration through `insertBlockFactory()` is indistinguishable from the typed one.
 */
template<typename TBlock, meta::fixed_string OverrideName = "">
[[nodiscard]] BlockRegistration makeBlockRegistration(BlockFactory factory) {
    using namespace vir::literals;
    constexpr auto           name     = refl::class_name<TBlock>;
    constexpr auto           longname = refl::type_name<TBlock>;
    constexpr block::Version version  = block::versionOf<TBlock>();
    constexpr block::Status  status   = block::statusOf<TBlock>();
    if constexpr (OverrideName != "") {
        return {gr::meta::type_name<TBlock>(), makeRegistryAlias(OverrideName, {}), factory, version, status};
    } else if constexpr (name != longname) {
        constexpr auto tmpl = longname.substring(name.size + 1_cw, longname.size - 2_cw - name.size);
        return {gr::meta::type_name<TBlock>(), makeRegistryAlias(name, tmpl), factory, version, status};
    } else {
        return {gr::meta::type_name<TBlock>(), makeRegistryAlias(name, {}), factory, version, status};
    }
}

GNURADIO_EXPORT
SchedulerRegistry& globalSchedulerRegistry(std::source_location location = std::source_location::current());

} // namespace gr

extern "C" {
GNURADIO_EXPORT
gr::BlockRegistry* grGlobalBlockRegistry(std::source_location location = std::source_location::current());

GNURADIO_EXPORT
gr::SchedulerRegistry* grGlobalSchedulerRegistry(std::source_location location = std::source_location::current());
}

#endif // GNURADIO_BLOCK_REGISTRY_HPP
