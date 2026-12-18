#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use serde::Serialize;
use serde_json::Value;
use std::collections::HashMap;
use std::fs;
use std::io::{BufRead, BufReader, Write};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::{Arc, Mutex};
use tauri::{AppHandle, Manager, RunEvent, State};

const TARGET_TRIPLE: &str = "x86_64-pc-windows-msvc";
const SIDECAR_NAME: &str = "tiff-earth-tiles";
const DEFAULT_GDAL_BIN: &str = "D:/ChatGPT/rsemb-fm-local/env/Library/bin";
const DETACHED_PROCESS: u32 = 0x0000_0008;

struct TileServerEntry {
    child: Child,
    metadata: Value,
}

#[derive(Clone, Serialize)]
#[serde(rename_all = "camelCase")]
struct Settings {
    root_dirs: Vec<String>,
    tiles_exe: Option<String>,
    gdal_bin: Option<String>,
}

impl Default for Settings {
    fn default() -> Self {
        Self { root_dirs: Vec::new(), tiles_exe: None, gdal_bin: None }
    }
}

struct AppState {
    tile_servers: Arc<Mutex<HashMap<String, TileServerEntry>>>,
    settings: Mutex<Settings>,
}

fn app_data_dir(app: &AppHandle) -> PathBuf {
    app.path()
        .app_data_dir()
        .unwrap_or_else(|_| std::env::current_dir().unwrap_or_else(|_| PathBuf::from(".")))
}

fn settings_file(app: &AppHandle) -> PathBuf {
    app_data_dir(app).join("settings.json")
}

fn load_settings(app: &AppHandle) -> Settings {
    fs::read_to_string(settings_file(app))
        .ok()
        .and_then(|raw| serde_json::from_str::<SettingsWire>(&raw).ok())
        .map(Settings::from_wire)
        .unwrap_or_default()
}

#[derive(serde::Deserialize, Default)]
#[serde(rename_all = "camelCase", default)]
struct SettingsWire {
    root_dirs: Vec<String>,
    root_dir: Option<String>,
    tiles_exe: Option<String>,
    gdal_bin: Option<String>,
}

#[derive(serde::Serialize)]
#[serde(rename_all = "camelCase")]
struct SettingsOut<'a> {
    root_dirs: &'a [String],
    tiles_exe: Option<&'a str>,
    gdal_bin: Option<&'a str>,
}

impl Settings {
    fn from_wire(wire: SettingsWire) -> Self {
        let root_dirs = if wire.root_dirs.is_empty() {
            wire.root_dir.into_iter().collect()
        } else {
            wire.root_dirs
        };
        Self { root_dirs, tiles_exe: wire.tiles_exe, gdal_bin: wire.gdal_bin }
    }
}

fn save_settings(app: &AppHandle, settings: &Settings) -> Result<(), String> {
    let path = settings_file(app);
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).map_err(|err| err.to_string())?;
    }
    let raw = serde_json::to_string_pretty(&SettingsOut {
        root_dirs: &settings.root_dirs,
        tiles_exe: settings.tiles_exe.as_deref(),
        gdal_bin: settings.gdal_bin.as_deref(),
    })
    .map_err(|err| err.to_string())?;
    let temporary = path.with_extension("json.tmp");
    fs::write(&temporary, raw).map_err(|err| err.to_string())?;
    fs::rename(&temporary, &path).map_err(|err| err.to_string())?;
    Ok(())
}

fn resolve_tiles_exe(settings: &Settings) -> Result<PathBuf, String> {
    if let Ok(path) = std::env::var("TIFF_EARTH_TILES") {
        if !path.is_empty() {
            return Ok(PathBuf::from(path));
        }
    }
    if let Some(path) = settings.tiles_exe.as_ref() {
        if !path.is_empty() {
            return Ok(PathBuf::from(path));
        }
    }
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let candidate = dir.join(format!("{SIDECAR_NAME}-{TARGET_TRIPLE}.exe"));
            if candidate.exists() {
                return Ok(candidate);
            }
            let candidate = dir.join(format!("{SIDECAR_NAME}.exe"));
            if candidate.exists() {
                return Ok(candidate);
            }
        }
    }
    let candidate = PathBuf::from("binaries").join(format!("{SIDECAR_NAME}-{TARGET_TRIPLE}.exe"));
    if candidate.exists() {
        return Ok(candidate);
    }
    Err(format!(
        "未找到瓦片服务 {SIDECAR_NAME}.exe；请先运行 cmake 构建 native（npm run native:configure && npm run native），或通过设置指定路径"
    ))
}

