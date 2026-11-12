#include <gnuradio-4.0/PluginLoader.hpp>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#if defined(INTERNAL_ENABLE_BLOCK_PLUGINS) && defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace gr {
namespace {

// Why `directory` cannot serve as a writable directory, or nothing when it can. An existing directory needs write and
// search permission; a missing one needs them on its nearest existing ancestor, under which it would be made. The
// nearest ancestor of a relative path can be the working directory. A broken symbolic link in the missing part is
// refused, since a directory cannot be made in its place.
std::optional<std::string> whyNotWritable(const std::filesystem::path& directory) {
    std::filesystem::path probe = directory;
    for (;;) {
        std::error_code                    ec;
        const std::filesystem::file_status status = std::filesystem::status(probe, ec);
        if (status.type() == std::filesystem::file_type::not_found) {
            std::error_code linkEc;
            if (std::filesystem::symlink_status(probe, linkEc).type() != std::filesystem::file_type::not_found && !linkEc) {
                return std::format("{} is a broken symbolic link", probe.string());
            }
            std::filesystem::path parent = probe.parent_path();
            if (parent.empty() && !probe.empty() && probe.is_relative() && probe != ".") {
                parent = ".";
            }
            if (parent.empty() || parent == probe) {
                return std::format("{} has no existing ancestor", directory.string());
            }
            probe = std::move(parent);
            continue;
        }
        if (ec) {
            return std::format("{}: {}", probe.string(), ec.message());
        }
        if (!std::filesystem::is_directory(status)) {
            return std::format("{} is not a directory", probe.string());
        }
#ifdef _WIN32
        const bool writable = ::_access(probe.string().c_str(), 2) == 0;
#else
        const bool writable = ::access(probe.c_str(), W_OK | X_OK) == 0;
#endif
        if (!writable) {
            return std::format("{}: {}", probe.string(), std::generic_category().message(errno));
        }
        return std::nullopt;
    }
}

} // namespace

DataCacheDirectory dataCacheDirectory(std::string_view compiled) {
    DataCacheDirectory chosen{.path = {}, .origin = DataCacheDirectory::Origin::None, .compiled = std::string(compiled), .whyNotCompiled = {}, .user = {}, .whyNotUser = {}};
    if (const char* environment = std::getenv("GR_DATA_CACHE_DIR"); environment != nullptr && *environment != '\0') {
        chosen.path   = environment;
        chosen.origin = DataCacheDirectory::Origin::Environment;
        return chosen;
    }
    const std::optional<std::string> compiledRefused = whyNotWritable(chosen.compiled);
    if (!compiledRefused.has_value()) {
        chosen.path   = chosen.compiled;
        chosen.origin = DataCacheDirectory::Origin::Compiled;
        return chosen;
    }
    chosen.whyNotCompiled = *compiledRefused;

    std::filesystem::path user;
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && std::filesystem::path(xdg).is_absolute()) {
        user = std::filesystem::path(xdg) / "gnuradio4" / "cache";
    } else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        user = std::filesystem::path(home) / ".cache" / "gnuradio4" / "cache";
    } else {
        chosen.whyNotUser = "neither XDG_CACHE_HOME nor HOME names a user's cache directory";
        return chosen;
    }
    chosen.user = user.string();
    if (const std::optional<std::string> userRefused = whyNotWritable(user); userRefused.has_value()) {
        chosen.whyNotUser = *userRefused;
        return chosen;
    }
    chosen.path   = chosen.user;
    chosen.origin = DataCacheDirectory::Origin::User;
    return chosen;
}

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

#if defined(INTERNAL_ENABLE_BLOCK_PLUGINS) && defined(_WIN32)
namespace gr::detail {
// The libraries a plugin loads are looked for first in its own directory, the running program's directory and
// System32. An installed plugin's dependencies sit beside it or beside the programs in bin, and PATH need name neither:
// LOAD_WITH_ALTERED_SEARCH_PATH alone does not search the program's directory. Failing that, the plugin's directory,
// the system directories and PATH are searched, which a build tree relies on. Both need an absolute path.
void* openSharedLibrary(const char* path) noexcept {
    std::error_code             error;
    const std::filesystem::path absolutePath = std::filesystem::absolute(path, error);
    if (error) {
        return ::LoadLibraryA(path);
    }
    if (HMODULE module = ::LoadLibraryExW(absolutePath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS); module != nullptr) {
        return module;
    }
    return ::LoadLibraryExW(absolutePath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}
void*       findSharedLibrarySymbol(void* handle, const char* name) noexcept { return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(handle), name)); }
void        closeSharedLibrary(void* handle) noexcept { ::FreeLibrary(static_cast<HMODULE>(handle)); }
std::string lastSharedLibraryError() {
    const DWORD code = ::GetLastError();
    if (code == 0UL) {
        return {};
    }
    char*       text   = nullptr;
    const DWORD nText  = ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0UL, reinterpret_cast<char*>(&text), 0UL, nullptr);
    std::string reason = (nText != 0UL && text != nullptr) ? std::string(text, nText) : std::format("error {}", code);
    if (text != nullptr) {
        ::LocalFree(text);
    }
    while (!reason.empty() && (reason.back() == '\n' || reason.back() == '\r')) {
        reason.pop_back();
    }
    return reason;
}
// the module's file name, in the active code page, which every path the loader holds uses; empty when the linker names
// no module, and empty also when a character has no mapping in that code page
std::string fileHoldingCode(const void* address) {
    HMODULE module = nullptr;
    if (address == nullptr || ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module) == 0) {
        return {};
    }
    std::wstring name(MAX_PATH, wchar_t{});
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(module, name.data(), static_cast<DWORD>(name.size()));
        if (n == 0UL) {
            return {};
        }
        if (n < name.size()) {
            name.resize(n);
            try {
                return std::filesystem::path(name).string();
            } catch (const std::system_error&) {
                return {};
            }
        }
        name.resize(name.size() * 2);
    }
}
} // namespace gr::detail
#endif
