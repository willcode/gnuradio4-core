#ifndef GNURADIO_PLUGIN_LOADER_HPP
#define GNURADIO_PLUGIN_LOADER_HPP

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BlockRegistry.hpp"

#include <gnuradio-4.0/BlockAttributes.hpp>
#include <gnuradio-4.0/DeviceListing.hpp>
#include <gnuradio-4.0/PluginMetadata.hpp>
#include <gnuradio-4.0/YamlPmt.hpp>

#ifdef INTERNAL_ENABLE_BLOCK_PLUGINS
#ifndef _WIN32
#include <dlfcn.h>
#endif

#include "Plugin.hpp"

#include <gnuradio-4.0/SharedState.hpp>
#endif

#include <gnuradio-4.0/Profiler.hpp>

namespace gr {

using namespace std::string_literals;
using namespace std::string_view_literals;

// Forward declaration needed for instantiateBlockFromYamlDefinition before PluginLoader is fully defined.
class PluginLoader;

/// The data cache directory in use, its origin, and the reason for each directory passed over.
struct DataCacheDirectory {
    enum class Origin : std::uint8_t { Environment, Compiled, User, None };

    std::string path; ///< the directory in use, empty with Origin::None
    Origin      origin = Origin::None;
    std::string compiled;       ///< the directory compiled in
    std::string whyNotCompiled; ///< why the compiled directory cannot be used, empty when it was not passed over
    std::string user;           ///< the user's cache directory, empty when it was not tried
    std::string whyNotUser;     ///< why the user's cache directory cannot be used, empty when it was not passed over
};

/**
 * @brief The data cache directory the plugin loader keeps remote assets in.
 *
 * The GR_DATA_CACHE_DIR environment variable names it when set and not empty. Otherwise it is `compiled` when that
 * directory exists and is writable or can be made, and the user's cache directory when that one can: `gnuradio4/cache`
 * under `$XDG_CACHE_HOME` when that is an absolute path, else under `$HOME/.cache`. With neither, caching is off. A
 * missing directory can be made when its nearest existing ancestor is a directory the process may write to. A path
 * through a broken symbolic link cannot be made. The call makes nothing; the loader makes the directory on first use.
 */
[[nodiscard]] DataCacheDirectory dataCacheDirectory(std::string_view compiled = GR_DATA_CACHE_DIR);

/**
 * @brief A registration a file offered while an earlier registration in the search order holds its key at its version.
 *
 * The search order is the block registry, which holds the program's own blocks and then the block libraries in the
 * order they loaded, then the plugins in the order they loaded, then the YAML definitions in the order they were read.
 * The first registration of a key at a version in that order holds it. A refused registration is not an error: the
 * load goes on, and the holder answers for that key and version.
 */
struct RefusedRegistration {
    std::string    key;
    block::Version version = block::kDefaultVersion;
    std::string    file;   ///< the file that offered the refused registration
    std::string    holder; ///< the file of the registration that holds the key at that version, empty where the linker names none
};

/**
 * @brief A device listing a file offered while an earlier listing in the search order holds its family word.
 *
 * The search order is the process's device listing registry, which holds the program's own listings and then the block
 * libraries' in the order they loaded, then the plugins' in the order they loaded. The first listing of a family word
 * in that order holds it, and a refused listing is not an error.
 */
struct RefusedDeviceListing {
    std::string family;
    std::string file;   ///< the file that offered the refused listing
    std::string holder; ///< the file of the listing that holds the family word, empty where the linker names none
};

namespace detail {

using gr::pmt::yaml::ParseError;

template<typename R>
R optionalMapAt(const auto& map, std::string_view key, auto defaultResult) {
    if (auto it = map.find(std::string(key)); it != map.cend()) {
        return it->second;
    } else {
        return defaultResult;
    }
}

inline std::string joinUri(const std::string& base, const std::string& file) {
    return base.empty()          ? file        //
           : base.ends_with('/') ? base + file //
                                 : base + '/' + file;
}

inline bool isRemoteUri(std::string_view uri) noexcept { return uri.starts_with("http://") || uri.starts_with("https://"); }

inline std::expected<std::string, ParseError> readUriToString(std::string_view uri) {
    const auto uriString = std::string(uri);
    if (isRemoteUri(uriString)) {
        return std::unexpected(ParseError{.message = "HTTP(S) asset loading is not available in gnuradio4-core"});
    }

    const auto    path = uriString.starts_with("file://") ? uriString.substr(7) : uriString;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::unexpected(ParseError{.message = std::format("Failed to read URI {}", uriString)});
    }
    std::ostringstream content;
    content << input.rdbuf();
    return content.str();
}

inline std::string uriToCacheFilename(std::string_view uri) {
    // FNV-1a 64-bit: deterministic across runs, collision-resistant, NAME_MAX-safe.
    constexpr std::uint64_t fnvOffset = 0xcbf29ce484222325ULL;
    constexpr std::uint64_t fnvPrime  = 0x100000001b3ULL;
    std::uint64_t           hash      = fnvOffset;
    for (char c : uri) {
        hash ^= static_cast<std::uint8_t>(c);
        hash *= fnvPrime;
    }
    return std::format("{:016x}", hash);
}

/**
 * @brief The role of the block a definition instantiates, from the stream ports its first block entry exports.
 *
 * A definition instantiates its first block entry, and that entry's graph lists what the result exports under
 * `exported_ports`. An exported entry whose direction is `INPUT` is an input and any other direction an output, as
 * the importer reads them. An entry whose inner port is a message port counts for neither: `registry` creates the
 * inner block with its default settings, and the port of that name states its kind. An entry that does not resolve
 * on such an instance counts as a stream port. The role is `block::roleFromPorts()` of the two port kinds, with
 * `isNotation` for a definition that declares `plane/notation`.
 */
[[nodiscard]] inline std::optional<block::Label> definitionRole(const property_map& definition, bool isNotation, const BlockRegistry& registry) {
    const auto find = []<typename TValue>(const property_map* map, std::string_view key, std::type_identity<TValue>) -> const TValue* {
        if (map == nullptr) {
            return nullptr;
        }
        const auto it = map->find(key);
        return it == map->cend() ? nullptr : it->second.get_if<TValue>();
    };
    const auto text = [](const property_map* map, std::string_view key) -> std::string_view {
        if (map == nullptr) {
            return {};
        }
        const auto it = map->find(key);
        return it == map->cend() ? std::string_view{} : it->second.value_or(std::string_view{});
    };

    const property_map* firstEntry = nullptr;
    if (const auto* blocks = find(&definition, "blocks", std::type_identity<Tensor<pmt::Value>>{}); blocks != nullptr) {
        for (const pmt::Value& entry : *blocks) {
            if (firstEntry = entry.get_if<property_map>(); firstEntry != nullptr) {
                break;
            }
        }
    }
    const property_map*       graph       = find(firstEntry, "graph", std::type_identity<property_map>{});
    const Tensor<pmt::Value>* innerBlocks = find(graph, "blocks", std::type_identity<Tensor<pmt::Value>>{});

    // an exported entry names its inner block by `unique_name`, or by `name` in a hand-written file
    const auto innerTypeOf = [&](std::string_view innerName) -> std::string_view {
        if (innerBlocks == nullptr) {
            return {};
        }
        for (const pmt::Value& entry : *innerBlocks) {
            const auto* inner = entry.get_if<property_map>();
            if (text(inner, "unique_name") == innerName || text(find(inner, "parameters", std::type_identity<property_map>{}), "name") == innerName) {
                return text(inner, "id");
            }
        }
        return {};
    };
    std::map<std::string_view, std::unique_ptr<BlockModel>, std::less<>> created;
    const auto                                                           isMessagePort = [&](std::string_view innerName, bool isInput, std::string_view portName) {
        if (innerName.empty() || portName.empty()) {
            return false;
        }
        auto [it, isNew] = created.try_emplace(innerName);
        if (isNew) {
            it->second = registry.create(innerTypeOf(innerName), property_map{});
        }
        if (it->second == nullptr) {
            return false;
        }
        const std::expected<DynamicPort*, Error> port = isInput ? it->second->dynamicInputPort(portName) : it->second->dynamicOutputPort(portName);
        return port.has_value() && !port::isStream((*port)->portMaskInfo());
    };

    bool hasInputs  = false;
    bool hasOutputs = false;
    if (const auto* ports = find(graph, "exported_ports", std::type_identity<Tensor<pmt::Value>>{}); ports != nullptr) {
        for (const pmt::Value& port : *ports) {
            const auto* fields = port.get_if<Tensor<pmt::Value>>();
            if (fields == nullptr || fields->size() != 4UZ) {
                continue;
            }
            const bool isInput = (*fields)[1].value_or(std::string_view{}) == "INPUT";
            if (isMessagePort((*fields)[0].value_or(std::string_view{}), isInput, (*fields)[2].value_or(std::string_view{}))) {
                continue;
            }
            hasInputs  = hasInputs || isInput;
            hasOutputs = hasOutputs || !isInput;
        }
    }
    return block::roleFromPorts(hasInputs, hasOutputs, isNotation);
}

/**
 * @brief The attributes map a definition declares under `definition_metadata.attributes`, with the role its ports read.
 *
 * The map is empty when the definition has no `attributes` key or when that key's value is not a map. A map value
 * reads as `block::attributesFromMap()` reads it, and the role is that of `definitionRole()`. A definition carries one
 * revision, so the map states `block::kDefaultVersion`. The loader adds one line to `rejected` for each entry the
 * reader rejects, for an `attributes` value that is not a map and for a `version` other than `kDefaultVersion`.
 */
[[nodiscard]] inline property_map definitionAttributes(const property_map& definition, const property_map& definitionMetadata, const BlockRegistry& registry, std::vector<std::string>& rejected) {
    const auto declaredIt = definitionMetadata.find("attributes");
    if (declaredIt == definitionMetadata.cend()) {
        return {};
    }
    const auto* declared = declaredIt->second.get_if<property_map>();
    if (declared == nullptr) {
        rejected.push_back(std::format("attributes: {} is not a map", declaredIt->second));
        return {};
    }
    std::vector<std::string> rejectedEntries;
    block::AttributesRead    read = block::attributesFromMap(*declared, registry.vocabulary(), rejectedEntries);
    for (const std::string& line : rejectedEntries) {
        rejected.push_back(std::format("attribute {}", line));
    }
    if (read.version != block::kDefaultVersion) {
        rejected.push_back(std::format("version: {} is not {}, the one revision a definition carries", read.version, block::kDefaultVersion));
        read.version = block::kDefaultVersion;
    }
    const std::optional<block::Label> role = definitionRole(definition, read.has(block::labels::plane::notation), registry);
    read.readRole                          = role.has_value() ? std::string(role->word) : std::string{};
    return block::attributesToMap(read);
}

/**
 * @brief The words a definition brings under `definition_metadata.vocabulary`.
 *
 * The value is a list of maps, each with `label` (a `class/word`), `meaning` (a string) and `physical` (a bool, false
 * when absent). The loader adds one line to `rejected` for a value that is not a list, an entry that is not a map and
 * a `label` that is not a well-formed `class/word`, and skips each.
 */
[[nodiscard]] inline block::Vocabulary definitionVocabulary(const property_map& definitionMetadata, std::vector<std::string>& rejected) {
    block::Vocabulary vocabulary;
    const auto        declaredIt = definitionMetadata.find("vocabulary");
    if (declaredIt == definitionMetadata.cend()) {
        return vocabulary;
    }
    const auto* entries = declaredIt->second.get_if<Tensor<pmt::Value>>();
    if (entries == nullptr) {
        rejected.push_back(std::format("vocabulary: {} is not a list", declaredIt->second));
        return vocabulary;
    }
    for (const pmt::Value& value : *entries) {
        const auto* entry = value.get_if<property_map>();
        if (entry == nullptr) {
            rejected.push_back(std::format("vocabulary: {} is not a map of label, meaning and physical", value));
            continue;
        }
        const auto             labelIt = entry->find("label");
        const std::string_view text    = labelIt == entry->cend() ? std::string_view{} : labelIt->second.value_or(std::string_view{});
        const auto             parsed  = block::parseLabel(text);
        if (!parsed.has_value()) {
            rejected.push_back(std::format("vocabulary: {}", parsed.error()));
            continue;
        }
        const auto meaningIt  = entry->find("meaning");
        const auto physicalIt = entry->find("physical");
        vocabulary.add(parsed->first, parsed->second, meaningIt == entry->cend() ? std::string_view{} : meaningIt->second.value_or(std::string_view{}), physicalIt != entry->cend() && physicalIt->second.value_or(false));
    }
    return vocabulary;
}

struct YamlDefinitionsLoader {
    struct Definition {
        gr::property_map   definition;
        gr_plugin_metadata metadata;
        gr::property_map   attributes{}; ///< see definitionAttributes()
        block::Vocabulary  vocabulary{}; ///< see definitionVocabulary()
        std::string        uri{};        ///< the file the definition was read from
    };