fn log_dir(app: &AppHandle) -> PathBuf {
    app_data_dir(app).join("logs")
}

fn prepare_sidecar_command(settings: &Settings, app: &AppHandle, exe: &Path) -> Command {
    let mut command = Command::new(exe);
    // Prefer the bundled GDAL runtime shipped next to the app (gdal-dist);
    // fall back to the configured bin dir (dev machines with a conda env).
    let bundled_gdal = std::env::current_exe()
        .ok()
        .and_then(|exe_path| exe_path.parent().map(|dir| dir.join("gdal-dist")))
        .filter(|dist| dist.join("gdal.dll").exists());
    let gdal_bin = settings
        .gdal_bin
        .clone()
        .unwrap_or_else(|| DEFAULT_GDAL_BIN.to_string());
    let mut path_parts: Vec<String> = Vec::new();
    if let Some(dist) = bundled_gdal.as_ref() {
        path_parts.push(dist.to_string_lossy().to_string());
    }
    if !gdal_bin.is_empty() {
        path_parts.push(gdal_bin);
    }
    path_parts.push(std::env::var("PATH").unwrap_or_default());
    command.env("PATH", path_parts.join(";"));
    if let Some(dist) = bundled_gdal.as_ref() {
        let proj_data = dist.join("share").join("proj");
        let gdal_data = dist.join("share").join("gdal");
        if proj_data.exists() {
            command.env("PROJ_DATA", &proj_data);
            command.env("PROJ_LIB", &proj_data);
        }
        if gdal_data.exists() {
            command.env("GDAL_DATA", &gdal_data);
        }
    }
    // The sidecar is a console executable: DETACHED_PROCESS keeps Windows
    // from opening a console window (or spawning a conhost) for it.
    command.creation_flags(DETACHED_PROCESS);
    let _ = app;
    command
}

#[tauri::command]
async fn start_raster_tiles(path: String, render: Option<String>, app: AppHandle) -> Result<Value, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let state = app.state::<AppState>();
        let source = PathBuf::from(&path);
        if !source.exists() {
            return Err(format!("文件不存在：{path}"));
        }
        let canonical = source
            .canonicalize()
            .unwrap_or(source.clone())
            .to_string_lossy()
            .to_string();
        let render_text = render.unwrap_or_default();
        let key = format!("{canonical}|{render_text}");
        {
            let servers = state.tile_servers.lock().map_err(|err| err.to_string())?;
            if let Some(existing) = servers.get(&key) {
                return Ok(existing.metadata.clone());
            }
        }
        let settings = load_settings(&app);
        let exe = resolve_tiles_exe(&settings)?;
        let mut command = prepare_sidecar_command(&settings, &app, &exe);
        command
            .arg("--source")
            .arg(&source)
            .arg("--cache-dir")
            .arg(app_data_dir(&app).join("cache").join("raster-tiles"))
            .arg("--port")
            .arg("0")
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        if !render_text.is_empty() {
            command.arg("--render").arg(&render_text);
        }
        let mut child = command
            .spawn()
            .map_err(|err| format!("瓦片服务启动失败：{err}"))?;
        let stdout = child
            .stdout
            .take()
            .ok_or_else(|| "tile server stdout unavailable".to_string())?;
        if let Some(stderr) = child.stderr.take() {
            let log_path = log_dir(&app).join("tiles-stderr.log");
            std::thread::spawn(move || {
                if let Some(parent) = log_path.parent() {
                    let _ = fs::create_dir_all(parent);
                }
                let mut sink = fs::OpenOptions::new()
                    .create(true)
                    .append(true)
                    .open(&log_path)
                    .ok();
                let reader = BufReader::new(stderr);
                for line in reader.lines().map_while(Result::ok) {
                    if let Some(file) = sink.as_mut() {
                        let _ = writeln!(file, "{line}");
                    }
                }
            });
        }
        let mut line = String::new();
        BufReader::new(stdout)
            .read_line(&mut line)
            .map_err(|err| err.to_string())?;
        if line.trim().is_empty() {
            let _ = child.kill();
            let _ = child.wait();
            return Err("瓦片服务未能启动（无输出）".to_string());
        }
        let metadata: Value = serde_json::from_str(line.trim())
            .map_err(|err| format!("瓦片服务返回了无效数据：{err}"))?;
        if metadata.get("ok").and_then(Value::as_bool) != Some(true) {
            let _ = child.kill();
            let _ = child.wait();
            return Err(metadata
                .get("error")
                .and_then(Value::as_str)
                .unwrap_or("tile server failed")
                .to_string());
        }
        let mut servers = state.tile_servers.lock().map_err(|err| err.to_string())?;
        if servers.len() >= 4 {
            if let Some(evict_key) = servers.keys().next().cloned() {
                if let Some(mut entry) = servers.remove(&evict_key) {
                    let _ = entry.child.kill();
                    let _ = entry.child.wait();
                }
            }
        }
        servers.insert(key, TileServerEntry { child, metadata: metadata.clone() });
        Ok(metadata)
    })
    .await
    .map_err(|err| err.to_string())?
}

