#pragma once
#include <cstdlib>
#include <filesystem>
#include <stdexcept>

namespace demo {
struct TempDir {
    std::filesystem::path path;
    TempDir() {
        char name[] = "./kvse-test-XXXXXX";
        if (!::mkdtemp(name))
            throw std::runtime_error("mkdtemp failed");
        path = std::filesystem::canonical(name);
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
} // namespace demo
