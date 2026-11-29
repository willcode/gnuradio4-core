#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <boost/ut.hpp>

#include <build_configure.hpp>

#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/Graph_yaml_importer.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>

namespace ut = boost::ut;

namespace {

const std::string kAssetsDir = std::string(TESTS_SOURCE_PATH) + "/assets";

[[maybe_unused]]
gr::PluginLoader makeLoader(const std::vector<std::string>& paths) {
    static gr::BlockRegistry     registry;
    static gr::SchedulerRegistry schedulerRegistry;
    return gr::PluginLoader(registry, schedulerRegistry, paths);
}

[[maybe_unused]]
gr::PluginLoader makeLoaderWithPlugins(const std::vector<std::string>& assetPaths) {
    static gr::BlockRegistry     registry;
    static gr::SchedulerRegistry schedulerRegistry;

    std::vector<std::string> allPaths;
    const char*              pluginDir = std::getenv("GNURADIO4_PLUGIN_DIRECTORIES");
    allPaths.emplace_back(pluginDir != nullptr ? pluginDir : "plugins");
    allPaths.insert(allPaths.end(), assetPaths.begin(), assetPaths.end());
    return gr::PluginLoader(registry, schedulerRegistry, allPaths);
}

} // namespace

bool hasOneSubgraphBlock(const gr::property_map& definition) {
    try {
        const auto blocks = definition.at("blocks").value_or(gr::Tensor<gr::pmt::Value>{});
        if (blocks.size() != 1uz) {
            return false;
        }
        const auto block = blocks[0].value_or(gr::property_map{});
        return block.at("id") == "SUBGRAPH";
    } catch (...) {
        return false;
    }
}

// exportedInputPorts()/exportedOutputPorts() return a nested map:
//   { blockUniqueName -> { internalPortName -> { "exportedName" -> name } } }
// This helper collects all exported port names from that structure.
std::vector<std::string> collectExportedNames(const gr::property_map& portsMap) {
    std::vector<std::string> names;
    for (const auto& [_blockName, portInfoVal] : portsMap) {
        const auto* portMap = portInfoVal.get_if<gr::property_map>();
        if (!portMap) {
            continue;
        }
        for (const auto& [_internalName, exportInfoVal] : *portMap) {
            const auto* exportMap = exportInfoVal.get_if<gr::property_map>();
            if (!exportMap) {
                continue;
            }
            auto it = exportMap->find("exportedName");
            if (it != exportMap->end()) {
                names.emplace_back(it->second.value_or(std::string_view{}));
            }
        }
    }
    return names;
}