    /// the data cache directory in use, as dataCacheDirectory() chooses it; empty when caching is off
    static std::string assetsCacheDir() { return dataCacheDirectory().path; }

    std::unordered_map<std::string, Definition> _definitionForBlockName;

    /// every definition read, as its block type and its file, in the order they were read; a block type repeats where
    /// a later definition names it again
    std::vector<std::pair<std::string, std::string>> _offeredDefinitions;

    /// assets an index named that did not register; each was reported as it was skipped
    std::size_t _nSkippedAssets = 0UZ;

    [[nodiscard]] std::size_t nSkippedAssets() const noexcept { return _nSkippedAssets; }

    explicit YamlDefinitionsLoader(std::span<const std::string> uris, const BlockRegistry& registry) { loadBlockDefinitions(uris, registry); }

    void loadBlockDefinitions(std::span<const std::string> uris, const BlockRegistry& registry) {
        // the directory is chosen and made on first use, so a run that reaches no remote asset makes none and
        // says nothing about a cache it never needed
        std::filesystem::path cacheDir;
        std::optional<bool>   cacheReady;
        auto                  cacheAvailable = [&] {
            if (!cacheReady.has_value()) {
                const DataCacheDirectory chosen = dataCacheDirectory();
                if (chosen.path.empty()) {
                    cacheReady = false;
                    std::println(stderr, "warning: no plugin cache directory can be used ({} cannot be used: {}; {}); caching disabled; set GR_DATA_CACHE_DIR to a writable directory", chosen.compiled, chosen.whyNotCompiled, chosen.user.empty() ? chosen.whyNotUser : std::format("{} cannot be used: {}", chosen.user, chosen.whyNotUser));
                    return false;
                }
                cacheDir = std::filesystem::path(chosen.path) / "asset_cache";
                std::error_code createEc;
                std::filesystem::create_directories(cacheDir, createEc);
                cacheReady = !createEc && std::filesystem::is_directory(cacheDir);
                if (!*cacheReady) {
                    std::println(stderr, "warning: plugin cache directory {} cannot be made ({}); caching disabled; set GR_DATA_CACHE_DIR to a writable directory", cacheDir.string(), createEc ? createEc.message() : "not a directory");
                } else if (chosen.origin == DataCacheDirectory::Origin::User) {
                    std::println(stderr, "note: plugin cache directory {} in use, because the compiled {} cannot be used: {}", chosen.path, chosen.compiled, chosen.whyNotCompiled);
                }
            }
            return *cacheReady;
        };

        auto getMapField = []<typename R>(const auto& map, const auto& key, const R& defaultValue) {
            auto it = map.find(key);
            if (it == map.cend()) {
                return defaultValue;

            } else {
                return it->second.value_or(defaultValue);
            }
        };

        for (const auto& uriBase : uris) {
            // Note: If all this was expected-based, this could have been a chain of and_then calls
            const auto indexContent = readUriToString(joinUri(uriBase, "index.yaml"));
            if (!indexContent) {
                continue;
            }
            const auto indexMap = gr::pmt::yaml::deserialize(*indexContent);
            if (!indexMap) {
                continue;
            }
            const auto assetsList = getMapField(*indexMap, "assets", gr::Tensor<gr::pmt::Value>{});
            for (const gr::pmt::Value& assetEntry : assetsList) {
                const auto* assetMap = assetEntry.get_if<pmt::Value::Map>();
                if (!assetMap) {
                    continue;
                }
                const auto file = getMapField(*assetMap, "file", std::string());
                if (file.empty()) {
                    continue;
                }

                const auto blockUri = joinUri(uriBase, file);

                std::expected<std::string, ParseError> blockContent;
                // Only a remote asset is cached, and its copy is valid for exactly the `modified` stamp it was
                // taken at: that stamp is written to a sidecar and compared as text, so the decision is between
                // two versions of the same thing. A local asset is read straight from disk — copying a file that
                // is already there buys nothing, and the copy is the only thing that can fall behind it.
                if (isRemoteUri(blockUri) && cacheAvailable()) {
                    const auto modified      = getMapField(*assetMap, "modified", "undefined"s);
                    const auto cachePath     = cacheDir / uriToCacheFilename(blockUri);
                    const auto versionPath   = std::filesystem::path(cachePath).replace_extension(".version");
                    const auto cachedVersion = readUriToString(versionPath.string());
                    if (cachedVersion && *cachedVersion == modified) {
                        blockContent = readUriToString(cachePath.string());
                    } else {
                        blockContent = readUriToString(blockUri);
                        if (blockContent) {
                            // the stamp is written last, so an interrupted write leaves a miss rather than a
                            // fresh stamp over stale content
                            if (std::ofstream body(cachePath, std::ios::binary); body) {
                                body << *blockContent;
                                body.close();
                                if (std::ofstream version(versionPath); version) {
                                    version << modified;
                                }
                            }
                        }
                    }
                } else {
                    blockContent = readUriToString(blockUri);
                }
                // a skip is reported and counted where it happens: a definition that fails to
                // register is otherwise indistinguishable from one nobody listed, and the first
                // sign of it is a registry miss somewhere else entirely
                if (!blockContent) {
                    ++_nSkippedAssets;
                    std::println("warning: block definition {} skipped: could not be read ({})", blockUri, blockContent.error().message);
                    continue;
                }

                auto blockMap = gr::pmt::yaml::deserialize(*blockContent);
                if (!blockMap) {
                    ++_nSkippedAssets;
                    std::println("warning: block definition {} skipped: not valid YAML ({}, line {})", blockUri, blockMap.error().message, blockMap.error().line);
                    continue;
                }

                const auto meta  = getMapField(*blockMap, "definition_metadata", gr::property_map{});
                auto       field = [&](const auto& key) {
                    const auto it = meta.find(std::string(key));
                    return it != meta.end() ? it->second.value_or(std::string{}) : std::string{};
                };
                gr_plugin_metadata metadata{
                    .plugin_name    = field("plugin_name"),    //
                    .plugin_author  = field("plugin_author"),  //
                    .plugin_license = field("plugin_license"), //
                    .plugin_version = field("plugin_version"),
                    .block_type     = field("block_type"), //
                };

                if (metadata.block_type.empty()) {
                    ++_nSkippedAssets;
                    std::println("warning: block definition {} skipped: definition_metadata carries no block_type", blockUri);
                    continue;
                }

                // a rejected attribute is reported on stderr, and the definition registers regardless
                std::vector<std::string> rejected;
                gr::property_map         attributes = definitionAttributes(*blockMap, meta, registry, rejected);
                block::Vocabulary        vocabulary = definitionVocabulary(meta, rejected);
                for (const std::string& line : rejected) {
                    std::println(stderr, "warning: block definition {} ({}): {}", metadata.block_type, blockUri, line);
                }

                // the first definition of a block type holds it, and a later one is only listed as offered
                _offeredDefinitions.emplace_back(metadata.block_type, blockUri);
                auto blockType = metadata.block_type;
                _definitionForBlockName.try_emplace(std::move(blockType), Definition{std::move(*blockMap), std::move(metadata), std::move(attributes), std::move(vocabulary), blockUri});
            }
        }
    }

    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& offeredDefinitions() const noexcept { return _offeredDefinitions; }

