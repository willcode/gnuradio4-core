#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/DeviceListing.hpp>

extern "C" {
GNURADIO_EXPORT
gr::BlockRegistry* grGlobalBlockRegistry([[maybe_unused]] std::source_location location) {
    static gr::BlockRegistry s_instance;
    return std::addressof(s_instance);
}

GNURADIO_EXPORT
gr::SchedulerRegistry* grGlobalSchedulerRegistry([[maybe_unused]] std::source_location location) {
    static gr::SchedulerRegistry s_instance;
    return std::addressof(s_instance);
}
}

namespace gr {
BlockRegistry&     globalBlockRegistry(std::source_location location) { return *grGlobalBlockRegistry(location); }
SchedulerRegistry& globalSchedulerRegistry(std::source_location location) { return *grGlobalSchedulerRegistry(location); }

DeviceListingRegistry& globalDeviceListingRegistry() {
    static DeviceListingRegistry s_instance;
    return s_instance;
}

// A registration compiled against another plugin ABI version can be shorter than this one. This function reads only
// its name, alias and factory. Its entry takes version 1 with no attributes or labels and records the caller's ABI
// version, and a loader refuses the library that registered it.
bool insertBlockFactory(BlockRegistry& registry, const BlockRegistration& registration, std::uint8_t abiVersion) {
    if (abiVersion != GR_PLUGIN_CURRENT_ABI_VERSION) {
        return registry.insertAtVersion(registration.name, registration.alias, registration.factory, {}, {}, block::kDefaultVersion, abiVersion);
    }
    return registry.insertAtVersion(registration.name, registration.alias, registration.factory, registration.attributes, registration.labels, registration.version, abiVersion);
}

// Libraries compiled against a header whose insertBlockFactory() takes no version call this overload. On ELF and
// Mach-O a loader opens files with RTLD_LAZY, and without this symbol such a library's static initializer would
// end the process. Its entries record no version, and a loader refuses the library.
GNURADIO_EXPORT bool insertBlockFactory(BlockRegistry& registry, const BlockRegistration& registration);
bool                 insertBlockFactory(BlockRegistry& registry, const BlockRegistration& registration) { return registry.insertAtVersion(registration.name, registration.alias, registration.factory, {}, {}, block::kDefaultVersion, BlockRegistry::kNoAbiVersion); }
} // namespace gr