const boost::ut::suite AssetsLoadingTests = [] {
    using namespace ut;
    using namespace ut::literals;
    using namespace std::string_literals;

    // ── local tests ──────────────────────────────────────────────────────────

#ifndef __EMSCRIPTEN__
    // Local files are not supported in WASM
    "happy path: two blocks loaded from root_a"_test = [] {
        auto loader = makeLoader({kAssetsDir + "/root_a"});

        const auto AlphaBlock = "MyAlphaBlock";
        const auto BetaBlock  = "MyBetaBlock";

        const auto& defs = loader.definitionForBlockName();
        expect(eq(defs.size(), 2_ul));
        expect(defs.contains(AlphaBlock));
        expect(defs.contains(BetaBlock));
        expect(eq(defs.at(AlphaBlock).metadata.block_type, "MyAlphaBlock"s));
        expect(eq(defs.at(AlphaBlock).metadata.plugin_name, "AlphaPlugin"s));
        expect(eq(defs.at(AlphaBlock).metadata.plugin_author, "Test Author"s));
        expect(eq(defs.at(AlphaBlock).metadata.plugin_license, "LGPL-3.0"s));
        expect(eq(defs.at(AlphaBlock).metadata.plugin_version, "2024-01-15"s));
        expect(eq(defs.at(BetaBlock).metadata.block_type, "MyBetaBlock"s));
        expect(defs.at(BetaBlock).metadata.plugin_name.empty());

        expect(hasOneSubgraphBlock(defs.at(AlphaBlock).definition));
        expect(hasOneSubgraphBlock(defs.at(BetaBlock).definition));
    };

    "missing index.yaml: map stays empty, no crash"_test = [] {
        auto loader = makeLoader({kAssetsDir + "/nonexistent_root"});
        expect(loader.definitionForBlockName().empty());
    };

    "malformed index.yaml: silently skipped"_test = [] {
        auto loader = makeLoader({kAssetsDir + "/root_malformed"});
        expect(loader.definitionForBlockName().empty());
    };

    "index.yaml without assets key: silently skipped"_test = [] {
        auto loader = makeLoader({kAssetsDir + "/root_no_files_key"});
        expect(loader.definitionForBlockName().empty());
    };

    "multiple URI roots: each contributes independent entries"_test = [] {
        auto loader = makeLoader({kAssetsDir + "/root_a", kAssetsDir + "/root_b"});

        const auto AlphaBlock = "MyAlphaBlock";
        const auto BetaBlock  = "MyBetaBlock";
        const auto GammaBlock = "MyGammaBlock";

        const auto& defs = loader.definitionForBlockName();
        expect(eq(defs.size(), 3_ul));
        expect(defs.contains(AlphaBlock));
        expect(defs.contains(BetaBlock));
        expect(defs.contains(GammaBlock));

        expect(hasOneSubgraphBlock(defs.at(GammaBlock).definition));
    };

    // instantiate a YAML-defined composite block from an asset definition.
    // The definition embeds a SUBGRAPH with two chained multiply blocks whose
    // exported ports are named 'in' and 'out'.
#ifndef GR_TEST_WITHOUT_BLOCK_REGISTRY // the asset's interior blocks are resolved by name through the registry
    "instantiate: YAML asset creates a composite block with exported ports"_test = [] {
        auto loader = makeLoaderWithPlugins({kAssetsDir + "/root_a"});

        auto block = loader.instantiate("MyAlphaBlock");
        expect(block != nullptr) << "instantiate must return a non-null block";
        if (!block) {
            return;
        }

        const auto inputNames  = collectExportedNames(block->exportedInputPorts());
        const auto outputNames = collectExportedNames(block->exportedOutputPorts());
        expect(eq(inputNames.size(), 1uz)) << "expected one exported input port";
        expect(eq(outputNames.size(), 1uz)) << "expected one exported output port";
        expect(std::ranges::find(inputNames, "in") != inputNames.end()) << "exported input port must be named 'in'";
        expect(std::ranges::find(outputNames, "out") != outputNames.end()) << "exported output port must be named 'out'";
    };
#endif

    // the loader reads a definition from disk on every load; the next load sees an edit
    "local asset: an edit between loads reaches the loader"_test = [] {
        const auto root = std::filesystem::temp_directory_path() / "gr4_qa_local_asset_edit";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);

        // the `modified` stamp deliberately never moves: nothing about invalidation may depend on it
        const auto writeAsset = [&root](std::string_view blockType) {
            std::ofstream index(root / "index.yaml");
            index << "assets:\n  - file: block_edited.yaml\n    created: \"2024-01-01-00:00:00\"\n    modified: \"2024-01-15-10:00:00\"\n    block_type: " << blockType << "\n";
            std::ofstream asset(root / "block_edited.yaml");
            asset << "definition_metadata:\n  block_type: " << blockType << "\n";
        };

        writeAsset("FirstEdition");
        {
            auto first = makeLoader({root.string()});
            expect(first.definitionForBlockName().contains("FirstEdition"));
        }

        writeAsset("SecondEdition");
        auto        second = makeLoader({root.string()});
        const auto& defs   = second.definitionForBlockName();
        expect(defs.contains("SecondEdition")) << "the edited definition must reach the loader";
        expect(!defs.contains("FirstEdition")) << "the previous definition must not be served";

        std::filesystem::remove_all(root);
    };

    // the three skips an index can produce, in one root with a sound definition beside them
    "a skipped asset is reported and counted, and the sound one still loads"_test = [] {
        const auto root = std::filesystem::temp_directory_path() / "gr4_qa_asset_skips";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);

        const auto listAsset = [](std::ofstream& index, std::string_view file) { //
            index << "  - file: " << file << "\n    created: \"2024-01-01-00:00:00\"\n    modified: \"2024-01-15-10:00:00\"\n";
        };
        {
            std::ofstream index(root / "index.yaml");
            index << "assets:\n";
            listAsset(index, "sound.yaml");
            listAsset(index, "absent.yaml"); // deliberately never written
            listAsset(index, "malformed.yaml");
            listAsset(index, "untyped.yaml");
        }
        {
            std::ofstream sound(root / "sound.yaml");
            sound << "definition_metadata:\n  block_type: SoundBlock\n";
            std::ofstream malformed(root / "malformed.yaml");
            malformed << ": this is not valid yaml: [unclosed\n  - malformed\n";
            std::ofstream untyped(root / "untyped.yaml");
            untyped << "definition_metadata:\n  plugin_name: UntypedPlugin\n";
        }

        auto        loader = makeLoader({root.string()});
        const auto& defs   = loader.definitionForBlockName();
        expect(eq(defs.size(), 1uz)) << "only the sound definition may register";
        expect(defs.contains("SoundBlock")) << "the sound definition must still resolve";
        expect(eq(loader.nSkippedAssets(), 3uz)) << "the unreadable, the malformed and the untyped asset must each count as a skip";

        std::filesystem::remove_all(root);
    };

    // a definitions root holding `RefusingDefinition`, whose one block has a type no registry holds
    static const auto writeRefusingDefinitionRoot = [] {
        const auto root = std::filesystem::temp_directory_path() / "gr4_qa_refusing_definition";
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        std::ofstream index(root / "index.yaml");
        index << "assets:\n  - file: refusing.yaml\n    created: \"2024-01-01-00:00:00\"\n    modified: \"2024-01-15-10:00:00\"\n    block_type: RefusingDefinition\n";
        std::ofstream asset(root / "refusing.yaml");
        asset << "definition_metadata:\n  block_type: RefusingDefinition\nblocks:\n  - id: qa::NoSuchBlockIsRegistered\n    parameters:\n      name: inner\n";
        return root;
    };

    "instantiateOrError: a definition that cannot be built refuses with its reason"_test = [] {
        const auto root   = writeRefusingDefinitionRoot();
        auto       loader = makeLoader({root.string()});

        const auto made = loader.instantiateOrError("RefusingDefinition");
        expect(!made.has_value()) << "a definition that cannot be built is a refusal, not a miss";
        if (!made.has_value()) {
            expect(made.error().message.contains("qa::NoSuchBlockIsRegistered")) << made.error().message;
        }

        std::filesystem::remove_all(root);
    };

    "instantiateOrError: a name nothing registers is a null block, and instantiate returns null for both"_test = [] {
        const auto root   = writeRefusingDefinitionRoot();
        auto       loader = makeLoader({root.string()});

        const auto missed = loader.instantiateOrError("NothingRegistersThisName");
        expect(missed.has_value() && *missed == nullptr) << "a miss is a null block, not a refusal";
        expect(loader.instantiate("NothingRegistersThisName") == nullptr);
        expect(loader.instantiate("RefusingDefinition") == nullptr);

        std::filesystem::remove_all(root);
    };

    "loadGrc: a block whose definition refuses is reported with the definition's reason"_test = [] {
        const auto root   = writeRefusingDefinitionRoot();
        auto       loader = makeLoader({root.string()});

        std::string message;
        try {
            [[maybe_unused]] const auto graph = gr::loadGrc(loader, "blocks:\n  - id: RefusingDefinition\n    parameters:\n      name: refused\n");
        } catch (const gr::exception& refusal) {
            message = refusal.message;
        }
        expect(message.contains("'refused'") && message.contains("'RefusingDefinition'")) << "the block and its type" << message;
        expect(message.contains("qa::NoSuchBlockIsRegistered")) << "the reason the definition gave" << message;

        std::filesystem::remove_all(root);
    };
#endif
};
