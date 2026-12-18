#include "raster_service.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <process.h>
#endif
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>

#include "cpl_conv.h"
#include "cpl_vsi.h"
#include "gdal.h"
#include "gdal_priv.h"
#include "gdal_utils.h"
#include "nlohmann/json.hpp"
#include "ogr_spatialref.h"

namespace {

constexpr int kTileSize = 256;
constexpr double kWorldSize = 40075016.68557849;
constexpr int kMaxZoom = 18;
constexpr int kMaxPreviewDimension = 8192;
constexpr int kQuickPreviewDimension = 1024;
constexpr int kPreviewSampleDimension = 1024;
constexpr int kQuickSampleDimension = 256;

std::string path_to_utf8(const fs::path& path) {
#if defined(_WIN32)
    return path.u8string();
#else
    return path.string();
#endif
}

std::string ascii_lower(std::string value) {
    for (char& c : value) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return value;
}

std::string format_double(double value) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.17g", value);
    return buffer;
}

// FNV-1a 64-bit; only used as a cache directory key (uniqueness, not crypto).
std::string cache_key(const std::string& raw) {
    unsigned long long hash = 1469598103934665603ULL;
    for (unsigned char c : raw) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%016llx", hash);
    return buffer;
}

// Mirrors numpy.percentile(values, q, method="linear") on a sorted copy.
double percentile_sorted(std::vector<float>& values, double percentile) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    double index = static_cast<double>(values.size() - 1) * percentile / 100.0;
    size_t lower = static_cast<size_t>(std::floor(index));
    double fraction = index - static_cast<double>(lower);
    if (lower + 1 >= values.size() || fraction == 0.0) {
        return static_cast<double>(values[lower]);
    }
    double a = static_cast<double>(values[lower]);
    double b = static_cast<double>(values[lower + 1]);
    // numpy _lerp: for t >= 0.5 uses b - (b - a) * (1 - t), else a + (b - a) * t.
    if (fraction >= 0.5) {
        return b - (b - a) * (1.0 - fraction);
    }
    return a + (b - a) * fraction;
}

// Mirrors rsinspect.raster._gsd.
double compute_gsd(const SourceInfo& info) {
    if (!info.has_geotransform) {
        return 0.0;
    }
    double px = std::hypot(info.gt[1], info.gt[4]);
    double py = std::hypot(info.gt[2], info.gt[5]);
    if (!std::isfinite(px + py) || px <= 0) {
        return 0.0;
    }
    double gsd = (px + py) / 2.0;
    std::string head = ascii_lower(info.crs_wkt.substr(0, 6));
    size_t first = info.crs_wkt.find_first_not_of(" \t\r\n");
    head = ascii_lower(first == std::string::npos ? std::string() : info.crs_wkt.substr(first, 6));
    if (head == "geogcs") {
        gsd *= 111320.0;
    }
    return std::round(gsd * 10000.0) / 10000.0;
}

struct CoordinateTransformResult {
    std::vector<double> xs;
    std::vector<double> ys;
};

CoordinateTransformResult transform_points(const std::string& src_wkt, int target_epsg,
                                           const std::vector<std::pair<double, double>>& points) {
    OGRSpatialReferenceH source = OSRNewSpatialReference(nullptr);
    if (!source) {
        throw std::runtime_error("cannot create source spatial reference");
    }
    OGRSpatialReferenceH target = nullptr;
    OGRCoordinateTransformationH transformation = nullptr;
    CoordinateTransformResult result;
    try {
        std::string wkt = src_wkt;
        if (OSRSetFromUserInput(source, wkt.c_str()) != OGRERR_NONE) {
            throw std::runtime_error("cannot parse source CRS: " + wkt.substr(0, 120));
        }
        OSRSetAxisMappingStrategy(source, OAMS_TRADITIONAL_GIS_ORDER);
        target = OSRNewSpatialReference(nullptr);
        if (!target || OSRImportFromEPSG(target, target_epsg) != OGRERR_NONE) {
            throw std::runtime_error("cannot create target spatial reference");
        }
        OSRSetAxisMappingStrategy(target, OAMS_TRADITIONAL_GIS_ORDER);
        transformation = OCTNewCoordinateTransformation(source, target);
        if (!transformation) {
            throw std::runtime_error("cannot create coordinate transformation");
        }
        result.xs.reserve(points.size());
        result.ys.reserve(points.size());
        for (const auto& point : points) {
            result.xs.push_back(point.first);
            result.ys.push_back(point.second);
        }
        if (!OCTTransform(transformation, static_cast<int>(result.xs.size()), result.xs.data(),
                          result.ys.data(), nullptr)) {
            // Match pyproj semantics: failed points become inf, the rest still transform.
            for (double& value : result.xs) {
                if (!std::isfinite(value)) {
                    value = std::numeric_limits<double>::infinity();
                }
            }
            for (double& value : result.ys) {
                if (!std::isfinite(value)) {
                    value = std::numeric_limits<double>::infinity();
                }
            }
        }
    } catch (...) {
        if (transformation) {
            OCTDestroyCoordinateTransformation(transformation);
        }
        if (target) {
            OSRDestroySpatialReference(target);
        }
        OSRDestroySpatialReference(source);
        throw;
    }
    OCTDestroyCoordinateTransformation(transformation);
    OSRDestroySpatialReference(target);
    OSRDestroySpatialReference(source);
    return result;
}