#[tauri::command]
async fn stop_raster_tiles(app: AppHandle) -> Result<(), String> {
    tauri::async_runtime::spawn_blocking(move || {
        let state = app.state::<AppState>();
        let mut servers = state.tile_servers.lock().map_err(|err| err.to_string())?;
        for (_, mut entry) in servers.drain() {
            let _ = entry.child.kill();
            let _ = entry.child.wait();
        }
        Ok(())
    })
    .await
    .map_err(|err| err.to_string())?
}

#[tauri::command]
async fn pick_tif(app: AppHandle) -> Result<Option<String>, String> {
    Ok(tauri::async_runtime::spawn_blocking(move || {
        use tauri_plugin_dialog::DialogExt;
        app.dialog()
            .file()
            .add_filter("GeoTIFF", &["tif", "tiff"])
            .add_filter("矢量数据", &["geojson", "json", "kml", "shp", "csv", "gpkg", "gml"])
            .blocking_pick_file()
            .map(|path| path.to_string())
    })
    .await
    .map_err(|err| err.to_string())?)
}

const MAX_VECTOR_BYTES: u64 = 512 * 1024 * 1024;

#[tauri::command]
async fn read_text_file(path: String, app: AppHandle) -> Result<String, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let state = app.state::<AppState>();
        let settings = state
            .settings
            .lock()
            .map_err(|err| err.to_string())?
            .clone();
        let candidate = PathBuf::from(&path);
        let resolved = if settings.root_dirs.is_empty() {
            candidate.canonicalize().map_err(|err| err.to_string())?
        } else {
            under_any_root(&settings.root_dirs, &candidate)
                .ok_or_else(|| "路径超出根目录范围".to_string())?
        };
        let size = fs::metadata(&resolved).map_err(|err| err.to_string())?.len();
        if size > MAX_VECTOR_BYTES {
            return Err(format!("文件过大（{} MB），上限 512 MB", size / 1024 / 1024));
        }
        fs::read_to_string(&resolved).map_err(|err| format!("读取失败：{err}"))
    })
    .await
    .map_err(|err| err.to_string())?
}