    std::optional<Definition> definitionForBlockName(std::string_view name) const { //
        return detail::optionalMapAt<std::optional<Definition>>(_definitionForBlockName, name, std::nullopt);
    }

    /// the attributes map of the definition registered as `name`, empty when it declares none; nothing when no
    /// definition carries the name
    [[nodiscard]] std::optional<property_map> attributesForBlockName(std::string_view name) const {
        const auto it = _definitionForBlockName.find(std::string(name));
        return it == _definitionForBlockName.cend() ? std::nullopt : std::optional<property_map>{it->second.attributes};
    }

    /// the attributes map of `version` of the definition registered as `name`, which holds `block::kDefaultVersion`
    /// alone
    [[nodiscard]] std::optional<property_map> attributesForBlockName(std::string_view name, block::Version version) const { //
        return version == block::kDefaultVersion ? attributesForBlockName(name) : std::nullopt;
    }

    /// the words every definition brings
    [[nodiscard]] block::Vocabulary vocabulary() const {
        block::Vocabulary merged;
        for (const auto& entry : _definitionForBlockName) {
            merged.merge(entry.second.vocabulary);
        }
        return merged;
    }
};

/// builds the block a YAML definition describes; an error carries the definition's refusal, and a setting refused inside
/// the definition throws `settings::RefusedSettings`
std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiateBlockFromYamlDefinition(gr::PluginLoader& loader, const YamlDefinitionsLoader::Definition& def, const property_map& parameters = {});

/**
 * @brief Instantiates the one version a caller named, or says why it could not.
 *
 * A pin that cannot be honored is reported rather than rounded to a neighboring version, and the reason
 * names the versions that are registered wherever the loader can reach them, a plugin's own registry
 * included. A YAML definition carries one revision, `block::kDefaultVersion`.
 */
template<typename TLoader>
std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiatePinnedOrError(TLoader& loader, std::string_view name, block::Version version, const property_map& params) {
    if (auto result = loader.instantiatePinned(name, version, params)) {
        return result;
    }
    if (const std::vector<block::Version> known = loader.blockVersions(name); !known.empty()) {
        return std::unexpected(gr::Error(std::format("'{}' is registered, but not as version {}; registered versions: {}", name, version, gr::join(known, ", "))));
    }
    if (version != block::kDefaultVersion) {
        return std::unexpected(gr::Error(std::format("'{}' is not in the block registry, so it has no version {}", name, version)));
    }
    return loader.instantiate(name, params);
}

} // namespace detail

#ifdef INTERNAL_ENABLE_BLOCK_PLUGINS
// Plugins are not supported on WASM

namespace detail {
// Minimal shared-library shim, so that PluginHandler itself stays free of platform #ifdefs.
#ifdef _WIN32
// defined in PluginLoader.cpp, so that this header does not include windows.h
[[nodiscard]] void*       openSharedLibrary(const char* path) noexcept;
[[nodiscard]] void*       findSharedLibrarySymbol(void* handle, const char* name) noexcept;
void                      closeSharedLibrary(void* handle) noexcept;
[[nodiscard]] std::string lastSharedLibraryError();
/// the file the dynamic linker holds `address` in, empty when it names none
[[nodiscard]] std::string fileHoldingCode(const void* address);
#else
[[nodiscard]] inline void* openSharedLibrary(const char* path) noexcept {
#ifdef __APPLE__
    return ::dlopen(path, RTLD_LAZY | RTLD_GLOBAL);
#else
    return ::dlopen(path, RTLD_LAZY | RTLD_LOCAL);
#endif
}
[[nodiscard]] inline void*       findSharedLibrarySymbol(void* handle, const char* name) noexcept { return ::dlsym(handle, name); }
inline void                      closeSharedLibrary(void* handle) noexcept { ::dlclose(handle); }
[[nodiscard]] inline std::string lastSharedLibraryError() {
    const char* reason = ::dlerror();
    return reason == nullptr ? std::string{} : std::string(reason);
}
[[nodiscard]] inline std::string fileHoldingCode(const void* address) {
    Dl_info info{};
    if (address == nullptr || dladdr(address, &info) == 0 || info.dli_fname == nullptr) {
        return {};
    }
    return std::string(info.dli_fname);
}
#endif
} // namespace detail

using plugin_create_function_t  = void (*)(gr_plugin_base**);
using plugin_destroy_function_t = void (*)(gr_plugin_base*);

/// the file extensions a plugin directory scan opens; a name that only contains one, `libfoo.so.1`, is reported instead
#if defined(_WIN32)
inline constexpr std::array<std::string_view, 1> kLibraryExtensions{".dll"};
#elif defined(__APPLE__)
inline constexpr std::array<std::string_view, 2> kLibraryExtensions{".so", ".dylib"};
#else
inline constexpr std::array<std::string_view, 1> kLibraryExtensions{".so"};
#endif

namespace detail {

/// the versions `plugin` offers under `name`, and `block::kDefaultVersion` for a plugin that states none
[[nodiscard]] inline std::vector<block::Version> offeredVersions(const gr_plugin_base& plugin, std::string_view name) {
    std::vector<block::Version> versions = plugin.blockVersions(name);
    if (versions.empty()) {
        versions.push_back(block::kDefaultVersion);
    }
    return versions;
}

} // namespace detail

class PluginHandler {
private:
    void*                     _dl_handle  = nullptr;
    plugin_create_function_t  _create_fn  = nullptr;
    plugin_destroy_function_t _destroy_fn = nullptr;
    gr_plugin_base*           _instance   = nullptr;
    bool                      _keepMapped = false;

    std::string _status;

    /// destroys the plugin instance, leaving the library mapped
    void releaseInstance() {
        if (_instance && _destroy_fn) {
            _destroy_fn(_instance);
            _instance = nullptr;
        }
    }

    void release() {
        releaseInstance();

        if (_dl_handle && !_keepMapped) {
            detail::closeSharedLibrary(_dl_handle);
            _dl_handle = nullptr;
        }
    }

public:
    PluginHandler() = default;