struct TranslateProgressCtx {
    std::atomic<double>* progress;
    double from;
    double to;
};

bool diag_enabled() {
    static const bool enabled = std::getenv("TIFF_EARTH_DIAG") != nullptr;
    return enabled;
}

void diag(const std::string& message) {
    if (!diag_enabled()) {
        return;
    }
    static const auto start = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    std::cerr << "[diag " << ms << "ms pid=" <<
#ifdef _WIN32
        _getpid()
#else
        getpid()
#endif
              << "] " << message << std::endl;
}

int CPL_STDCALL map_translate_progress(double complete, const char* /*message*/, void* raw) {
    auto* ctx = static_cast<TranslateProgressCtx*>(raw);
    if (complete < 0.0) {
        complete = 0.0;
    }
    if (complete > 1.0) {
        complete = 1.0;
    }
    diag("translate progress " + std::to_string(complete));
    ctx->progress->store(ctx->from + (ctx->to - ctx->from) * complete);
    return TRUE;
}

struct RampStop {
    double position;
    unsigned char red;
    unsigned char green;
    unsigned char blue;
};

// Color ramps for pseudocolor rendering. 256-level lookup computed by linear
// interpolation between the control points.
void ramp_color(const std::string& ramp, unsigned char value, unsigned char out[3]) {
    static const std::vector<RampStop> terrain = {
        {0.00, 0, 0, 128},   {0.25, 0, 128, 0},   {0.50, 255, 255, 0},
        {0.75, 139, 69, 19}, {1.00, 255, 255, 255},
    };
    static const std::vector<RampStop> rainbow = {
        {0.00, 0, 0, 255},   {0.25, 0, 255, 255}, {0.50, 0, 255, 0},
        {0.75, 255, 255, 0}, {1.00, 255, 0, 0},
    };
    static const std::vector<RampStop> heat = {
        {0.00, 0, 0, 0}, {0.33, 255, 0, 0}, {0.66, 255, 255, 0}, {1.00, 255, 255, 255},
    };
    static const std::vector<RampStop> viridis = {
        {0.00, 68, 1, 84},    {0.25, 59, 82, 139}, {0.50, 33, 145, 140},
        {0.75, 94, 201, 98},  {1.00, 253, 231, 37},
    };
    const std::vector<RampStop>* stops = &terrain;
    if (ramp == "rainbow") {
        stops = &rainbow;
    } else if (ramp == "heat") {
        stops = &heat;
    } else if (ramp == "viridis") {
        stops = &viridis;
    } else if (ramp == "gray") {
        out[0] = value;
        out[1] = value;
        out[2] = value;
        return;
    }
    const double position = static_cast<double>(value) / 255.0;
    const auto& table = *stops;
    for (size_t index = 1; index < table.size(); ++index) {
        if (position <= table[index].position) {
            const RampStop& low = table[index - 1];
            const RampStop& high = table[index];
            const double span = high.position - low.position;
            const double fraction = span <= 0 ? 0.0 : (position - low.position) / span;
            out[0] = static_cast<unsigned char>(std::lround(
                low.red + (high.red - low.red) * fraction));
            out[1] = static_cast<unsigned char>(std::lround(
                low.green + (high.green - low.green) * fraction));
            out[2] = static_cast<unsigned char>(std::lround(
                low.blue + (high.blue - low.blue) * fraction));
            return;
        }
    }
    out[0] = table.back().red;
    out[1] = table.back().green;
    out[2] = table.back().blue;
}

}  // namespace