#[tauri::command]
async fn pick_root_folder(app: AppHandle) -> Result<Option<String>, String> {
    Ok(tauri::async_runtime::spawn_blocking(move || {
        use tauri_plugin_dialog::DialogExt;
        app.dialog().file().blocking_pick_folder().map(|path| path.to_string())
    })
    .await
    .map_err(|err| err.to_string())?)
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct DirEntry {
    name: String,
    path: String,
    is_dir: bool,
    is_tif: bool,
    is_vector: bool,
}

fn is_tif_name(name: &str) -> bool {
    let lower = name.to_lowercase();
    lower.ends_with(".tif") || lower.ends_with(".tiff")
}

fn is_vector_name(name: &str) -> bool {
    let lower = name.to_lowercase();
    [
        ".geojson", ".json", ".kml", ".shp", ".csv", ".gpkg", ".gml", ".tab", ".mvt",
    ]
    .iter()
    .any(|ext| lower.ends_with(ext))
}

fn under_root(root: &Path, candidate: &Path) -> Option<PathBuf> {
    let canonical_root = root.canonicalize().ok()?;
    let canonical = candidate.canonicalize().ok()?;
    if canonical == canonical_root || canonical.starts_with(&canonical_root) {
        Some(canonical)
    } else {
        None
    }
}

fn under_any_root(roots: &[String], candidate: &Path) -> Option<PathBuf> {
    for root in roots {
        if let Some(path) = under_root(Path::new(root), candidate) {
            return Some(path);
        }
    }
    None
}

#[tauri::command]
async fn list_dir(path: Option<String>, app: AppHandle) -> Result<Vec<DirEntry>, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let state = app.state::<AppState>();
        let settings = state
            .settings
            .lock()
            .map_err(|err| err.to_string())?
            .clone();
        if settings.root_dirs.is_empty() {
            return Err("尚未设置根目录，请先添加".to_string());
        }
        let target: PathBuf = match path {
            Some(text) if !text.is_empty() => under_any_root(&settings.root_dirs, &PathBuf::from(&text))
                .ok_or_else(|| "路径超出根目录范围".to_string())?,
            _ => PathBuf::from(&settings.root_dirs[0])
                .canonicalize()
                .map_err(|err| err.to_string())?,
        };
        let entries = fs::read_dir(&target).map_err(|err| err.to_string())?;
        let mut dirs: Vec<DirEntry> = Vec::new();
        let mut files: Vec<DirEntry> = Vec::new();
        for entry in entries.flatten() {
            let name = entry.file_name().to_string_lossy().to_string();
            let Ok(file_type) = entry.file_type() else { continue };
            let is_dir = file_type.is_dir();
            let is_tif = !is_dir && is_tif_name(&name);
            let is_vector = !is_dir && is_vector_name(&name);
            if !is_dir && !is_tif && !is_vector {
                continue;
            }
            let item = DirEntry {
                name: name.clone(),
                path: entry.path().to_string_lossy().to_string(),
                is_dir,
                is_tif,
                is_vector,
            };
            if is_dir {
                dirs.push(item);
            } else {
                files.push(item);
            }
        }
        let by_name = |a: &DirEntry, b: &DirEntry| a.name.to_lowercase().cmp(&b.name.to_lowercase());
        dirs.sort_by(by_name);
        files.sort_by(by_name);
        dirs.extend(files);
        Ok(dirs)
    })
    .await
    .map_err(|err| err.to_string())?
}

#[tauri::command]
async fn load_vector(path: String, app: AppHandle) -> Result<Value, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let state = app.state::<AppState>();
        let settings = state.settings.lock().map_err(|err| err.to_string())?.clone();
        let candidate = PathBuf::from(&path);
        let resolved = if settings.root_dirs.is_empty() {
            candidate.canonicalize().map_err(|err| err.to_string())?
        } else {
            under_any_root(&settings.root_dirs, &candidate)
                .ok_or_else(|| "路径超出根目录范围".to_string())?
        };
        let metadata = fs::metadata(&resolved).map_err(|err| err.to_string())?;
        use std::hash::{Hash, Hasher};
        let mut hasher = std::collections::hash_map::DefaultHasher::new();
        resolved.to_string_lossy().to_lowercase().hash(&mut hasher);
        metadata.len().hash(&mut hasher);
        if let Ok(modified) = metadata.modified() {
            if let Ok(age) = modified.duration_since(std::time::UNIX_EPOCH) {
                age.as_secs().hash(&mut hasher);
            }
        }
        let key = format!("{:016x}", hasher.finish());
        let cache_dir = app_data_dir(&app).join("cache").join("vector");
        fs::create_dir_all(&cache_dir).map_err(|err| err.to_string())?;
        let target = cache_dir.join(format!("{key}.geojson"));
        if !target.exists() {
            let exe = resolve_tiles_exe(&settings)?;
            let mut command = prepare_sidecar_command(&settings, &app, &exe);
            command
                .arg("--export-vector")
                .arg(&resolved)
                .arg("--out")
                .arg(&target)
                .stdout(Stdio::piped())
                .stderr(Stdio::piped());
            let output = command
                .output()
                .map_err(|err| format!("矢量转换启动失败：{err}"))?;
            let stdout = String::from_utf8_lossy(&output.stdout);
            let first_line = stdout.lines().next().unwrap_or("").trim();
            if first_line.is_empty() {
                let stderr = String::from_utf8_lossy(&output.stderr);
                let tail = stderr.lines().last().unwrap_or("").trim();
                return Err(format!(
                    "矢量转换失败{}",
                    if tail.is_empty() { String::new() } else { format!("：{tail}") }
                ));
            }
            let payload: Value = serde_json::from_str(first_line)
                .map_err(|err| format!("矢量转换返回无效数据：{err}"))?;
            if payload.get("ok").and_then(Value::as_bool) != Some(true) {
                let _ = fs::remove_file(&target);
                return Err(payload
                    .get("error")
                    .and_then(Value::as_str)
                    .unwrap_or("矢量转换失败")
                    .to_string());
            }
        }
        let text = fs::read_to_string(&target).map_err(|err| err.to_string())?;
        serde_json::from_str(&text).map_err(|err| format!("转换结果解析失败：{err}"))
    })
    .await
    .map_err(|err| err.to_string())?
}