    explicit PluginHandler(const std::string& plugin_file) {
        _dl_handle = detail::openSharedLibrary(plugin_file.c_str());
        if (!_dl_handle) {
            // the linker's reason: a missing library, a versioned name the installation lacks, an undefined symbol
            const std::string reason = detail::lastSharedLibraryError();
            _status                  = reason.empty() ? "Failed to load the plugin file" : std::format("Failed to load the plugin file: {}", reason);
            return;
        }

        // A library in the process's record of refusals is refused with the recorded reason, and the handler prints the
        // recorded warning again. Its static initializers ran at its first load and do not run again.
        if (std::optional<detail::RefusedLibrary> refusal = detail::refusedLibrary(_dl_handle); refusal.has_value()) {
            if (!refusal->warning.empty()) {
                std::println(stderr, "{}", refusal->warning);
            }
            _status    = std::move(refusal->reason);
            _dl_handle = nullptr;
            return;
        }

        // FIXME: Casting a void* to function-pointer is UB in C++. Yes "… 'dlsym' is not C++ and therefore we can do
        // whateever …". But we don't need to. Simply have a single 'extern "C"' symbol in the plugin which is an object
        // storing two function pointers. Then we need a single cast from the 'dlsym' result to an aggregate type and
        // can then extract the two function pointers from it. That's simpler and more likely to be conforming C++.
        _create_fn = reinterpret_cast<plugin_create_function_t>(detail::findSharedLibrarySymbol(_dl_handle, "gr_plugin_make"));
        if (!_create_fn) {
            _status = "Failed to load symbol gr_plugin_make";
            return;
        }

        _destroy_fn = reinterpret_cast<plugin_destroy_function_t>(detail::findSharedLibrarySymbol(_dl_handle, "gr_plugin_free"));
        if (!_destroy_fn) {
            _status = "Failed to load symbol gr_plugin_free";
            return;
        }

        _create_fn(&_instance);
        if (!_instance) {
            _status = "Failed to create an instance of the plugin";
            return;
        }

        if (const std::uint8_t pluginAbiVersion = _instance->abiVersion(); pluginAbiVersion != GR_PLUGIN_CURRENT_ABI_VERSION) {
            // A refused plugin gives up its handle here rather than at the end of the load. The load then cannot take
            // it for one of the shared objects that register blocks without carrying a plugin interface.
            std::string reason  = std::format("plugin ABI version {} does not match the host's plugin ABI version {}", pluginAbiVersion, GR_PLUGIN_CURRENT_ABI_VERSION);
            std::string warning = std::format("warning: plugin {} not loaded: {}", plugin_file, reason);
            std::println(stderr, "{}", warning);
            refuse(std::move(reason), std::move(warning));
            return;
        }
    }

    PluginHandler(const PluginHandler& other)            = delete;
    PluginHandler& operator=(const PluginHandler& other) = delete;

    PluginHandler(PluginHandler&& other) noexcept : _dl_handle(std::exchange(other._dl_handle, nullptr)), _create_fn(std::exchange(other._create_fn, nullptr)), _destroy_fn(std::exchange(other._destroy_fn, nullptr)), _instance(std::exchange(other._instance, nullptr)), _keepMapped(std::exchange(other._keepMapped, false)) {}

    PluginHandler& operator=(PluginHandler&& other) noexcept {
        auto tmp = std::move(other);
        std::swap(_dl_handle, tmp._dl_handle);
        std::swap(_create_fn, tmp._create_fn);
        std::swap(_destroy_fn, tmp._destroy_fn);
        std::swap(_instance, tmp._instance);
        std::swap(_keepMapped, tmp._keepMapped);
        return *this;
    }

    ~PluginHandler() { release(); }

    explicit operator bool() const { return _instance; }

    /// whether this handler holds the library's handle
    [[nodiscard]] bool isLoaded() const noexcept { return _dl_handle != nullptr; }

    /// whether the handler found `gr_plugin_make` in the library it holds; false when it holds none
    [[nodiscard]] bool hasPluginEntryPoint() const noexcept { return _dl_handle != nullptr && _create_fn != nullptr; }

    /**
     * @brief Gives up the unload: the library stays mapped for the lifetime of the process.
     *
     * A library whose static initializers registered blocks or schedulers leaves factory pointers into its own
     * code in the registries, and those outlive every handle to it. A plugin that a loader admits is kept the same way:
     * the blocks, schedulers, pools, tasks and compute providers that its code builds can outlive the loader.
     * A shared object that is neither, and registered no block, scheduler or device listing, is kept as well: its
     * static initializers may have registered a pool or a compute provider, and no registry removes those.
     */
    void keepMapped() noexcept { _keepMapped = true; }

    /**
     * @brief Refuses the library for the whole process: the handle is given up without the unload, the library stays
     * mapped for the lifetime of the process, and isLoaded() is false.
     *
     * Every file that the loader opens and does not keep is left this way. The static initializers of such a file may
     * have registered a pool or a compute provider that points into its code, and neither the pool manager nor the
     * compute registry removes an entry. A later dlopen of the file returns the same handle, and the file's static
     * initializers do not run again. The process records the handle with the reason and the warning the caller
     * printed, which is empty when it printed none. Every later handler of that handle refuses it with the same reason
     * and prints the same warning.
     */
    void refuse(std::string reason, std::string warning = {}) {
        _status = std::move(reason);
        releaseInstance();
        if (_dl_handle) {
            detail::recordRefusedLibrary(_dl_handle, {.reason = _status, .warning = std::move(warning)});
            _dl_handle = nullptr;
        }
    }

    [[nodiscard]] const std::string& status() const { return _status; }

    auto* operator->() const { return _instance; }
};

class PluginLoader {
public:
    /**
     * @brief A shared object that is not a plugin but registered blocks or schedulers, or offered a device listing, when
     * it loaded.
     *
     * It carries no `gr_plugin_make`; its entries reach the registries from static initializers, and it is kept
     * mapped for the lifetime of the process because those entries point into its code. A shared object that
     * registered a block or a scheduler at another plugin ABI version, or at none, is refused instead. The loader
     * drops its entries and its handle and reports it among the failed plugins, and the file stays mapped. A plugin
     * whose load registered such a block or scheduler is refused the same way.
     */
    struct BlockLibrary {
        std::string              file;
        std::size_t              nBlockRegistrations     = 0UZ;
        std::size_t              nSchedulerRegistrations = 0UZ;
        std::vector<std::string> blockTypes{};          ///< the keys it added to the block registries, sorted
        std::size_t              nDeviceListings = 0UZ; ///< the family words it added to the device listing registry
    };

    /// A shared object that loaded as a plugin.
    struct PluginFile {
        std::string              file;
        std::vector<std::string> blockTypes{}; ///< the keys no registry and no earlier plugin held when it loaded, sorted
    };

private:
    detail::YamlDefinitionsLoader                _yamlRegistry;
    std::vector<PluginHandler>                   _pluginHandlers;
    std::vector<PluginFile>                      _pluginFiles; // one entry for each entry of _pluginHandlers
    std::vector<BlockLibrary>                    _blockLibraries;
    std::vector<std::string>                     _skippedFiles;
    std::vector<std::string>                     _ordinaryLibraries;
    std::unordered_map<std::string, std::string> _failedPlugins;
    std::unordered_set<std::string>              _loadedPluginFiles;
    std::unordered_set<std::string>              _searchedDirectories;
    std::map<std::string, std::string>           _failedDirectories;

    /// per key and version, the first plugin that offered it
    std::map<std::string, std::map<block::Version, gr_plugin_base*>, std::less<>> _pluginForBlockName;
    std::unordered_map<std::string, gr_plugin_base*>                              _pluginForSchedulerName;

    /// the refusals the registries recorded while a file loaded, each with that file
    std::vector<RefusedRegistration> _registryRefusals;
    /// the device listing refusals the process's registry recorded while a file loaded, each with that file
    std::vector<RefusedDeviceListing> _deviceListingRefusals;

    BlockRegistry*     _registry;
    SchedulerRegistry* _schedulerRegistry;

    /// the plugin that holds `name` at `version` among the plugins, null when none does
    gr_plugin_base* pluginFor(std::string_view name, block::Version version) const {
        const auto versions = _pluginForBlockName.find(name);
        if (versions == _pluginForBlockName.cend()) {
            return nullptr;
        }
        const auto held = versions->second.find(version);
        return held == versions->second.cend() ? nullptr : held->second;
    }

    /// the newest version of `name` the registry or a plugin holds
    [[nodiscard]] std::optional<block::Version> newestVersion(std::string_view name) const {
        std::optional<block::Version> newest = _registry->newestVersion(name);
        if (const auto versions = _pluginForBlockName.find(name); versions != _pluginForBlockName.cend() && !versions->second.empty()) {
            const block::Version pluginNewest = std::prev(versions->second.cend())->first;
            newest                            = newest.has_value() ? std::max(*newest, pluginNewest) : pluginNewest;
        }
        return newest;
    }

    /// the file `plugin` was loaded from
    [[nodiscard]] std::string fileOf(const gr_plugin_base* plugin) const {
        for (std::size_t i = 0UZ; i < _pluginHandlers.size(); ++i) {
            if (_pluginHandlers[i].operator->() == plugin) {
                return _pluginFiles[i].file;
            }
        }
        return {};
    }

    /// the file that holds the code at `address`: the path this loader opened it under, or the linker's name for a file
    /// this loader did not load. On Windows the two differ in spelling (separators, the drive letter's case).
    [[nodiscard]] std::string fileHolding(const void* address) const {
        std::string named = detail::fileHoldingCode(address);
        if (named.empty()) {
            return named;
        }
        std::vector<std::string_view> loadedFiles;
        for (const BlockLibrary& library : _blockLibraries) {
            loadedFiles.push_back(library.file);
        }
        for (const PluginFile& plugin : _pluginFiles) {
            loadedFiles.push_back(plugin.file);
        }
        if (std::ranges::contains(loadedFiles, named)) {
            return named;
        }
        const auto sameFile = [&named](std::string_view file) {
            std::error_code ec;
            return std::filesystem::equivalent(std::filesystem::path(file), std::filesystem::path(named), ec) && !ec;
        };
        const auto loaded = std::ranges::find_if(loadedFiles, sameFile);
        return loaded == loadedFiles.end() ? named : std::string(*loaded);
    }

