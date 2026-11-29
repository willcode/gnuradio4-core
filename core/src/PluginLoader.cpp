#include <gnuradio-4.0/PluginLoader.hpp>

#include <cstdlib>
#include <string>
#include <string_view>

namespace gr {
std::string_view installedPluginDirectory() noexcept { return GR_INSTALLED_PLUGIN_DIRECTORY; }

PluginLoader& globalPluginLoader() {
    auto pluginPaths = [] {
        std::vector<std::string> result;

        auto* envpath = ::getenv("GNURADIO4_PLUGIN_DIRECTORIES");
        if (envpath == nullptr) {
            result.emplace_back(installedPluginDirectory());
        } else {
            result = splitPluginDirectories(envpath);
        }

        return result;
    };

    static PluginLoader instance(gr::globalBlockRegistry(), gr::globalSchedulerRegistry(), {pluginPaths()});
    return instance;
}
} // namespace gr