RasterTileService::RasterTileService(const fs::path& source, const fs::path& cache_dir,
                                     const std::string& render_json)
    : source_(fs::weakly_canonical(source)), cache_dir_(cache_dir.lexically_normal()) {
    std::error_code error;
    if (!fs::exists(source_, error)) {
        throw std::runtime_error("source does not exist: " + path_to_utf8(source_));
    }
    fs::create_directories(cache_dir_, error);
    info_ = read_source();
    if (info_.crs_wkt.empty()) {
        throw std::runtime_error("raster has no CRS; cannot place it on Earth");
    }
    parse_render(render_json);
    const auto size = static_cast<unsigned long long>(fs::file_size(source_, error));
    const auto last_write = fs::last_write_time(source_, error);
    const auto mtime_ns = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(last_write.time_since_epoch()).count());
    key_ = cache_key(path_to_utf8(source_) + "|" + std::to_string(size) + "|" + std::to_string(mtime_ns) +
                     "|" + render_key_);
    dataset_dir_ = cache_dir_ / key_;
    fs::create_directories(dataset_dir_, error);
    preview_path_ = dataset_dir_ / "preview.cog.tif";
    quick_path_ = dataset_dir_ / "preview-quick.tif";
    compute_bounds();
    const int max_dimension = std::max(info_.width, info_.height);
    preview_ratio_ = std::min(1.0, static_cast<double>(kMaxPreviewDimension) / max_dimension);
    quick_ratio_ = std::min(1.0, static_cast<double>(kQuickPreviewDimension) / max_dimension);
    if (!(info_.gsd_m > 0)) {
        max_zoom_ = 14;
    } else {
        const double center_lat = (bounds_[1] + bounds_[3]) / 2.0;
        const double equatorial_resolution = 156543.03392804097 * std::cos(center_lat * 3.14159265358979323846 / 180.0);
        const double preview_gsd = info_.gsd_m / preview_ratio_;
        const int zoom = static_cast<int>(std::ceil(std::log2(equatorial_resolution / preview_gsd)));
        max_zoom_ = std::max(0, std::min(kMaxZoom, zoom));
    }
    // The COG pipeline runs in the background; tiles are served from a small
    // quick preview until the full-resolution pyramid is ready.
    build_thread_ = std::thread(&RasterTileService::build_pipeline, this);
}

RasterTileService::~RasterTileService() {
    if (build_thread_.joinable()) {
        build_thread_.join();
    }
}

SourceInfo RasterTileService::read_source() const {
    const std::string source_utf8 = path_to_utf8(source_);
    GDALDatasetH dataset = GDALOpen(source_utf8.c_str(), GA_ReadOnly);
    if (!dataset) {
        throw std::runtime_error("cannot open raster: " + source_utf8);
    }
    SourceInfo info;
    try {
        info.width = GDALGetRasterXSize(dataset);
        info.height = GDALGetRasterYSize(dataset);
        info.band_count = GDALGetRasterCount(dataset);
        const char* projection = GDALGetProjectionRef(dataset);
        info.crs_wkt = projection ? projection : "";
        info.has_geotransform = GDALGetGeoTransform(dataset, info.gt) == CE_None;
        info.band_descriptions.assign(info.band_count, std::string());
        info.band_wavelengths.assign(info.band_count, std::numeric_limits<double>::quiet_NaN());
        for (int index = 1; index <= info.band_count; ++index) {
            GDALRasterBandH band = GDALGetRasterBand(dataset, index);
            const char* description = GDALGetDescription(band);
            info.band_descriptions[static_cast<size_t>(index - 1)] = description ? description : "";
            for (const char* key : {"WAVELENGTH", "CENTRAL_WAVELENGTH", "Wavelength"}) {
                const char* raw = GDALGetMetadataItem(band, key, nullptr);
                if (!raw || !*raw) {
                    continue;
                }
                char* end = nullptr;
                const double value = std::strtod(raw, &end);
                if (end != raw) {
                    info.band_wavelengths[static_cast<size_t>(index - 1)] =
                        value > 100.0 ? value / 1000.0 : value;
                    break;
                }
            }
        }
        info.gsd_m = compute_gsd(info);
    } catch (...) {
        GDALClose(dataset);
        throw;
    }
    GDALClose(dataset);
    return info;
}

// Mirrors rsinspect.raster._pick_bands.
std::vector<int> RasterTileService::pick_bands(const SourceInfo& info) const {
    std::map<std::string, int> named;
    for (int index = 0; index < info.band_count; ++index) {
        std::string description = ascii_lower(info.band_descriptions[static_cast<size_t>(index)]);
        if (!description.empty()) {
            named[description] = index;
        }
    }
    const auto lookup = [&named](const char* key) -> int {
        auto it = named.find(key);
        return it == named.end() ? -1 : it->second;
    };
    const int red = lookup("red");
    const int green = lookup("green");
    const int blue = lookup("blue");
    if (red >= 0 && green >= 0 && blue >= 0) {
        return {red, green, blue};
    }
    const int band4 = lookup("band_4");
    const int band3 = lookup("band_3");
    const int band2 = lookup("band_2");
    if (band4 >= 0 && band3 >= 0 && band2 >= 0) {
        return {band4, band3, band2};
    }
    std::map<int, double> wavelengths;
    for (int index = 0; index < info.band_count; ++index) {
        const double wavelength = info.band_wavelengths[static_cast<size_t>(index)];
        if (std::isfinite(wavelength)) {
            wavelengths[index] = wavelength;
        }
    }
    if (wavelengths.size() >= 3) {
        const auto nearest = [&wavelengths](double target) {
            int best = wavelengths.begin()->first;
            double best_distance = std::numeric_limits<double>::infinity();
            for (const auto& entry : wavelengths) {
                const double distance = std::fabs(entry.second - target);
                if (distance < best_distance) {
                    best_distance = distance;
                    best = entry.first;
                }
            }
            return best;
        };
        return {nearest(0.65), nearest(0.55), nearest(0.46)};
    }
    if (info.band_count >= 3) {
        return {0, 1, 2};
    }
    return {0};
}

