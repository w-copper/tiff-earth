// tiff-earth-tiles: standalone GDAL XYZ tile server for the TiffEarth Tauri app.
// Contract mirrors desktop/tile_server.py: the first stdout line carries the
// startup metadata JSON; HTTP endpoints serve /health, /metadata and XYZ tiles.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "cpl_conv.h"
#include "cpl_error.h"
#include "cpl_string.h"
#include "gdal.h"
#include "gdal_utils.h"
#include "httplib.h"
#include "nlohmann/json.hpp"
#include "ogr_api.h"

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

// Converts any OGR-readable vector source (Shapefile / GeoPackage / CSV /
// KML / ...) into a single WGS84 GeoJSON FeatureCollection written to --out.
// Multiple input layers are merged. Used by the Tauri shell through the
// load_vector command; no HTTP server is started in this mode.
int export_vector(const std::map<std::string, std::string>& options) {
    const auto source_arg = options.find("--export-vector");
    const auto out_arg = options.find("--out");
    if (source_arg == options.end() || out_arg == options.end()) {
        throw std::runtime_error("usage: tiff-earth-tiles --export-vector <source> --out <geojson>");
    }
    const std::string source = source_arg->second;
    const std::string destination = out_arg->second;

    GDALAllRegister();
    char** open_options = nullptr;
    open_options = CSLSetNameValue(open_options, "X_POSSIBLE_NAMES", "lon,longitude,x");
    open_options = CSLSetNameValue(open_options, "Y_POSSIBLE_NAMES", "lat,latitude,y");
    GDALDatasetH dataset =
        GDALOpenEx(source.c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, open_options, nullptr);
    CSLDestroy(open_options);
    if (dataset == nullptr) {
        const std::string detail = CPLGetLastErrorMsg();
        throw std::runtime_error(std::string("无法打开矢量文件") +
                                 (detail.empty() ? "（文件不存在或格式不受支持）" : "：" + detail));
    }
    const int layer_count = GDALDatasetGetLayerCount(dataset);
    if (layer_count <= 0) {
        GDALClose(dataset);
        throw std::runtime_error("文件中没有矢量图层");
    }

    nlohmann::json merged = {{"type", "FeatureCollection"}, {"features", nlohmann::json::array()}};
    long long total_features = 0;
    long long geometry_features = 0;
    for (int index = 0; index < layer_count; ++index) {
        OGRLayerH layer = GDALDatasetGetLayer(dataset, index);
        if (layer == nullptr) {
            continue;
        }
        std::string layer_name = OGR_L_GetName(layer);
        std::string escaped_name;
        for (const char ch : layer_name) {
            if (ch == '"') {
                escaped_name += "\"\"";
            } else {
                escaped_name += ch;
            }
        }
        const std::string temporary =
            destination + ".layer" + std::to_string(index) + ".tmp.geojson";
        std::vector<std::string> arguments = {
            "-f", "GeoJSON", "-t_srs", "EPSG:4326", "-lco", "RFC7946=YES",
            "-lco", "COORDINATE_PRECISION=7",
        };
        // CSV and other geometry-only sources carry no CRS: assume WGS84 so
        // -t_srs does not fail with "cannot transform" for lon/lat columns.
        if (OGR_L_GetSpatialRef(layer) == nullptr) {
            arguments.push_back("-a_srs");
            arguments.push_back("EPSG:4326");
        }
        // Restrict to this layer only when the source has several of them;
        // single-layer sources translate as-is (SQL is fragile with odd names).
        if (layer_count > 1) {
            arguments.push_back("-sql");
            arguments.push_back("SELECT * FROM \"" + escaped_name + "\"");
        }
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (auto& argument : arguments) {
            argv.push_back(const_cast<char*>(argument.c_str()));
        }
        argv.push_back(nullptr);
        GDALVectorTranslateOptions* translate_options = GDALVectorTranslateOptionsNew(argv.data(), nullptr);
        CPLErrorReset();
        GDALDatasetH translated =
            GDALVectorTranslate(temporary.c_str(), nullptr, 1, &dataset, translate_options, nullptr);
        GDALVectorTranslateOptionsFree(translate_options);
        if (translated == nullptr) {
            GDALClose(dataset);
            throw std::runtime_error(std::string("矢量转换失败：") + CPLGetLastErrorMsg());
        }
        GDALClose(translated);

        std::ifstream stream(temporary, std::ios::binary);
        nlohmann::json layer_json = nlohmann::json::parse(stream, nullptr, false);
        stream.close();
        std::remove(temporary.c_str());
        if (layer_json.is_discarded()) {
            GDALClose(dataset);
            throw std::runtime_error("矢量转换结果解析失败");
        }
        if (layer_json.contains("features") && layer_json["features"].is_array()) {
            for (auto& feature : layer_json["features"]) {
                ++total_features;
                if (feature.contains("geometry") && !feature["geometry"].is_null()) {
                    ++geometry_features;
                }
                merged["features"].push_back(feature);
            }
        }
    }
    GDALClose(dataset);
    if (total_features == 0) {
        throw std::runtime_error("图层中没有要素数据");
    }
    if (geometry_features == 0) {
        throw std::runtime_error("未识别到几何坐标（CSV 需要 lon/lat 或 x/y 列）");
    }

    std::ofstream output(destination, std::ios::binary);
    if (!output) {
        throw std::runtime_error("无法写入转换结果：" + destination);
    }
    output << merged.dump();
    output.close();
    nlohmann::json payload = {
        {"ok", true}, {"path", destination}, {"layers", layer_count}, {"features", total_features},
    };
    std::cout << payload.dump() << "\n";
    std::cout.flush();
    return 0;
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

    const auto render_arg = options.find("--render");
    const std::string render_json = render_arg == options.end() ? std::string() : render_arg->second;
    RasterTileService service(fs::path(source_arg->second), fs::path(cache_arg->second), render_json);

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
        if (options.count("--export-vector") > 0) {
            return export_vector(options);
        }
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
        if (options.count("--export-vector") > 0) {
            return export_vector(options);
        }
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
