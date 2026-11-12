#include <vector>

#include <gnuradio-4.0/DeviceListing.hpp>
#include <gnuradio-4.0/Plugin.hpp>

GR_PLUGIN("Device Listing Duplicate Plugin", "Unknown", "MIT", "v1")

/// A plugin that registers into its own device listing registry: a listing under a family word the device listing
/// plugin registers too, and a listing under a word of its own.
namespace {

std::vector<gr::DeviceUnit> duplicateUnits() { return {{"Duplicate unit", "fakeplugin:serial=DUPLICATE"}}; }

std::vector<gr::DeviceUnit> ownUnits() { return {{"Own unit", "fakeowned:index=0"}}; }

const bool registered [[maybe_unused]] = [](gr::DeviceListingRegistry& registry) {
    registry.add({.family = "fakeplugin", .opens = false, .receive = true, .transmit = true, .listUnits = duplicateUnits});
    registry.add({.family = "fakeowned", .opens = false, .receive = false, .transmit = true, .listUnits = ownUnits});
    return true;
}(static_cast<gr::DeviceListingRegistry&>(grPluginInstance()));

} // namespace