// Mirrors tile_server.py::_sample_geometry.
std::vector<std::pair<double, double>> RasterTileService::sample_geometry(int count) const {
    if (!info_.has_geotransform) {
        throw std::runtime_error("raster has no geotransform");
    }
    const double* transform = info_.gt;
    const double width = static_cast<double>(info_.width);
    const double height = static_cast<double>(info_.height);
    std::vector<std::pair<double, double>> points;
    points.reserve(static_cast<size_t>(count) * 4);
    for (int i = 0; i < count; ++i) {
        const double fraction = static_cast<double>(i) / static_cast<double>(count - 1);
        const double column = fraction * width;
        const double row = fraction * height;
        points.emplace_back(transform[0] + column * transform[1], transform[3] + column * transform[4]);
        points.emplace_back(transform[0] + width * transform[1] + row * transform[2],
                            transform[3] + width * transform[4] + row * transform[5]);
        points.emplace_back(transform[0] + column * transform[1] + height * transform[2],
                            transform[3] + column * transform[4] + height * transform[5]);
        points.emplace_back(transform[0] + row * transform[2], transform[3] + row * transform[5]);
    }
    return points;
}

void RasterTileService::compute_bounds() {
    const auto points = sample_geometry(25);
    const auto wgs84 = transform_points(info_.crs_wkt, 4326, points);
    const auto web_mercator = transform_points(info_.crs_wkt, 3857, points);
    const double limit = 85.05112878;
    bounds_ = {*std::min_element(wgs84.xs.begin(), wgs84.xs.end()),
               std::max(-limit, *std::min_element(wgs84.ys.begin(), wgs84.ys.end())),
               *std::max_element(wgs84.xs.begin(), wgs84.xs.end()),
               std::min(limit, *std::max_element(wgs84.ys.begin(), wgs84.ys.end()))};
    bounds_3857_ = {*std::min_element(web_mercator.xs.begin(), web_mercator.xs.end()),
                    *std::min_element(web_mercator.ys.begin(), web_mercator.ys.end()),
                    *std::max_element(web_mercator.xs.begin(), web_mercator.xs.end()),
                    *std::max_element(web_mercator.ys.begin(), web_mercator.ys.end())};
}

void RasterTileService::set_phase(Phase phase) {
    diag("set_phase -> " + std::to_string(static_cast<int>(phase)));
    phase_.store(phase);
    std::lock_guard<std::mutex> lock(ready_mutex_);
    ready_cv_.notify_all();
}

// Background pipeline: quick low-res COG first (fast, blurry), then the full
// COG pyramid. If a cached full COG exists from a previous run, it is used
// directly and no quick preview is built.
void RasterTileService::build_pipeline() {
    diag("pipeline start");
    try {
        std::error_code error;
        if (fs::exists(preview_path_, error) && fs::file_size(preview_path_, error) > 0 && !error) {
            diag("pipeline fast-path: cached COG");
            progress_.store(1.0);
            set_phase(Phase::READY);
            return;
        }
        if (!fs::exists(quick_path_, error)) {
            diag("pipeline quick build start");
            set_phase(Phase::QUICK);
            build_cog(quick_path_, quick_ratio_, kQuickSampleDimension, 0.0, 0.10);
            diag("pipeline quick build done");
        }
        diag("pipeline full build start");
        set_phase(Phase::COG);
        build_cog(preview_path_, preview_ratio_, kPreviewSampleDimension, 0.10, 0.98);
        diag("pipeline full build done, marking READY");
        progress_.store(1.0);
        set_phase(Phase::READY);
        diag("pipeline READY set, cleaning quick files");
        // Best-effort cleanup; in-flight tile renders retry against the full
        // COG if the quick files vanish underneath them.
        fs::remove(quick_path_, error);
        fs::remove_all(dataset_dir_ / "tiles-quick", error);
        diag("pipeline cleanup done");
    } catch (const std::exception& err) {
        std::cerr << "preview build failed: " << err.what() << std::endl;
        {
            std::lock_guard<std::mutex> lock(ready_mutex_);
            build_error_ = err.what();
        }
        set_phase(Phase::FAILED);
    } catch (...) {
        std::cerr << "preview build failed: unknown error" << std::endl;
        {
            std::lock_guard<std::mutex> lock(ready_mutex_);
            build_error_ = "unknown error";
        }
        set_phase(Phase::FAILED);
    }
}