#[tauri::command]
async fn get_settings(state: State<'_, AppState>) -> Result<Value, String> {
    let settings = state.settings.lock().map_err(|err| err.to_string())?.clone();
    serde_json::to_value(SettingsOut {
        root_dirs: &settings.root_dirs,
        tiles_exe: settings.tiles_exe.as_deref(),
        gdal_bin: settings.gdal_bin.as_deref(),
    })
    .map_err(|err| err.to_string())
}

#[tauri::command]
async fn set_settings(
    root_dirs: Option<Vec<String>>,
    tiles_exe: Option<String>,
    gdal_bin: Option<String>,
    app: AppHandle,
    state: State<'_, AppState>,
) -> Result<Value, String> {
    let mut current = state.settings.lock().map_err(|err| err.to_string())?;
    if let Some(root_dirs) = root_dirs {
        let mut seen = std::collections::HashSet::new();
        current.root_dirs = root_dirs
            .into_iter()
            .map(|dir| dir.trim().to_string())
            .filter(|dir| !dir.is_empty())
            .filter(|dir| seen.insert(dir.to_lowercase()))
            .collect();
    }
    if tiles_exe.is_some() {
        current.tiles_exe = tiles_exe;
    }
    if gdal_bin.is_some() {
        current.gdal_bin = gdal_bin;
    }
    save_settings(&app, &current)?;
    serde_json::to_value(SettingsOut {
        root_dirs: &current.root_dirs,
        tiles_exe: current.tiles_exe.as_deref(),
        gdal_bin: current.gdal_bin.as_deref(),
    })
    .map_err(|err| err.to_string())
}

fn main() {
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .invoke_handler(tauri::generate_handler![
            start_raster_tiles,
            stop_raster_tiles,
            pick_tif,
            pick_root_folder,
            list_dir,
            read_text_file,
            load_vector,
            get_settings,
            set_settings
        ])
        .setup(|app| {
            let handle = app.handle().clone();
            let settings = load_settings(&handle);
            let data_dir = app_data_dir(&handle);
            let _ = fs::create_dir_all(data_dir.join("cache"));
            let _ = fs::create_dir_all(log_dir(&handle));
            app.manage(AppState {
                tile_servers: Arc::new(Mutex::new(HashMap::new())),
                settings: Mutex::new(settings),
            });
            Ok(())
        })
        .build(tauri::generate_context!())
        .expect("error while building tauri application")
        .run(|app, event| {
            if let RunEvent::Exit = event {
                if let Some(state) = app.try_state::<AppState>() {
                    if let Ok(mut servers) = state.tile_servers.lock() {
                        for (_, mut entry) in servers.drain() {
                            let _ = entry.child.kill();
                            let _ = entry.child.wait();
                        }
                    }
                }
            }
        });
}
