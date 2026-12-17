# TiffEarth

大 GeoTIFF → COG 金字塔 → XYZ 瓦片 → Cesium 数字地球，一体化桌面应用。

Rust + Tauri 2 壳，内置 C++（GDAL）瓦片服务，Cesium 渲染。**无需 Python / conda 运行环境**，安装包自带全部 GDAL/PROJ 运行时。

## 功能

- 打开 / 双击任意 GeoTIFF（含大文件），立即显示模糊预览，后台生成 COG 金字塔，完成后自动切换清晰影像
- 实时进度条（快速预览 → 全量构建 → 就绪）
- 多图层叠加、显隐、移除、排序、定位
- 矢量数据：SHP / GeoPackage / CSV / GeoJSON / KML / GML 等，与栅格相同的双击加载逻辑（内置 GDAL 自动转为 WGS84 GeoJSON）
- 本地文件树浏览，一键添加图层
- 底图（ArcGIS World Imagery）+ 本地栅格叠加
- COG / 瓦片缓存复用，二次打开秒开

## 安装使用

从 [Releases](../../releases) 下载 `TiffEarth_x.y.z_x64-setup.exe` 安装即可。

要求：Windows 10/11 x64，支持 WebGL 的显卡（WebView2 运行时缺失时安装器会自动下载）。

## 从源码构建

前置：

- Rust（rustup）与 MSVC 工具链（VS Build Tools 2022，含 C++ 桌面开发）
- Node.js 18+
- GDAL 3.x 开发库（用于编译原生瓦片服务，例如 conda / OSGeo4W 安装的 GDAL，需含 `bin`、`include`、`lib`）

步骤：

```bat
npm install

:: 1) 编译原生瓦片服务（CMake + MSVC）
set GDAL_DIR=<你的 GDAL 安装目录，例如 C:\gdal>
npm run native:configure
npm run native
copy native\build\Release\tiff-earth-tiles.exe binaries\tiff-earth-tiles-x86_64-pc-windows-msvc.exe

:: 2) 收集独立 GDAL 运行时（递归 DLL 闭包 + proj.db + GDAL data）
powershell -ExecutionPolicy Bypass -File scripts\collect-gdal-dist.ps1 -CondaLib <GDAL 安装目录>

:: 3) 打包（NSIS / MSI，含全部运行时）
npm run build
```

产物在 `target\release\bundle\`。

> 说明：`binaries/` 中的 sidecar 已随仓库提交，若不需要改 C++ 代码可跳过第 1 步。`gdal-dist/` 为构建期收集产物，已 gitignore。

## 架构

```
tiff-earth/
├─ src/main.rs          Tauri 命令：启动/停止瓦片服务、文件选择、目录浏览、设置
├─ native/              C++ 瓦片服务（GDAL C API + httplib）
│  └─ src/raster_service.cpp   异步 COG 流水线 + 瓦片渲染
├─ ui/                  前端（文件树 + Cesium 地球 + 图层面板）
│  └─ vendor/cesium/    Cesium 运行时（离线内置）
└─ scripts/collect-gdal-dist.ps1  独立 GDAL 运行时收集脚本
```

瓦片服务 HTTP 接口（与原始 Python 版 `tile_server.py` 逐字段一致，便于迁回）：

| 端点 | 说明 |
|---|---|
| `GET /health` | 存活检查 |
| `GET /metadata` | 图层元数据（bounds、max_zoom、cog_ready…） |
| `GET /progress` | 金字塔构建进度（stage/progress/quick_ready/cog_ready） |
| `GET /tiles/{z}/{x}/{y}.png` | XYZ 瓦片（构建中自动降级到快速预览） |

## License

未定（发布前请补充 LICENSE）。