void RasterTileService::parse_render(const std::string& render_json) {
    if (render_json.empty()) {
        render_key_ = "auto";
        return;
    }
    nlohmann::json parsed = nlohmann::json::parse(render_json, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        render_key_ = "auto";
        return;
    }
    if (parsed.contains("mode") && parsed["mode"].is_string()) {
        render_.mode = ascii_lower(parsed["mode"].get<std::string>());
    }
    if (render_.mode != "rgb" && render_.mode != "gray" && render_.mode != "pseudocolor") {
        render_.mode = "auto";
    }
    const auto read_int = [&parsed](const char* key) -> int {
        if (parsed.contains(key) && parsed[key].is_number_integer()) {
            return parsed[key].get<int>();
        }
        return 0;
    };
    const auto clamp_band = [this](int band) -> int {
        if (band < 0) {
            return 0;
        }
        if (band > info_.band_count) {
            return info_.band_count;
        }
        return band;
    };
    render_.red = clamp_band(read_int("red"));
    render_.green = clamp_band(read_int("green"));
    render_.blue = clamp_band(read_int("blue"));
    render_.gray = clamp_band(read_int("gray"));
    if (parsed.contains("ramp") && parsed["ramp"].is_string()) {
        render_.ramp = ascii_lower(parsed["ramp"].get<std::string>());
    }
    if (parsed.contains("stretch") && parsed["stretch"].is_array() && parsed["stretch"].size() == 2 &&
        parsed["stretch"][0].is_number() && parsed["stretch"][1].is_number()) {
        double low = parsed["stretch"][0].get<double>();
        double high = parsed["stretch"][1].get<double>();
        if (std::isfinite(low) && std::isfinite(high) && high > low) {
            render_.low_percentile = std::max(0.0, std::min(49.0, low));
            render_.high_percentile = std::max(51.0, std::min(100.0, high));
        }
    }
    pseudocolor_ = render_.mode == "pseudocolor";
    nlohmann::json canonical = {
        {"mode", render_.mode},        {"red", render_.red},         {"green", render_.green},
        {"blue", render_.blue},        {"gray", render_.gray},       {"ramp", render_.ramp},
        {"low", render_.low_percentile}, {"high", render_.high_percentile},
    };
    render_key_ = canonical.dump();
}

// Mirrors tile_server.py::_prepare_preview via the GDALTranslate C API with the
// exact argv that Python's TranslateOptions generates; writes target + ".tmp"
// and renames atomically so a killed build never leaves a truncated COG.
void RasterTileService::build_cog(const fs::path& target, double out_ratio, int sample_dim,
                                  double progress_from, double progress_to) {
    progress_.store(progress_from);
    std::error_code error;
    fs::path temporary = target;
    temporary += ".tmp";
    fs::remove(temporary, error);
    const std::string source_utf8 = path_to_utf8(source_);
    GDALDatasetH dataset = GDALOpen(source_utf8.c_str(), GA_ReadOnly);
    if (!dataset) {
        throw std::runtime_error("cannot open raster: " + source_utf8);
    }
    try {
        std::vector<int> indices;
        if (pseudocolor_) {
            const int band = render_.gray > 0 ? render_.gray : 1;
            indices = {std::max(0, std::min(info_.band_count, band) - 1)};
        } else if (render_.mode == "gray") {
            const int band = std::max(0, std::min(info_.band_count, render_.gray > 0 ? render_.gray : 1) - 1);
            indices = {band, band, band};
        } else if (render_.mode == "rgb" && render_.red > 0 && render_.green > 0 && render_.blue > 0) {
            indices = {render_.red - 1, render_.green - 1, render_.blue - 1};
        } else {
            indices = pick_bands(info_);
        }
        if (!pseudocolor_ && indices.size() == 1) {
            indices = {indices[0], indices[0], indices[0]};
        }
        preview_bands_ = static_cast<int>(indices.size());
        const double sample_ratio =
            std::min(1.0, static_cast<double>(sample_dim) / std::max(info_.width, info_.height));
        const int sample_width = std::max(1, static_cast<int>(std::lround(info_.width * sample_ratio)));
        const int sample_height = std::max(1, static_cast<int>(std::lround(info_.height * sample_ratio)));
        const int out_width = std::max(1, static_cast<int>(std::lround(info_.width * out_ratio)));
        const int out_height = std::max(1, static_cast<int>(std::lround(info_.height * out_ratio)));

        std::vector<std::string> args;
        args.reserve(64);
        args.insert(args.end(), {"-of", "COG", "-ot", "Byte", "-mask", "1"});
        for (int index : indices) {
            args.insert(args.end(), {"-b", std::to_string(index + 1)});
        }
        args.insert(args.end(), {"-outsize", std::to_string(out_width), std::to_string(out_height)});
        for (int index : indices) {
            GDALRasterBandH band = GDALGetRasterBand(dataset, index + 1);
            if (!band) {
                throw std::runtime_error("cannot read raster band " + std::to_string(index + 1));
            }
            std::vector<float> sample(static_cast<size_t>(sample_width) * static_cast<size_t>(sample_height));
            if (GDALRasterIO(band, GF_Read, 0, 0, info_.width, info_.height, sample.data(), sample_width,
                             sample_height, GDT_Float32, 0, 0) != CE_None) {
                throw std::runtime_error("cannot read raster band " + std::to_string(index + 1));
            }
            int has_nodata = FALSE;
            const double nodata = GDALGetRasterNoDataValue(band, &has_nodata);
            std::vector<float> values;
            values.reserve(sample.size());
            for (float value : sample) {
                if (!std::isfinite(value)) {
                    continue;
                }
                if (has_nodata && static_cast<double>(value) == nodata) {
                    continue;
                }
                values.push_back(value);
            }
            double low = 0.0;
            double high = 255.0;
            if (!values.empty()) {
                low = percentile_sorted(values, render_.low_percentile);
                high = percentile_sorted(values, render_.high_percentile);
            }
            if (high <= low) {
                high = low + std::max(std::fabs(low) * 0.01, 1e-6);
            }
            // Python TranslateOptions scaleParams -> repeated "-scale lo hi 0 255".
            args.insert(args.end(), {"-scale", format_double(low), format_double(high), "0", "255"});
        }
        args.insert(args.end(), {"-co", "COMPRESS=DEFLATE", "-co", "OVERVIEWS=AUTO", "-co", "BLOCKSIZE=512",
                                 "-co", "NUM_THREADS=ALL_CPUS", "-co", "BIGTIFF=IF_SAFER"});

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (std::string& arg : args) {
            argv.push_back(&arg[0]);
        }
        argv.push_back(nullptr);
        GDALTranslateOptions* options = GDALTranslateOptionsNew(argv.data(), nullptr);
        if (!options) {
            throw std::runtime_error("cannot create GDALTranslate options");
        }
        TranslateProgressCtx progress_ctx{&progress_, progress_from, progress_to};
        GDALTranslateOptionsSetProgress(options, map_translate_progress, &progress_ctx);
        int usage_error = 0;
        const std::string temporary_utf8 = path_to_utf8(temporary);
        diag("build_cog: GDALTranslate begin -> " + temporary_utf8);
        GDALDatasetH result = GDALTranslate(temporary_utf8.c_str(), dataset, options, &usage_error);
        diag(std::string("build_cog: GDALTranslate returned ") + (result ? "ok" : "null"));
        GDALTranslateOptionsFree(options);
        if (!result) {
            throw std::runtime_error("GDAL failed to create preview COG");
        }
        GDALClose(result);
        diag("build_cog: result closed");
    } catch (...) {
        GDALClose(dataset);
        throw;
    }
    GDALClose(dataset);
    diag("build_cog: source closed, renaming");
    fs::rename(temporary, target, error);
    diag("build_cog: renamed");
    if (error) {
        throw std::runtime_error("cannot finalize preview COG: " + error.message());
    }
}

