#include <boost/ut.hpp>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <print>
#include <span>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

#include <gnuradio-4.0/PluginLoader.hpp>

#include "BlockLookup.hpp"
#include "UnlistableDirectory.hpp"
#include "build_configure.hpp"

/**
 * Tests the later search of a plugin loader, loadDirectories(), and loadPluginDirectories() of BlockLookup.hpp over
 * core's own test plugins. Each loader is built over no directory and registers into the process's registries.
 */
namespace qa_plugin_directories {

[[nodiscard]] std::string pluginDirectory() { return std::string(TESTS_BINARY_PATH) + "/plugins"; }

[[nodiscard]] std::string missingDirectory() { return std::string(TESTS_BINARY_PATH) + "/no_such_plugin_directory"; }

[[nodiscard]] std::string unreadableDirectory() { return std::string(TESTS_BINARY_PATH) + "/unreadable_plugin_directory"; }

[[nodiscard]] bool anyContains(const std::vector<std::string>& lines, std::string_view part) {
    return std::ranges::any_of(lines, [part](const std::string& line) { return line.contains(part); });
}

[[nodiscard]] gr::PluginLoader emptyLoader() { return gr::PluginLoader(gr::globalBlockRegistry(), gr::globalSchedulerRegistry(), std::span<const std::string>{}); }

// a directory the search cannot list, removed when it goes out of scope
struct UnreadableDirectory {
    std::filesystem::path path{unreadableDirectory()};

    UnreadableDirectory() {
        std::ignore = std::filesystem::create_directory(path);
        std::filesystem::permissions(path, std::filesystem::perms::none);
    }
    UnreadableDirectory(const UnreadableDirectory&)            = delete;
    UnreadableDirectory& operator=(const UnreadableDirectory&) = delete;
    ~UnreadableDirectory() {
        std::error_code ignored;
        std::filesystem::permissions(path, std::filesystem::perms::owner_all, ignored);
        std::filesystem::remove(path, ignored);
    }
};

} // namespace qa_plugin_directories

const boost::ut::suite<"PluginDirectories"> pluginDirectoryTests = [] {
    using namespace boost::ut;
    using namespace qa_plugin_directories;

    "a directory named after the construction is searched, once"_test = [] {
        gr::PluginLoader loader = emptyLoader();
        expect(eq(loader.pluginFiles().size(), 0UZ));

        loader.loadDirectories(std::vector<std::string>{pluginDirectory()});
        const std::size_t nPlugins = loader.pluginFiles().size();
        expect(gt(nPlugins, 0UZ)) << "the search found no plugin in the test plugin directory";
        expect(loader.failedDirectories().empty());

        loader.loadDirectories(std::vector<std::string>{pluginDirectory()});
        expect(eq(loader.pluginFiles().size(), nPlugins)) << "a second search of a directory opened its files again";
    };

    const std::string skipReason     = unlistableDirectorySkipReason(std::string(TESTS_BINARY_PATH) + "/plugin_directories_unlistable_probe");
    const auto        unlistableTest = [&skipReason](std::string_view name, auto body) {
        if (skipReason.empty()) {
            test(name) = body;
        } else {
            std::println("skipping '{}': {}", name, skipReason);
            skip / test(name) = body;
        }
    };

    unlistableTest("loadPluginDirectories() returns a line for each directory it refuses and loads the others", [] {
        const UnreadableDirectory               unreadable;
        const std::vector<gr::tools::Directory> directories{
            {.path = missingDirectory(), .origin = "option", .present = false},               //
            {.path = missingDirectory() + "_env", .origin = "environment", .present = false}, //
            {.path = unreadable.path.string(), .origin = "environment", .present = true},     //
            {.path = pluginDirectory(), .origin = "installation", .present = true},
        };
        gr::PluginLoader               loader  = emptyLoader();
        const std::vector<std::string> refused = gr::tools::loadPluginDirectories(loader, directories);

        expect(eq(refused.size(), 2UZ)) << "one line for the option and one for the unreadable directory";
        expect(anyContains(refused, missingDirectory()));
        expect(anyContains(refused, unreadable.path.string()));
        expect(!anyContains(refused, "_env")) << "a directory from the environment that does not exist is refused";
        expect(gt(loader.pluginFiles().size(), 0UZ)) << "a refusal stopped the search";
    });
};

int main() { /* not needed for UT */ }
