#ifndef GNURADIO_TEST_UNLISTABLE_DIRECTORY_HPP
#define GNURADIO_TEST_UNLISTABLE_DIRECTORY_HPP

#include <filesystem>
#include <string>
#include <system_error>
#include <tuple>

// Empty when this process cannot list a directory whose permissions were removed; otherwise the reason a test of an
// unlistable directory cannot run. Root, and a process allowed to override file permissions, list such a directory.
[[nodiscard]] inline std::string unlistableDirectorySkipReason(const std::filesystem::path& probe) {
    namespace fs = std::filesystem;
    std::error_code ignored;
    std::ignore = fs::create_directory(probe, ignored);
    fs::permissions(probe, fs::perms::none, ignored);
    std::error_code listing;
    std::ignore = fs::directory_iterator(probe, listing);
    fs::permissions(probe, fs::perms::owner_all, ignored);
    fs::remove(probe, ignored);
    return listing ? std::string{} : std::string{"this process lists a directory whose permissions were removed, as root does"};
}

#endif // GNURADIO_TEST_UNLISTABLE_DIRECTORY_HPP
