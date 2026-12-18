// RasterTileService: GDAL COG preview pyramid + on-demand XYZ tile service.
// Behavior mirrors desktop/tile_server.py field-for-field so the Tauri shell
// and Cesium client can consume either implementation unchanged.
//
// The preview pipeline runs on a background thread so the HTTP server answers
// immediately: a small "quick" COG (blurry when zoomed) is served while the
// full-resolution COG pyramid is still being generated.
#pragma once

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

struct SourceInfo {
    int width = 0;
    int height = 0;
    int band_count = 0;
    std::string crs_wkt;
    bool has_geotransform = false;
    double gt[6] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    double gsd_m = 0.0;  // 0 means unknown (Python None)
    std::vector<std::string> band_descriptions;
    std::vector<double> band_wavelengths;  // micrometers, NaN = unknown
};

// Display configuration for a raster layer, passed from the Tauri shell as
// JSON (--render). mode: "auto" (current heuristic), "rgb" (true/false color
// by band numbers), "gray" (single band duplicated) or "pseudocolor" (single
// band mapped through a color ramp at tile render time).
struct RenderConfig {
    std::string mode = "auto";
    int red = 0;    // 1-based band numbers, 0 = auto
    int green = 0;
    int blue = 0;
    int gray = 0;
    std::string ramp = "terrain";
    double low_percentile = 2.0;
    double high_percentile = 98.0;
};

class RasterTileService {
public:
    RasterTileService(const fs::path& source, const fs::path& cache_dir,
                      const std::string& render_json = std::string());
    ~RasterTileService();
    RasterTileService(const RasterTileService&) = delete;
    RasterTileService& operator=(const RasterTileService&) = delete;

    std::string metadata_json(int port) const;
    std::string progress_json() const;
    std::string tile_png(int z, int x, int y);
    static const std::string& transparent_png();
    int max_zoom() const { return max_zoom_; }

private:
    enum class Phase { STARTING, QUICK, COG, READY, FAILED };

    SourceInfo read_source() const;
    std::vector<int> pick_bands(const SourceInfo& info) const;
    void parse_render(const std::string& render_json);
    std::vector<std::pair<double, double>> sample_geometry(int count) const;
    void compute_bounds();
    void build_pipeline();
    void build_cog(const fs::path& target, double out_ratio, int sample_dim, double progress_from,
                   double progress_to);
    void set_phase(Phase phase);
    void wait_for_quick_preview();
    std::string render_tile_png(const fs::path& preview, double minx, double miny, double maxx,
                                double maxy);
    static std::string png_from_rgba(const unsigned char* rgba, int width, int height);

    fs::path source_;
    fs::path cache_dir_;
    fs::path dataset_dir_;
    fs::path preview_path_;
    fs::path quick_path_;
    std::string key_;
    SourceInfo info_;
    RenderConfig render_;
    std::string render_key_;
    bool pseudocolor_ = false;
    std::vector<double> bounds_;       // WGS84 [minx, miny, maxx, maxy]
    std::vector<double> bounds_3857_;  // EPSG:3857 [minx, miny, maxx, maxy]
    double preview_ratio_ = 1.0;
    double quick_ratio_ = 1.0;
    int max_zoom_ = 0;
    int preview_bands_ = 3;
    std::mutex tile_mutex_;
    std::thread build_thread_;
    std::atomic<Phase> phase_{Phase::STARTING};
    std::atomic<double> progress_{0.0};
    mutable std::mutex ready_mutex_;
    std::condition_variable ready_cv_;
    std::string build_error_;
};