void RasterTileService::wait_for_quick_preview() {
    Phase phase = phase_.load();
    if (phase == Phase::COG || phase == Phase::READY) {
        return;
    }
    std::unique_lock<std::mutex> lock(ready_mutex_);
    const bool ready = ready_cv_.wait_for(lock, std::chrono::seconds(60), [this] {
        const Phase current = phase_.load();
        return current == Phase::COG || current == Phase::READY || current == Phase::FAILED;
    });
    phase = phase_.load();
    if (phase == Phase::FAILED) {
        throw std::runtime_error("preview build failed: " + build_error_);
    }
    if (!ready) {
        throw std::runtime_error("preview build timed out");
    }
}

std::string RasterTileService::tile_png(int z, int x, int y) {
    if (z < 0 || z > max_zoom_ || x < 0 || y < 0 || x >= (1 << z) || y >= (1 << z)) {
        return transparent_png();
    }
    wait_for_quick_preview();
    const Phase phase = phase_.load();
    const bool full = phase == Phase::READY;
    const fs::path preview = full ? preview_path_ : quick_path_;
    const fs::path cache_root = dataset_dir_ / (full ? "tiles" : "tiles-quick");
    const fs::path tile_dir = cache_root / std::to_string(z) / std::to_string(x);
    const fs::path tile_path = tile_dir / (std::to_string(y) + ".png");
    std::error_code error;
    if (fs::exists(tile_path, error)) {
        std::ifstream stream(tile_path, std::ios::binary);
        std::string cached((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        if (stream.good() && !cached.empty()) {
            return cached;
        }
    }
    const double span = kWorldSize / static_cast<double>(static_cast<unsigned long long>(1) << z);
    const double minx = x * span - kWorldSize / 2;
    const double maxx = minx + span;
    const double maxy = kWorldSize / 2 - y * span;
    const double miny = maxy - span;
    if (maxx <= bounds_3857_[0] || minx >= bounds_3857_[2] || maxy <= bounds_3857_[1] ||
        miny >= bounds_3857_[3]) {
        return transparent_png();
    }
    std::string payload;
    {
        std::lock_guard<std::mutex> lock(tile_mutex_);
        try {
            payload = render_tile_png(preview, minx, miny, maxx, maxy);
        } catch (...) {
            // The quick preview may have been cleaned up right when the full
            // COG became ready: retry once against the full pyramid.
            if (phase_.load() == Phase::READY && preview != preview_path_) {
                payload = render_tile_png(preview_path_, minx, miny, maxx, maxy);
            } else {
                throw;
            }
        }
    }
    fs::create_directories(tile_dir, error);
    const fs::path temporary = tile_dir / (std::to_string(y) + ".png.tmp");
    {
        std::ofstream stream(temporary, std::ios::binary);
        stream.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    fs::rename(temporary, tile_path, error);
    return payload;
}

// Mirrors tile_server.py::tile_png's gdal.Warp call via the GDALWarp C API.
std::string RasterTileService::render_tile_png(const fs::path& preview, double minx, double miny,
                                               double maxx, double maxy) {
    const std::string preview_utf8 = path_to_utf8(preview);
    GDALDatasetH dataset = GDALOpen(preview_utf8.c_str(), GA_ReadOnly);
    if (!dataset) {
        throw std::runtime_error("cannot open preview COG: " + preview_utf8);
    }
    std::string payload;
    try {
        std::vector<std::string> args = {"-of",    "MEM",         "-t_srs", "EPSG:3857",
                                         "-te",    format_double(minx), format_double(miny),
                                         format_double(maxx), format_double(maxy),
                                         "-ts",    "256",         "256",    "-r",
                                         "bilinear", "-dstalpha"};
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (std::string& arg : args) {
            argv.push_back(&arg[0]);
        }
        argv.push_back(nullptr);
        GDALWarpAppOptions* options = GDALWarpAppOptionsNew(argv.data(), nullptr);
        if (!options) {
            throw std::runtime_error("cannot create GDALWarp options");
        }
        int usage_error = 0;
        GDALDatasetH warped = GDALWarp("", nullptr, 1, &dataset, options, &usage_error);
        GDALWarpAppOptionsFree(options);
        if (!warped) {
            throw std::runtime_error("GDAL failed to render tile");
        }
        try {
            const int bands = GDALGetRasterCount(warped);
            const int width = GDALGetRasterXSize(warped);
            const int height = GDALGetRasterYSize(warped);
            const bool palette_output = pseudocolor_ && (bands == 1 || bands == 2);
            if (!palette_output && (bands < 3 || bands > 4 || width != kTileSize || height != kTileSize)) {
                throw std::runtime_error("unsupported tile band count: " + std::to_string(bands));
            }
            if (palette_output && (width != kTileSize || height != kTileSize)) {
                throw std::runtime_error("unexpected pseudocolor tile size");
            }
            std::vector<unsigned char> interleaved(static_cast<size_t>(bands) * kTileSize * kTileSize);
            std::vector<int> band_map;
            for (int band = 1; band <= bands; ++band) {
                band_map.push_back(band);
            }
            if (GDALDatasetRasterIO(warped, GF_Read, 0, 0, width, height, interleaved.data(), width, height,
                                    GDT_Byte, bands, band_map.data(), bands, bands * width, 1) != CE_None) {
                throw std::runtime_error("failed to read warped tile");
            }
            std::vector<unsigned char> rgba(static_cast<size_t>(kTileSize) * kTileSize * 4);
            for (size_t pixel = 0; pixel < static_cast<size_t>(kTileSize) * kTileSize; ++pixel) {
                unsigned char* out = &rgba[pixel * 4];
                const unsigned char* in = &interleaved[pixel * static_cast<size_t>(bands)];
                if (palette_output) {
                    unsigned char rgb[3] = {0, 0, 0};
                    ramp_color(render_.ramp, in[0], rgb);
                    out[0] = rgb[0];
                    out[1] = rgb[1];
                    out[2] = rgb[2];
                    out[3] = bands == 2 ? in[1] : 255;
                } else if (bands == 4) {
                    out[0] = in[0];
                    out[1] = in[1];
                    out[2] = in[2];
                    out[3] = in[3];
                } else {  // bands == 3: opaque RGB, matches Python's alpha = 255 path
                    out[0] = in[0];
                    out[1] = in[1];
                    out[2] = in[2];
                    out[3] = 255;
                }
            }
            payload = png_from_rgba(rgba.data(), kTileSize, kTileSize);
        } catch (...) {
            GDALClose(warped);
            throw;
        }
        GDALClose(warped);
    } catch (...) {
        GDALClose(dataset);
        throw;
    }
    GDALClose(dataset);
    return payload;
}

std::string RasterTileService::png_from_rgba(const unsigned char* rgba, int width, int height) {
    GDALDriverH memory_driver = GDALGetDriverByName("MEM");
    GDALDriverH png_driver = GDALGetDriverByName("PNG");
    if (!memory_driver || !png_driver) {
        throw std::runtime_error("GDAL MEM/PNG driver unavailable");
    }
    GDALDatasetH memory = GDALCreate(memory_driver, "", width, height, 4, GDT_Byte, nullptr);
    if (!memory) {
        throw std::runtime_error("cannot create MEM dataset for PNG encoding");
    }
    std::string payload;
    try {
        GDALSetRasterColorInterpretation(GDALGetRasterBand(memory, 1), GCI_RedBand);
        GDALSetRasterColorInterpretation(GDALGetRasterBand(memory, 2), GCI_GreenBand);
        GDALSetRasterColorInterpretation(GDALGetRasterBand(memory, 3), GCI_BlueBand);
        GDALSetRasterColorInterpretation(GDALGetRasterBand(memory, 4), GCI_AlphaBand);
        std::vector<int> band_map = {1, 2, 3, 4};
        // Explicit pixel/line/band spacing: with all-zero spacings GDAL treats
        // the buffer as band-sequential, which scrambles RGBA channels.
        if (GDALDatasetRasterIO(memory, GF_Write, 0, 0, width, height, const_cast<unsigned char*>(rgba),
                                width, height, GDT_Byte, 4, band_map.data(), 4, width * 4, 1) != CE_None) {
            throw std::runtime_error("cannot write tile pixels");
        }
        static std::atomic<unsigned long long> counter{0};
        const std::string vsi_path = "/vsimem/tile_" + std::to_string(counter.fetch_add(1)) + ".png";
        GDALDatasetH png = GDALCreateCopy(png_driver, vsi_path.c_str(), memory, FALSE, nullptr, nullptr, nullptr);
        if (!png) {
            throw std::runtime_error("cannot encode tile PNG");
        }
        vsi_l_offset size = 0;
        const GByte* data = VSIGetMemFileBuffer(vsi_path.c_str(), &size, FALSE);
        if (!data || size == 0) {
            GDALClose(png);
            VSIUnlink(vsi_path.c_str());
            throw std::runtime_error("empty tile PNG buffer");
        }
        payload.assign(reinterpret_cast<const char*>(data), static_cast<size_t>(size));
        GDALClose(png);
        VSIUnlink(vsi_path.c_str());
    } catch (...) {
        GDALClose(memory);
        throw;
    }
    GDALClose(memory);
    return payload;
}

const std::string& RasterTileService::transparent_png() {
    static const std::string cached = [] {
        std::vector<unsigned char> rgba(static_cast<size_t>(kTileSize) * kTileSize * 4, 0);
        return png_from_rgba(rgba.data(), kTileSize, kTileSize);
    }();
    return cached;
}

std::string RasterTileService::progress_json() const {
    static const char* phase_names[] = {"starting", "quick_preview", "building_cog", "ready", "failed"};
    const Phase phase = phase_.load();
    nlohmann::json payload;
    payload["ok"] = phase != Phase::FAILED;
    payload["stage"] = phase_names[static_cast<int>(phase)];
    payload["progress"] = progress_.load();
    payload["quick_ready"] = phase == Phase::COG || phase == Phase::READY;
    payload["cog_ready"] = phase == Phase::READY;
    if (phase == Phase::FAILED) {
        std::lock_guard<std::mutex> lock(ready_mutex_);
        payload["error"] = build_error_;
    }
    return payload.dump();
}

std::string RasterTileService::metadata_json(int port) const {
    const Phase phase = phase_.load();
    nlohmann::json metadata;
    metadata["ok"] = true;
    metadata["source"] = path_to_utf8(source_);
    metadata["preview_path"] = path_to_utf8(preview_path_);
    metadata["cache_dir"] = path_to_utf8(dataset_dir_);
    metadata["port"] = port;
    metadata["base_url"] = "http://127.0.0.1:" + std::to_string(port);
    metadata["tile_url"] = "http://127.0.0.1:" + std::to_string(port) + "/tiles/{z}/{x}/{y}.png";
    metadata["bounds"] = bounds_;
    metadata["max_zoom"] = max_zoom_;
    metadata["width"] = info_.width;
    metadata["height"] = info_.height;
    metadata["preview_width"] = std::max(1, static_cast<int>(std::lround(info_.width * preview_ratio_)));
    metadata["preview_height"] = std::max(1, static_cast<int>(std::lround(info_.height * preview_ratio_)));
    metadata["band_count"] = info_.band_count;
    metadata["band_descriptions"] = info_.band_descriptions;
    metadata["render"] = {
        {"mode", render_.mode},  {"red", render_.red},        {"green", render_.green},
        {"blue", render_.blue},  {"gray", render_.gray},      {"ramp", render_.ramp},
        {"stretch", {render_.low_percentile, render_.high_percentile}},
    };
    metadata["crs"] = info_.crs_wkt;
    metadata["quick_ready"] = phase == Phase::COG || phase == Phase::READY;
    metadata["cog_ready"] = phase == Phase::READY;
    return metadata.dump();
}