    /// the file of the registration that holds `name` at `version` in the search order, empty when none holds it or the
    /// linker names no file
    [[nodiscard]] std::string holderFile(std::string_view name, block::Version version) const {
        if (const BlockRegistry::Factory factory = _registry->factoryFor(name, version); factory != nullptr) {
            return fileHolding(std::bit_cast<const void*>(factory));
        }
        if (const gr_plugin_base* plugin = pluginFor(name, version); plugin != nullptr) {
            return fileOf(plugin);
        }
        if (const auto definition = _yamlRegistry._definitionForBlockName.find(std::string(name)); version == block::kDefaultVersion && definition != _yamlRegistry._definitionForBlockName.cend()) {
            return definition->second.uri;
        }
        return {};
    }

    /// how many refusals each registry a load can reach holds: this loader's block and scheduler registries, then the
    /// process-wide pair where they differ from them, then the process's device listing registry
    [[nodiscard]] std::array<std::size_t, 5UZ> refusalMarks() const {
        const BlockRegistry&     globalBlocks     = gr::globalBlockRegistry();
        const SchedulerRegistry& globalSchedulers = gr::globalSchedulerRegistry();
        return {_registry->refused().size(), _schedulerRegistry->refused().size(), &globalBlocks != _registry ? globalBlocks.refused().size() : 0UZ, &globalSchedulers != _schedulerRegistry ? globalSchedulers.refused().size() : 0UZ, gr::globalDeviceListingRegistry().refused().size()};
    }

    /// records as `file`'s each refusal the registries made after `marks`, and returns how many there were
    std::size_t recordRefusals(const std::array<std::size_t, 5UZ>& marks, const std::string& file) {
        const std::size_t before = _registryRefusals.size() + _deviceListingRefusals.size();
        const auto        record = [this, &file](const auto& registry, std::size_t from) {
            const auto& refused = registry.refused();
            for (std::size_t i = from; i < refused.size(); ++i) {
                _registryRefusals.push_back({.key = refused[i].key, .version = refused[i].version, .file = file, .holder = fileHolding(std::bit_cast<const void*>(refused[i].holder))});
            }
        };
        record(*_registry, marks[0UZ]);
        record(*_schedulerRegistry, marks[1UZ]);
        if (const BlockRegistry& global = gr::globalBlockRegistry(); &global != _registry) {
            record(global, marks[2UZ]);
        }
        if (const SchedulerRegistry& global = gr::globalSchedulerRegistry(); &global != _schedulerRegistry) {
            record(global, marks[3UZ]);
        }
        const auto& listingRefusals = gr::globalDeviceListingRegistry().refused();
        for (std::size_t i = marks[4UZ]; i < listingRefusals.size(); ++i) {
            _deviceListingRefusals.push_back({.family = listingRefusals[i].family, .file = file, .holder = fileHolding(std::bit_cast<const void*>(listingRefusals[i].holder))});
        }
        return _registryRefusals.size() + _deviceListingRefusals.size() - before;
    }

    gr_plugin_base* pluginForSchedulerName(std::string_view name) const { //
        return detail::optionalMapAt<gr_plugin_base*>(_pluginForSchedulerName, name, nullptr);
    }

    /**
     * @brief Sets the entries of the registries a load can reach aside while one file loads, and puts them back after.
     *
     * The registries then hold exactly what the file registered, whichever copy of the registry code inserted it.
     * `restore(true)` files each of those entries after the earlier ones, so an earlier registration of a key at a
     * version holds it and the file's is refused. `restore(false)` drops those entries, and a file the loader refuses
     * offers none of them. The device listings stay in place, because an earlier listing holds its family word against
     * the file's. `restore(false)` drops the listings and the refusals the file added.
     */
    class SetAsideRegistrations {
        std::vector<std::pair<BlockRegistry*, BlockRegistry::Entries>>         _blocks;
        std::vector<std::pair<SchedulerRegistry*, SchedulerRegistry::Entries>> _schedulers;
        DeviceListingRegistry&                                                 _deviceListings;
        std::size_t                                                            _nListingsBefore;
        std::size_t                                                            _nOfferedBefore;
        std::size_t                                                            _nRefusedBefore;
        bool                                                                   _restored = false;

    public:
        SetAsideRegistrations(const std::vector<BlockRegistry*>& blockRegistries, const std::vector<SchedulerRegistry*>& schedulerRegistries, DeviceListingRegistry& deviceListings) : _deviceListings(deviceListings), _nListingsBefore(deviceListings._listings.size()), _nOfferedBefore(deviceListings._nOffered), _nRefusedBefore(deviceListings._refused.size()) {
            for (BlockRegistry* registry : blockRegistries) {
                _blocks.emplace_back(registry, registry->takeEntries());
            }
            for (SchedulerRegistry* registry : schedulerRegistries) {
                _schedulers.emplace_back(registry, registry->takeEntries());
            }
        }

        SetAsideRegistrations(const SetAsideRegistrations&)            = delete;
        SetAsideRegistrations& operator=(const SetAsideRegistrations&) = delete;
        SetAsideRegistrations(SetAsideRegistrations&&)                 = delete;
        SetAsideRegistrations& operator=(SetAsideRegistrations&&)      = delete;

        ~SetAsideRegistrations() { restore(false); }

        template<typename TRegistry>
        [[nodiscard]] static std::optional<std::string> abiMismatchIn(const std::vector<std::pair<TRegistry*, typename TRegistry::Entries>>& registries, std::string_view kind) {
            for (const auto& [registry, taken] : registries) {
                for (const std::string& key : registry->keys()) {
                    const std::optional<std::uint8_t> abiVersion = registry->abiVersion(key);
                    if (!abiVersion.has_value()) {
                        return std::format("{} {} carries no plugin ABI version; the host's plugin ABI version is {}", kind, key, GR_PLUGIN_CURRENT_ABI_VERSION);
                    }
                    if (*abiVersion != GR_PLUGIN_CURRENT_ABI_VERSION) {
                        return std::format("{} {} has plugin ABI version {}, which does not match the host's plugin ABI version {}", kind, key, *abiVersion, GR_PLUGIN_CURRENT_ABI_VERSION);
                    }
                }
            }
            return std::nullopt;
        }

        /// the reason to refuse the file, when it registered a block or a scheduler at another plugin ABI version or at
        /// none
        [[nodiscard]] std::optional<std::string> abiMismatch() const {
            if (std::optional<std::string> mismatch = abiMismatchIn(_blocks, "block"); mismatch.has_value()) {
                return mismatch;
            }
            return abiMismatchIn(_schedulers, "scheduler");
        }

        /// whether the file offered a device listing, held or not
        [[nodiscard]] bool offeredDeviceListing() const noexcept { return _deviceListings._nOffered != _nOfferedBefore; }

        void restore(bool keepRegistered) {
            if (std::exchange(_restored, true)) {
                return;
            }
            for (auto& [registry, taken] : _blocks) {
                registry->restoreEntries(std::move(taken), keepRegistered);
            }
            for (auto& [registry, taken] : _schedulers) {
                registry->restoreEntries(std::move(taken), keepRegistered);
            }
            if (!keepRegistered && _deviceListings._listings.size() > _nListingsBefore) {
                _deviceListings._listings.resize(_nListingsBefore);
            }
            if (!keepRegistered && _deviceListings._refused.size() > _nRefusedBefore) {
                _deviceListings._refused.resize(_nRefusedBefore);
            }
        }
    };

    /// The registries a load can reach. A library registers into the process-wide registries rather than the pair
    /// this loader was handed, so both are reached when they differ.
    template<typename TRegistry>
    [[nodiscard]] static std::vector<TRegistry*> reachableRegistries(TRegistry* handed, TRegistry& global) {
        if (&global == handed) {
            return {handed};
        }
        return {handed, &global};
    }

    /// How many registrations the registries a load can reach have taken. A registration that replaces a key an
    /// earlier library registered leaves the entry count where it was.
    [[nodiscard]] std::pair<std::size_t, std::size_t> registryGenerations() const {
        std::size_t blockGeneration = 0UZ;
        for (const BlockRegistry* registry : reachableRegistries(_registry, gr::globalBlockRegistry())) {
            blockGeneration += registry->generation();
        }
        std::size_t schedulerGeneration = 0UZ;
        for (const SchedulerRegistry* registry : reachableRegistries(_schedulerRegistry, gr::globalSchedulerRegistry())) {
            schedulerGeneration += registry->generation();
        }
        return {blockGeneration, schedulerGeneration};
    }

