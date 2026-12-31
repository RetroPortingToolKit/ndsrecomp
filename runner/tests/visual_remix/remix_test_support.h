// Shared by the Visual Remix tests: a check macro and a way to read what the
// adapter wrote to stderr.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

namespace remix_test {

inline int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            ++remix_test::g_failures;                                            \
            std::cout << "FAIL " << __LINE__ << ": " #cond << std::endl;         \
        }                                                                        \
    } while (0)

// A private directory under the system temporary directory, removed at exit.
inline const std::filesystem::path& sandbox() {
    static const std::filesystem::path path = [] {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        auto made = std::filesystem::temp_directory_path() /
                    ("ndsrecomp-visual-remix-" + std::to_string(nonce));
        std::error_code ec;
        std::filesystem::create_directories(made, ec);
        return made;
    }();
    return path;
}

inline std::string stderr_file() { return (sandbox() / "stderr.txt").string(); }

inline bool capture_stderr() {
    return std::freopen(stderr_file().c_str(), "w", stderr) != nullptr;
}

inline std::string stderr_text() {
    std::fflush(stderr);
    std::ifstream in(stderr_file(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

inline std::size_t count_of(const std::string& text, const std::string& what) {
    std::size_t n = 0;
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}

inline std::size_t line_count(const std::string& text) { return count_of(text, "\n"); }

// A picture with no two neighbours alike. Alpha is deliberately not opaque so
// the tests see what the adapter does with it.
inline std::vector<std::uint32_t> test_picture(int width, int height, std::uint32_t seed) {
    std::vector<std::uint32_t> pixels(std::size_t(width) * std::size_t(height));
    for (std::size_t i = 0; i < pixels.size(); ++i)
        pixels[i] = (std::uint32_t(i) * 2654435761u + seed) & 0x00ffffffu;
    return pixels;
}

inline int finish(const char* name) {
    std::fflush(stderr);
    std::error_code ec;
    std::filesystem::remove_all(sandbox(), ec);
    if (g_failures) {
        std::cout << name << ": " << g_failures << " failure(s)" << std::endl;
        return 1;
    }
    std::cout << name << ": ok" << std::endl;
    return 0;
}

}  // namespace remix_test
