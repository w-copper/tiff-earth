// tiff-earth-tiles: standalone GDAL XYZ tile server for the TiffEarth Tauri app.
// Contract mirrors desktop/tile_server.py: the first stdout line carries the
// startup metadata JSON; HTTP endpoints serve /health, /metadata and XYZ tiles.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>

#include "cpl_conv.h"
#include "gdal.h"
#include "httplib.h"
#include "nlohmann/json.hpp"

#include "raster_service.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

std::string wide_to_utf8(const std::wstring& value) {
#if defined(_WIN32)
    if (value.empty()) {
        return std::string();
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string converted(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), &converted[0], size,
                        nullptr, nullptr);
    return converted;
#else
    (void)value;
    return std::string();
#endif
}

int serve(const std::map<std::string, std::string>& options) {
    const auto source_arg = options.find("--source");
    const auto cache_arg = options.find("--cache-dir");
    if (source_arg == options.end() || cache_arg == options.end()) {
        throw std::runtime_error("usage: tiff-earth-tiles --source <raster> --cache-dir <dir> [--host h] [--port p]");
    }
    std::string host = "127.0.0.1";
    const auto host_arg = options.find("--host");
    if (host_arg != options.end() && !host_arg->second.empty()) {
        host = host_arg->second;
    }

    GDALAllRegister();
    GDALSetCacheMax(128 * 1024 * 1024);

    RasterTileService service(fs::path(source_arg->second), fs::path(cache_arg->second));

    httplib::Server server;
    server.set_default_headers({
        {"Access-Control-Allow-Origin", "*"},
        {"Cache-Control", "no-store"},
    });
    std::atomic<int> bound_port{0};
    server.Get("/health", [](const httplib::Request&, httplib::Response& response) {
        response.set_content("{\"ok\":true}", "application/json");
    });
    server.Get("/progress", [&](const httplib::Request&, httplib::Response& response) {
        response.set_content(service.progress_json(), "application/json");
    });
    server.Get("/metadata", [&](const httplib::Request&, httplib::Response& response) {
        response.set_content(service.metadata_json(bound_port.load()), "application/json");
    });
    server.Get(R"(/tiles/(\d+)/(\d+)/(\d+)\.png)",
               [&](const httplib::Request& request, httplib::Response& response) {
                   try {
                       const int z = std::stoi(request.matches[1].str());
                       const int x = std::stoi(request.matches[2].str());
                       const int y = std::stoi(request.matches[3].str());
                       response.set_header("Cache-Control", "public, max-age=3600");
                       response.set_content(service.tile_png(z, x, y), "image/png");
                   } catch (const std::exception& error) {
                       nlohmann::json payload = {{"ok", false}, {"error", error.what()}};
                       response.status = 500;
                       response.set_content(payload.dump(), "application/json");
                   }
               });

    int requested_port = 0;
    const auto port_arg = options.find("--port");
    if (port_arg != options.end() && !port_arg->second.empty()) {
        requested_port = std::stoi(port_arg->second);
    }

    int port = 0;
    if (requested_port > 0) {
        if (!server.bind_to_port(host, requested_port)) {
            throw std::runtime_error("failed to bind tile server port " + std::to_string(requested_port) + " on " + host);
        }
        port = requested_port;
    } else {
        port = server.bind_to_any_port(host);
    }
    if (port <= 0) {
        throw std::runtime_error("failed to bind tile server port on " + host);
    }
    bound_port.store(port);
    std::thread server_thread([&server] { server.listen_after_bind(); });
    for (int waited = 0; !server.is_running() && waited < 5000; ++waited) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!server.is_running()) {
        throw std::runtime_error("tile server failed to start listening");
    }
    std::cerr << "tile server ready source=" << source_arg->second << " port=" << port << std::endl;
    // First stdout line: startup metadata JSON, exactly like tile_server.py.
    std::cout << service.metadata_json(port) << "\n";
    std::cout.flush();
    server_thread.join();
    return 0;
}

}  // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    std::map<std::string, std::string> options;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string key = wide_to_utf8(argv[i]);
        if (key.rfind("--", 0) == 0) {
            options[key] = wide_to_utf8(argv[i + 1]);
        }
    }
    try {
        return serve(options);
    } catch (const std::exception& error) {
        nlohmann::json payload = {{"ok", false}, {"error", error.what()}, {"type", "RuntimeError"}};
        std::cout << payload.dump() << "\n";
        std::cout.flush();
        return 1;
    } catch (...) {
        nlohmann::json payload = {{"ok", false}, {"error", "unknown failure"}, {"type", "UnknownError"}};
        std::cout << payload.dump() << "\n";
        std::cout.flush();
        return 1;
    }
}
#else
int main(int argc, char** argv) {
    std::map<std::string, std::string> options;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string key = argv[i];
        if (key.rfind("--", 0) == 0) {
            options[key] = argv[i + 1];
        }
    }
    try {
        return serve(options);
    } catch (const std::exception& error) {
        nlohmann::json payload = {{"ok", false}, {"error", error.what()}, {"type", "RuntimeError"}};
        std::cout << payload.dump() << "\n";
        std::cout.flush();
        return 1;
    } catch (...) {
        nlohmann::json payload = {{"ok", false}, {"error", "unknown failure"}, {"type", "UnknownError"}};
        std::cout << payload.dump() << "\n";
        std::cout.flush();
        return 1;
    }
}
#endif