    /// the device listing that holds each family word in the search order, with the file it came from: the process's
    /// registry first, then the plugins' own in the order they loaded
    [[nodiscard]] std::vector<std::pair<DeviceListing, std::string>> heldDeviceListings() const {
        std::vector<std::pair<DeviceListing, std::string>> held;
        for (const DeviceListing& listing : gr::globalDeviceListingRegistry().listings()) {
            held.emplace_back(listing, fileHolding(std::bit_cast<const void*>(listing.listUnits)));
        }
        for (std::size_t i = 0UZ; i < _pluginHandlers.size(); ++i) {
            for (DeviceListing& listing : _pluginHandlers[i]->deviceListings()) {
                if (std::ranges::none_of(held, [&listing](const auto& entry) { return entry.first.family == listing.family; })) {
                    held.emplace_back(std::move(listing), _pluginFiles[i].file);
                }
            }
        }
        return held;
    }

    /// the keys of the block registries a load can reach, sorted and without repeats
    [[nodiscard]] std::vector<std::string> registryKeys() const {
        std::vector<std::string> keys = _registry->keys();
        if (BlockRegistry& global = gr::globalBlockRegistry(); &global != _registry) {
            std::ranges::copy(global.keys(), std::back_inserter(keys));
        }
        std::ranges::sort(keys);
        keys.erase(std::ranges::unique(keys).begin(), keys.end());
        return keys;
    }

public:
    PluginLoader(BlockRegistry& registry, SchedulerRegistry& scheduler_registry, std::span<const std::string> paths) : _yamlRegistry({}, registry), _registry(&registry), _schedulerRegistry(&scheduler_registry) { loadDirectories(paths); }

    /// Searches each directory for YAML block definitions and then for shared objects. A directory searched before, by
    /// the constructor or an earlier call, is not searched again, and a file opened before is not opened again. A
    /// directory the file system does not let the search read is recorded in failedDirectories(), and the search goes
    /// on with the next one.
    void loadDirectories(std::span<const std::string> paths) {
        std::vector<std::string> unsearched;
        for (const std::string& path : paths) {
            if (_searchedDirectories.insert(path).second) {
                unsearched.push_back(path);
            }
        }
        _yamlRegistry.loadBlockDefinitions(unsearched, *_registry);

        for (const auto& pathStr : unsearched) {
            const std::filesystem::path        directory(pathStr);
            std::error_code                    error;
            const std::filesystem::file_status status = std::filesystem::status(directory, error);
            if (status.type() == std::filesystem::file_type::not_found) {
                continue;
            }
            if (error) {
                _failedDirectories[pathStr] = error.message();
                continue;
            }
            if (!std::filesystem::is_directory(status)) {
                continue;
            }

            std::filesystem::directory_iterator entries(directory, error);
            for (; !error && entries != std::filesystem::directory_iterator{}; entries.increment(error)) {
                const std::filesystem::directory_entry& file     = *entries;
                const std::filesystem::path&            path     = file.path();
                const std::string                       fileName = path.filename().string();

                std::error_code typeError;
                if (!file.is_regular_file(typeError) || !std::ranges::contains(kLibraryExtensions, path.extension().string())) {
                    if (std::ranges::any_of(kLibraryExtensions, [&fileName](std::string_view extension) { return fileName.contains(extension); })) {
                        _skippedFiles.push_back(path.string());
                    }
                    continue;
                }

                auto fileString = path.string();
                if (_loadedPluginFiles.contains(fileString)) {
                    continue;
                }
                _loadedPluginFiles.insert(fileString);

                const auto [blockGenerationBefore, schedulerGenerationBefore] = registryGenerations();
                const std::vector<std::string>     keysBefore                 = registryKeys();
                const std::array<std::size_t, 5UZ> refusalsBefore             = refusalMarks();
                const std::size_t                  nListingsBefore            = gr::globalDeviceListingRegistry().listings().size();
                SetAsideRegistrations              registrations(reachableRegistries(_registry, gr::globalBlockRegistry()), reachableRegistries(_schedulerRegistry, gr::globalSchedulerRegistry()), gr::globalDeviceListingRegistry());

                if (PluginHandler handler(fileString); handler) {
                    if (std::optional<std::string> mismatch = registrations.abiMismatch(); mismatch.has_value()) {
                        registrations.restore(false);
                        std::string warning = std::format("warning: plugin {} not loaded: {}", fileString, *mismatch);
                        std::println(stderr, "{}", warning);
                        handler.refuse(std::move(*mismatch), std::move(warning));
                        _failedPlugins[fileString] = handler.status();
                        continue;
                    }
                    handler.keepMapped();

                    // each version of a key goes to the first plugin that offers it; the registry precedes every plugin
                    // at lookup and in refusedRegistrations()
                    PluginFile loaded{.file = fileString};
                    for (const std::string& blockName : handler->availableBlocks()) {
                        auto [versions, isNewKey] = _pluginForBlockName.try_emplace(blockName);
                        if (isNewKey && !std::ranges::binary_search(keysBefore, blockName)) {
                            loaded.blockTypes.push_back(blockName);
                        }
                        for (const block::Version version : detail::offeredVersions(*handler.operator->(), blockName)) {
                            std::ignore = detail::claimVersion(versions->second, version, handler.operator->(), std::equal_to<>{});
                        }
                    }

                    std::ranges::sort(loaded.blockTypes);

                    for (std::string_view schedulerName : handler->availableSchedulers()) {
                        _pluginForSchedulerName.emplace(std::string(schedulerName), handler.operator->());
                    }

                    registrations.restore(true);
                    std::ignore = recordRefusals(refusalsBefore, fileString);
                    _pluginHandlers.push_back(std::move(handler));
                    _pluginFiles.push_back(std::move(loaded));

                } else {
                    const auto [blockGenerationAfter, schedulerGenerationAfter] = registryGenerations();
                    const std::size_t blockRegistrations                        = blockGenerationAfter - blockGenerationBefore;
                    const std::size_t schedulerRegistrations                    = schedulerGenerationAfter - schedulerGenerationBefore;

                    if (handler.isLoaded() && (blockRegistrations != 0UZ || schedulerRegistrations != 0UZ || registrations.offeredDeviceListing())) {
                        if (std::optional<std::string> mismatch = registrations.abiMismatch(); mismatch.has_value()) {
                            registrations.restore(false);
                            std::string warning = std::format("warning: library {} not loaded: {}", fileString, *mismatch);
                            std::println(stderr, "{}", warning);
                            handler.refuse(std::move(*mismatch), std::move(warning));
                            _failedPlugins[fileString] = handler.status();
                        } else {
                            // the library's entries join the earlier ones, which hold each key at the versions they
                            // registered, and it counts what it added; a library whose every registration was refused
                            // is kept as well
                            registrations.restore(true);
                            handler.keepMapped();
                            std::ignore                                               = recordRefusals(refusalsBefore, fileString);
                            const auto [blockGenerationKept, schedulerGenerationKept] = registryGenerations();
                            std::vector<std::string> added;
                            std::ranges::set_difference(registryKeys(), keysBefore, std::back_inserter(added));
                            _blockLibraries.push_back({.file = fileString, .nBlockRegistrations = blockGenerationKept - blockGenerationAfter, .nSchedulerRegistrations = schedulerGenerationKept - schedulerGenerationAfter, .blockTypes = std::move(added), .nDeviceListings = gr::globalDeviceListingRegistry().listings().size() - nListingsBefore});
                        }
                    } else if (handler.isLoaded() && !handler.hasPluginEntryPoint()) {
                        handler.keepMapped();
                        _ordinaryLibraries.push_back(fileString);
                    } else {
                        handler.refuse(handler.status());
                        _failedPlugins[fileString] = handler.status();
                    }
                }
            }
            if (error) {
                _failedDirectories[pathStr] = error.message();
            }
        }
    }

    BlockRegistry&     registry() { return *_registry; }
    SchedulerRegistry& schedulerRegistry() { return *_schedulerRegistry; }

    const auto& plugins() const { return _pluginHandlers; }

    /// the shared objects that registered blocks or schedulers, or offered a device listing, without being plugins
    /// the file each plugin was loaded from, and the block types it made available, in load order
    const std::vector<PluginFile>& pluginFiles() const { return _pluginFiles; }

    /// the directories a search could not read, each with the file system's reason
    const std::map<std::string, std::string>& failedDirectories() const { return _failedDirectories; }

    const std::vector<BlockLibrary>& blockLibraries() const { return _blockLibraries; }

    /// directory entries whose name reads as a shared object but which the scan did not open, so that a directory of them is not indistinguishable from an empty one
    const std::vector<std::string>& skippedFiles() const { return _skippedFiles; }

    /// the shared objects that loaded without `gr_plugin_make` and neither registered a block or scheduler nor offered a device listing, such as the libraries a plugin links against
    const std::vector<std::string>& ordinaryLibraries() const { return _ordinaryLibraries; }

    const auto& failedPlugins() const { return _failedPlugins; }

