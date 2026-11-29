#pragma once

#include <Geode/utils/web.hpp>
#include <chrono>
#include <filesystem>

namespace mr::compat {
template <class Path>
std::filesystem::path nativePath(Path const& path) { return std::filesystem::path(path.native()); }

template <class Input>
void blur(Input* input) {
    if constexpr (requires { input->unfocus(); }) input->unfocus();
    else input->defocus();
}

template <class Request>
void webTimeout(Request& request, int seconds) {
    if constexpr (requires { request.timeout(std::chrono::seconds{seconds}); })
        request.timeout(std::chrono::seconds{seconds});
    else
        request.timeout(asp::Duration::fromSecs(seconds));
}
}
