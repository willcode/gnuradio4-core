#include <gnuradio-4.0/SchedulerRegistration.hpp>

#include <gnuradio-4.0/BlockRegistry.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/SchedulerModel.hpp>

#include "ShippedSchedulers.hpp"

#include <memory>
#include <string_view>
#include <tuple>
#include <utility>

namespace gr {

namespace {

template<typename TScheduler>
[[nodiscard]] std::unique_ptr<SchedulerModel> makeScheduler(property_map parameters) {
    return std::make_unique<SchedulerWrapper<TScheduler>>(std::move(parameters));
}

template<typename TScheduler>
std::size_t insertUnlessHeld(SchedulerRegistry& registry, std::string_view key) {
    if (!registry.contains(key)) {
        std::ignore = registry.insert(key, "", makeScheduler<TScheduler>);
    }
    return registry.contains(key) ? 1UZ : 0UZ;
}

} // namespace

std::size_t registerBuiltinSchedulers(SchedulerRegistry& registry) {
    using enum gr::scheduler::ExecutionPolicy;

    std::size_t nHeld = 0UZ;
    nHeld += insertUnlessHeld<scheduler::Simple<single_threaded>>(registry, "gr::scheduler::Simple<single_threaded>");
    nHeld += insertUnlessHeld<scheduler::Simple<multi_threaded>>(registry, "gr::scheduler::Simple<multi_threaded>");
    nHeld += insertUnlessHeld<scheduler::Simple<single_threaded_blocking>>(registry, "gr::scheduler::Simple<single_threaded_blocking>");
    nHeld += insertUnlessHeld<scheduler::Simple<multi_threaded_blocking>>(registry, "gr::scheduler::Simple<multi_threaded_blocking>");

    // BreadthFirst and DepthFirst static_assert against single_threaded_blocking
    nHeld += insertUnlessHeld<scheduler::BreadthFirst<single_threaded>>(registry, "gr::scheduler::BreadthFirst<single_threaded>");
    nHeld += insertUnlessHeld<scheduler::BreadthFirst<multi_threaded>>(registry, "gr::scheduler::BreadthFirst<multi_threaded>");
    nHeld += insertUnlessHeld<scheduler::BreadthFirst<multi_threaded_blocking>>(registry, "gr::scheduler::BreadthFirst<multi_threaded_blocking>");
    nHeld += insertUnlessHeld<scheduler::DepthFirst<single_threaded>>(registry, "gr::scheduler::DepthFirst<single_threaded>");
    nHeld += insertUnlessHeld<scheduler::DepthFirst<multi_threaded>>(registry, "gr::scheduler::DepthFirst<multi_threaded>");
    nHeld += insertUnlessHeld<scheduler::DepthFirst<multi_threaded_blocking>>(registry, "gr::scheduler::DepthFirst<multi_threaded_blocking>");
    return nHeld;
}

std::size_t registerBuiltinSchedulers() {
    static const std::size_t nHeld = [] {
        detail::registerShippedSchedulers(); // the Simple schedulers are registered once, in one place
        return registerBuiltinSchedulers(globalSchedulerRegistry());
    }();
    return nHeld;
}

} // namespace gr