    /**
     * @brief Every registration a loaded file offered that an earlier registration in the search order holds.
     *
     * The block libraries' refusals come first, in the order the libraries loaded, then the plugins' in the order they
     * loaded, then the YAML definitions' in the order they were read. Each names the file that holds the key at that
     * version as the search finds it now, so a block library that loaded after a plugin holds what that plugin offered
     * at the same key and version. A different version of the same key is held by whichever file offered it first.
     */
    [[nodiscard]] std::vector<RefusedRegistration> refusedRegistrations() const {
        std::vector<RefusedRegistration> refused = _registryRefusals;
        for (std::size_t i = 0UZ; i < _pluginHandlers.size(); ++i) {
            const std::string& file = _pluginFiles[i].file;
            for (const std::string& name : _pluginHandlers[i]->availableBlocks()) {
                for (const block::Version version : detail::offeredVersions(*_pluginHandlers[i].operator->(), name)) {
                    if (std::string holder = holderFile(name, version); holder != file) {
                        refused.push_back({.key = name, .version = version, .file = file, .holder = std::move(holder)});
                    }
                }
            }
        }
        for (const auto& [name, file] : _yamlRegistry.offeredDefinitions()) {
            if (std::string holder = holderFile(name, block::kDefaultVersion); holder != file) {
                refused.push_back({.key = name, .version = block::kDefaultVersion, .file = file, .holder = std::move(holder)});
            }
        }
        return refused;
    }

    /**
     * @brief The attached units of every device family the program and the loaded files register, and a report of
     * every family.
     *
     * The listing that holds a family word answers for it (`RefusedDeviceListing` states the order). With
     * `Opening::Avoided` a family whose listing opens a unit is not asked, and its report says so. A family whose
     * listing throws is reported as not listed, with the exception's message as the reason. A plugin that registers no
     * listing adds nothing.
     */
    [[nodiscard]] DeviceList listDevices(Opening opening = Opening::Avoided) const { return detail::listDevices(deviceListings(), opening); }

    /// the device listing that holds each family word, whichever file registered it
    [[nodiscard]] std::vector<DeviceListing> deviceListings() const {
        std::vector<DeviceListing> listings;
        for (std::pair<DeviceListing, std::string>& held : heldDeviceListings()) {
            listings.push_back(std::move(held.first));
        }
        return listings;
    }

    /// Every device listing a loaded file offered under a family word an earlier listing holds: the block libraries'
    /// and the plugins' that registered into the process's registry first, in the order they loaded, then the listings
    /// the plugins keep in their own registries.
    [[nodiscard]] std::vector<RefusedDeviceListing> refusedDeviceListings() const {
        std::vector<RefusedDeviceListing>                        refused = _deviceListingRefusals;
        const std::vector<std::pair<DeviceListing, std::string>> held    = heldDeviceListings();
        for (std::size_t i = 0UZ; i < _pluginHandlers.size(); ++i) {
            const std::string& file = _pluginFiles[i].file;
            for (const DeviceListing& listing : _pluginHandlers[i]->deviceListings()) {
                const auto holder = std::ranges::find(held, listing.family, [](const auto& entry) -> const std::string& { return entry.first.family; });
                if (holder != held.end() && holder->second != file) {
                    refused.push_back({.family = listing.family, .file = file, .holder = holder->second});
                }
            }
        }
        return refused;
    }

    std::vector<std::string> availableBlocks() const {
        auto                     keysView = _pluginForBlockName | std::views::keys;
        std::vector<std::string> result(keysView.begin(), keysView.end());

        const auto& builtin = _registry->keys();
        result.insert(result.end(), builtin.begin(), builtin.end());

        // remove duplicates
        std::ranges::sort(result);
        auto newEnd = std::ranges::unique(result).begin();
        result.erase(newEnd, result.end());
        return result;
    }

    /// Instantiates `name` and keeps the reason a YAML definition refuses. The block is null when no
    /// block, plugin or definition is registered under `name`. An error carries the reason the
    /// definition gave. A block constructor's exception propagates, and a setting refused inside a definition throws
    /// `settings::RefusedSettings`. The newest version the registry or a plugin holds is built, by the registry
    /// where it holds that version.
    std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiateOrError(std::string_view name, const property_map& params = property_map{}) {
        if (const std::optional<block::Version> newest = newestVersion(name); newest.has_value()) {
            if (_registry->factoryFor(name, *newest) != nullptr) {
                if (auto result = _registry->create(name, params)) {
                    return std::shared_ptr<gr::BlockModel>(std::move(result));
                }
            } else if (auto* plugin = pluginFor(name, *newest); plugin != nullptr) {
                // createBlock() builds the plugin's own newest version, which is `newest`
                return std::shared_ptr<gr::BlockModel>(plugin->createBlock(name, params));
            }
        }

        if (const auto def = _yamlRegistry.definitionForBlockName(name)) {
            return detail::instantiateBlockFromYamlDefinition(*this, *def, params);
        }

        // a miss is an ordinary probe result (block, scheduler and YAML lookups are tried in
        // sequence): the null value is the signal, and the caller that treats it as terminal
        // reports it together with what was requested
        return std::shared_ptr<gr::BlockModel>{};
    }

    /// Calls instantiateOrError(), prints a definition's refusal and returns null for it. A setting refused inside a
    /// definition throws `settings::RefusedSettings`.
    std::shared_ptr<gr::BlockModel> instantiate(std::string_view name, const property_map& params = property_map{}) {
        auto result = instantiateOrError(name, params);
        if (!result) {
            std::print("Error: YAML block instantiation failed for '{}': {} ({})\n", name, result.error().message, result.error().srcLoc());
            return {};
        }
        return *result;
    }

    /// every version of `name` a create can reach, oldest first: the registry's and the plugins' together
    [[nodiscard]] std::vector<block::Version> blockVersions(std::string_view name) const {
        std::vector<block::Version> known = _registry->versions(name);
        if (const auto versions = _pluginForBlockName.find(name); versions != _pluginForBlockName.cend()) {
            std::ranges::copy(versions->second | std::views::keys, std::back_inserter(known));
        }
        std::ranges::sort(known);
        known.erase(std::ranges::unique(known).begin(), known.end());
        return known;
    }

    /**
     * @brief The attributes map of the newest version of `name`.
     *
     * The holder of the newest version the registry or a plugin holds answers, and a YAML definition answers for a
     * name neither holds. The map is empty for a block that declares no attributes; nothing answers for a name none of
     * them holds.
     */
    [[nodiscard]] std::optional<property_map> blockAttributes(std::string_view name) const {
        if (const std::optional<block::Version> newest = newestVersion(name); newest.has_value()) {
            return blockAttributes(name, *newest);
        }
        return _yamlRegistry.attributesForBlockName(name);
    }

    /// the attributes map of that one version of `name`, from the registry or the plugin holding that version; a YAML
    /// definition answers only for a name neither holds, as instantiatePinnedOrError() refuses a version they lack
    [[nodiscard]] std::optional<property_map> blockAttributes(std::string_view name, block::Version version) const {
        if (_registry->factoryFor(name, version) != nullptr) {
            return _registry->attributes(name, version);
        }
        if (const gr_plugin_base* plugin = pluginFor(name, version); plugin != nullptr) {
            return plugin->blockAttributes(name, version);
        }
        if (_registry->contains(name) || _pluginForBlockName.contains(name)) {
            return std::nullopt;
        }
        return _yamlRegistry.attributesForBlockName(name, version);
    }

    /**
     * @brief The words of every block the loader can reach, with their meanings.
     *
     * The registry's vocabulary, each loaded plugin's `blockVocabulary()` and each YAML definition's words, merged:
     * a word with several meanings keeps each, and a word physical in any source is physical.
     */
    [[nodiscard]] block::Vocabulary vocabulary() const {
        block::Vocabulary merged = _registry->vocabulary();
        for (const PluginHandler& handler : _pluginHandlers) {
            std::vector<std::string> discarded;
            merged.merge(block::vocabularyFromMap(handler->blockVocabulary(), discarded));
        }
        merged.merge(_yamlRegistry.vocabulary());
        return merged;
    }

    /// the one version named, from the registry or from the plugin holding that version; the instance records the pin
    std::shared_ptr<gr::BlockModel> instantiatePinned(std::string_view name, block::Version version, const property_map& params = property_map{}) {
        if (auto result = _registry->create(name, version, params)) {
            return result;
        }

        if (auto* plugin = pluginFor(name, version); plugin != nullptr) {
            return plugin->createPinnedBlock(name, version, params);
        }

        return {};
    }

    /// see gr::detail::instantiatePinnedOrError
    std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiatePinnedOrError(std::string_view name, block::Version version, const property_map& params = property_map{}) { return detail::instantiatePinnedOrError(*this, name, version, params); }

    std::shared_ptr<gr::SchedulerModel> instantiateScheduler(std::string_view name, const property_map& params = property_map{}) {
        if (auto result = _schedulerRegistry->create(name, params)) {
            return std::shared_ptr<gr::SchedulerModel>(result.release());
        }

        auto* plugin = pluginForSchedulerName(name);

        if (plugin == nullptr) {
            // a miss is an ordinary probe result, as for instantiate() above
            return {};
        }

        auto result = plugin->createScheduler(name, params);
        return std::shared_ptr<gr::SchedulerModel>(result.release());
    }

    std::vector<std::string> availableSchedulers() const {
        auto                     keysView = _pluginForSchedulerName | std::views::keys;
        std::vector<std::string> result(keysView.begin(), keysView.end());

        const auto& builtin = _schedulerRegistry->keys();
        result.insert(result.end(), builtin.begin(), builtin.end());

        // remove duplicates
        std::ranges::sort(result);
        auto newEnd = std::ranges::unique(result).begin();
        result.erase(newEnd, result.end());
        return result;
    }

    bool isBlockAvailable(std::string_view block) const { return _registry->contains(block) || _pluginForBlockName.contains(block); }

    bool isSchedulerAvailable(std::string_view scheduler) const { return _schedulerRegistry->contains(scheduler) || pluginForSchedulerName(scheduler) != nullptr; }

    const auto& definitionForBlockName() const { return _yamlRegistry._definitionForBlockName; }

    /// how many assets the definition roots named that did not register: unreadable, not
    /// deserializable, or carrying no block_type. Each was reported as it was skipped.
    [[nodiscard]] std::size_t nSkippedAssets() const noexcept { return _yamlRegistry.nSkippedAssets(); }
};
#else
// PluginLoader on WASM is just a wrapper on BlockRegistry to provide the
// same API as proper PluginLoader
class PluginLoader {
public:
    /// see the non-WASM PluginLoader::BlockLibrary
    struct BlockLibrary {
        std::string file;
        std::size_t nBlockRegistrations     = 0UZ;
        std::size_t nSchedulerRegistrations = 0UZ;
    };

private:
    detail::YamlDefinitionsLoader                _yamlRegistry;
    BlockRegistry*                               _registry;
    SchedulerRegistry*                           _schedulerRegistry;
    std::vector<BlockLibrary>                    _blockLibraries;
    std::vector<std::string>                     _skippedFiles;
    std::vector<std::string>                     _ordinaryLibraries;
    std::unordered_map<std::string, std::string> _failedPlugins;

public:
    PluginLoader(BlockRegistry& registry, SchedulerRegistry& scheduler_registry, std::span<const std::string> paths) : _yamlRegistry(paths, registry), _registry(&registry), _schedulerRegistry(&scheduler_registry) {}

    /// Reads the YAML block definitions in each directory. This form opens no shared object, and it reads a directory
    /// again each time the directory is named.
    void loadDirectories(std::span<const std::string> paths) { _yamlRegistry.loadBlockDefinitions(paths, *_registry); }

    BlockRegistry&     registry() { return *_registry; }
    SchedulerRegistry& schedulerRegistry() { return *_schedulerRegistry; }

    auto availableBlocks() const { return _registry->keys(); }
    auto availableSchedulers() const { return _schedulerRegistry->keys(); }

    /// see the non-WASM PluginLoader::instantiateOrError
    std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiateOrError(std::string_view name, const property_map& params = {}) {
        if (auto result = _registry->create(name, params)) {
            return std::shared_ptr<gr::BlockModel>(std::move(result));
        }

        if (const auto def = _yamlRegistry.definitionForBlockName(name)) {
            return detail::instantiateBlockFromYamlDefinition(*this, *def, params);
        }

        return std::shared_ptr<gr::BlockModel>{};
    }

    /// see the non-WASM PluginLoader::instantiate
    std::shared_ptr<gr::BlockModel> instantiate(std::string_view name, const property_map& params = {}) {
        auto result = instantiateOrError(name, params);
        if (!result) {
            std::print("Error: YAML block instantiation failed for '{}': {} ({})\n", name, result.error().message, result.error().srcLoc());
            return nullptr;
        }
        return *result;
    }

    /// see the non-WASM PluginLoader::blockVersions
    [[nodiscard]] std::vector<block::Version> blockVersions(std::string_view name) const { return _registry->versions(name); }

    /// see the non-WASM PluginLoader::blockAttributes; the registry answers, then a YAML definition
    [[nodiscard]] std::optional<property_map> blockAttributes(std::string_view name) const {
        std::optional<property_map> known = _registry->attributes(name);
        return known.has_value() ? known : _yamlRegistry.attributesForBlockName(name);
    }

    /// see the non-WASM PluginLoader::blockAttributes
    [[nodiscard]] std::optional<property_map> blockAttributes(std::string_view name, block::Version version) const { //
        return _registry->contains(name) ? _registry->attributes(name, version) : _yamlRegistry.attributesForBlockName(name, version);
    }

    /// see the non-WASM PluginLoader::vocabulary; the registry's words and each YAML definition's
    [[nodiscard]] block::Vocabulary vocabulary() const {
        block::Vocabulary merged = _registry->vocabulary();
        merged.merge(_yamlRegistry.vocabulary());
        return merged;
    }

    /// see the non-WASM PluginLoader::instantiatePinned
    std::shared_ptr<gr::BlockModel> instantiatePinned(std::string_view name, block::Version version, const property_map& params = {}) { return _registry->create(name, version, params); }

    /// see the non-WASM PluginLoader::instantiatePinnedOrError
    std::expected<std::shared_ptr<gr::BlockModel>, gr::Error> instantiatePinnedOrError(std::string_view name, block::Version version, const property_map& params = {}) { return detail::instantiatePinnedOrError(*this, name, version, params); }

    std::shared_ptr<gr::SchedulerModel> instantiateScheduler(std::string_view name, const property_map& params = {}) {
        auto result = _schedulerRegistry->create(name, params);
        return result ? std::shared_ptr<gr::SchedulerModel>((result.release())) : nullptr;
    }

    bool isBlockAvailable(std::string_view block) const { return _registry->contains(block); }
    bool isSchedulerAvailable(std::string_view scheduler) const { return _schedulerRegistry->contains(scheduler); }

    const auto& definitionForBlockName() const { return _yamlRegistry._definitionForBlockName; }

    /// see the non-WASM PluginLoader::nSkippedAssets
    [[nodiscard]] std::size_t nSkippedAssets() const noexcept { return _yamlRegistry.nSkippedAssets(); }

    /// empty: no shared object registers blocks through this loader
    const std::vector<BlockLibrary>& blockLibraries() const { return _blockLibraries; }

    /// empty: this loader scans no directory for shared objects
    const std::vector<std::string>& skippedFiles() const { return _skippedFiles; }

    /// empty: this loader opens no shared object
    const std::vector<std::string>& ordinaryLibraries() const { return _ordinaryLibraries; }

    /// empty: this loader loads no plugin
    const std::unordered_map<std::string, std::string>& failedPlugins() const { return _failedPlugins; }

    /// the block definitions refused because the program's own code or an earlier definition holds their block type;
    /// a holder in the program's code is unnamed, since this loader opens no shared object to name it
    [[nodiscard]] std::vector<RefusedRegistration> refusedRegistrations() const {
        std::vector<RefusedRegistration> refused;
        for (const auto& [name, file] : _yamlRegistry.offeredDefinitions()) {
            std::string holder;
            if (_registry->factoryFor(name, block::kDefaultVersion) == nullptr) {
                if (const auto definition = _yamlRegistry._definitionForBlockName.find(name); definition != _yamlRegistry._definitionForBlockName.cend()) {
                    holder = definition->second.uri;
                }
            }
            if (holder != file) {
                refused.push_back({.key = name, .version = block::kDefaultVersion, .file = file, .holder = std::move(holder)});
            }
        }
        return refused;
    }

    /// see the non-WASM PluginLoader::listDevices
    [[nodiscard]] DeviceList listDevices(Opening opening = Opening::Avoided) const { return detail::listDevices(gr::globalDeviceListingRegistry().listings(), opening); }
};
#endif

/// The plugin directory of the installation this library was built for: `<libdir>/gnuradio-4/plugins` under the install
/// prefix given when the build was configured. It stays that path when the installed files are moved.
[[nodiscard]] std::string_view installedPluginDirectory() noexcept;

/// The separator between the directories of GNURADIO4_PLUGIN_DIRECTORIES: the platform's own path-list separator, so a
/// Windows path keeps its drive letter.
#ifdef _WIN32
inline constexpr char kPluginDirectorySeparator = ';';
#else
inline constexpr char kPluginDirectorySeparator = ':';
#endif

/// The directories of a GNURADIO4_PLUGIN_DIRECTORIES value, in order, without the empty ones.
[[nodiscard]] inline std::vector<std::string> splitPluginDirectories(std::string_view list) {
    std::vector<std::string> directories;
    for (const auto directory : list | std::views::split(kPluginDirectorySeparator)) {
        if (!directory.empty()) {
            directories.emplace_back(directory.begin(), directory.end());
        }
    }
    return directories;
}

/// The process's loader. The first call builds it, and every gr::Graph constructor makes a call. Building the loader
/// opens every shared object in the directories of GNURADIO4_PLUGIN_DIRECTORIES, or in installedPluginDirectory() when
/// the variable is not set. A directory that does not exist is skipped.
PluginLoader& globalPluginLoader();

} // namespace gr

#endif // GNURADIO_PLUGIN_LOADER_HPP
