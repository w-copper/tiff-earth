const $ = (selector, root = document) => root.querySelector(selector);
const invoke = window.__TAURI__?.core?.invoke || (async () => { throw new Error('Tauri API unavailable'); });

const state = {
  settings: null,
  earthReady: false,
  pendingEarthMessages: [],
  layers: [],
  expanded: new Set(),
  loadingDirs: new Set(),
};

function toast(message, duration = 2600) {
  const element = $('#toast');
  element.textContent = message;
  element.classList.add('show');
  clearTimeout(toast.timer);
  toast.timer = setTimeout(() => element.classList.remove('show'), duration);
}

function postEarth(message) {
  if (!state.earthReady) {
    state.pendingEarthMessages.push(message);
    return;
  }
  $('#earth-frame')?.contentWindow?.postMessage(message, '*');
}

function flushEarthMessages() {
  for (const message of state.pendingEarthMessages.splice(0)) {
    postEarth(message);
  }
}

window.addEventListener('message', event => {
  const data = event.data;
  if (data?.type === 'geopilot:earth:ready') {
    state.earthReady = true;
    flushEarthMessages();
  } else if (data?.type === 'geopilot:earth:error') {
    toast(`矢量加载失败：${data.reason || ''}`, 4000);
  } else if (data?.type === 'geopilot:earth:failed') {
    toast('数字地球初始化失败：' + (data.reason || ''));
  }
});

function basename(path) {
  return String(path).replace(/\\/g, '/').split('/').filter(Boolean).pop() || String(path);
}

// ---------- file tree ----------

function updateRootLabel() {
  const roots = state.settings?.rootDirs || [];
  const label = $('#root-label');
  label.textContent = roots.length ? `${roots.length} 个根目录` : '';
  label.title = roots.join('\n');
}

async function setRoots(next) {
  state.settings = await invoke('set_settings', { rootDirs: next, tilesExe: null, gdalBin: null });
  state.expanded.clear();
  await loadRoot();
}

async function addRoot() {
  try {
    const folder = await invoke('pick_root_folder');
    if (!folder) return;
    const roots = state.settings?.rootDirs || [];
    if (roots.some(root => root.toLowerCase() === folder.toLowerCase())) {
      toast('该目录已在列表中');
      return;
    }
    await setRoots([...roots, folder]);
    toast('已添加根目录');
  } catch (error) {
    toast(error?.message || String(error));
  }
}

async function loadRoot() {
  const tree = $('#tree');
  const roots = state.settings?.rootDirs || [];
  updateRootLabel();
  if (!roots.length) {
    tree.innerHTML = `<div class="tree-empty">尚未添加根目录<br>点击右上角「添加根目录」<button id="btn-pick-root-2" class="primary">添加根目录</button></div>`;
    $('#btn-pick-root-2')?.addEventListener('click', addRoot);
    return;
  }
  tree.innerHTML = '';
  for (const root of roots) {
    tree.appendChild(renderRootRow(root));
  }
}

function renderRootRow(rootPath) {
  const row = renderDirRow({ name: basename(rootPath), path: rootPath });
  row.classList.add('root');
  const remove = document.createElement('button');
  remove.className = 'root-remove';
  remove.textContent = '✕';
  remove.title = '移除该根目录';
  remove.addEventListener('click', async event => {
    event.stopPropagation();
    const roots = state.settings?.rootDirs || [];
    await setRoots(roots.filter(root => root !== rootPath));
    toast('已移除根目录');
  });
  row.appendChild(remove);
  return row;
}

function renderDirRow(entry) {
  const row = document.createElement('div');
  row.className = 'tree-row dir';
  row.innerHTML = `<span class="caret">▶</span><span class="icon">📁</span><span class="name"></span>`;
  row.querySelector('.name').textContent = entry.name;
  row.title = entry.path;
  row.addEventListener('click', () => toggleDir(entry, row));
  return row;
}

function renderTifRow(entry) {
  const row = document.createElement('div');
  row.className = 'tree-row ' + (entry.isVector ? 'vec' : 'tif');
  row.innerHTML = `<span class="icon">${entry.isVector ? '◆' : '▦'}</span><span class="name"></span>`;
  row.querySelector('.name').textContent = entry.name;
  row.title = entry.path;
  row.addEventListener('dblclick', () => openFile(entry.path, entry.name));
  row.addEventListener('click', () => {
    document.querySelectorAll('.tree-row.tif, .tree-row.vec').forEach(item => item.style.background = '');
    row.style.background = 'var(--panel-2)';
  });
  return row;
}

async function toggleDir(entry, row) {
  const path = entry.path;
  if (state.expanded.has(path)) {
    state.expanded.delete(path);
    row.classList.remove('expanded');
    row.parentElement?.querySelector(`.tree-children[data-for="${cssEscape(path)}"]`)?.remove();
    return;
  }
  if (state.loadingDirs.has(path)) return;
  state.loadingDirs.add(path);
  state.expanded.add(path);
  row.classList.add('expanded');
  const children = document.createElement('div');
  children.className = 'tree-children';
  children.dataset.for = path;
  children.textContent = '…';
  row.after(children);
  try {
    const entries = await invoke('list_dir', { path });
    children.textContent = '';
    for (const item of entries) {
      children.appendChild(item.isDir ? renderDirRow(item) : renderTifRow(item));
    }
    if (!entries.length) children.textContent = '— 空 —';
  } catch (error) {
    children.textContent = error?.message || String(error);
    state.expanded.delete(path);
    row.classList.remove('expanded');
  } finally {
    state.loadingDirs.delete(path);
  }
}

function cssEscape(value) {
  return (window.CSS && CSS.escape) ? CSS.escape(value) : String(value).replace(/[^a-zA-Z0-9_-]/g, '\\$&');
}

// ---------- layers ----------

const DIRECT_VECTOR = /\.(geojson|json|kml)$/i;
const CONVERT_VECTOR = /\.(shp|csv|gpkg|gml|tab|mvt)$/i;

function isVectorPath(path) {
  return DIRECT_VECTOR.test(path) || CONVERT_VECTOR.test(path);
}

function openFile(path, title) {
  return isVectorPath(path) ? addVectorToEarth(path, title) : addToEarth(path, title);
}

async function addVectorToEarth(path, title) {
  const name = title || basename(path);
  toast(`正在打开：${name}`);
  try {
    const isKml = /\.kml$/i.test(path);
    let payload;
    if (DIRECT_VECTOR.test(path)) {
      const raw = await invoke('read_text_file', { path });
      payload = isKml ? raw : JSON.parse(raw);
    } else {
      // shp/csv/gpkg/... are converted to WGS84 GeoJSON by the GDAL sidecar.
      payload = await invoke('load_vector', { path });
    }
    const id = `layer_${Date.now()}_${Math.random().toString(16).slice(2)}`;
    const layer = {
      id,
      path,
      title: name,
      visible: true,
      kind: 'vector',
      cogReady: true,
    };
    state.layers.push(layer);
    postEarth({
      type: 'geopilot:earth:vector',
      id,
      kind: isKml ? 'kml' : 'geojson',
      text: isKml ? payload : null,
      data: isKml ? null : payload,
      title: name,
    });
    renderLayers();
    toast(`已上图：${name}`);
  } catch (error) {
    toast(`矢量加载失败：${error?.message || String(error)}`, 4000);
  }
}

async function addToEarth(path, title) {
  const name = title || basename(path);
  toast(`正在打开：${name}`);
  try {
    const meta = await invoke('start_raster_tiles', { path });
    if (!meta.ok) throw new Error(meta.error || '瓦片服务启动失败');
    const id = `layer_${Date.now()}_${Math.random().toString(16).slice(2)}`;
    const layer = {
      id,
      path,
      title: name,
      visible: true,
      kind: 'raster',
      bounds: meta.bounds,
      maxZoom: meta.max_zoom,
      tileUrl: meta.tile_url,
      baseUrl: meta.base_url,
      cogReady: meta.cog_ready === true,
      version: 0,
      bandCount: Number(meta.band_count) || 0,
      bandDescriptions: Array.isArray(meta.band_descriptions) ? meta.band_descriptions : [],
      render: meta.render || null,
    };
    state.layers.push(layer);
    postEarth({
      type: 'geopilot:earth:raster',
      kind: 'raster',
      id,
      tileUrl: meta.tile_url,
      bounds: meta.bounds,
      maxZoom: meta.max_zoom,
      title: name,
    });
    renderLayers();
    toast(`已上图：${name}${layer.cogReady ? '' : '（后台生成金字塔中）'}`);
    if (!layer.cogReady) startCogPolling(layer);
  } catch (error) {
    toast(error?.message || String(error));
  }
}

// Polls the sidecar's /progress endpoint while the full COG pyramid is being
// generated; the quick (blurry) preview is already visible at this point.
function startCogPolling(layer) {
  stopCogPolling(layer);
  layer.pollRetries = 0;
  const tick = async () => {
    layer.pollTimer = null;
    if (!state.layers.includes(layer)) return;
    try {
      const response = await fetch(`${layer.baseUrl}/progress`, { cache: 'no-store' });
      const data = await response.json();
      if (!state.layers.includes(layer)) return;
      if (data.cog_ready) {
        layer.cogReady = true;
        layer.version += 1;
        updateCogStatus(layer, null, 1, 'done');
        // Refresh the imagery against a cache-busted tile URL so Cesium
        // re-fetches sharp tiles produced from the finished pyramid.
        postEarth({
          type: 'geopilot:earth:raster',
          kind: 'raster',
          id: layer.id,
          tileUrl: `${layer.tileUrl}?v=${layer.version}`,
          bounds: layer.bounds,
          maxZoom: layer.maxZoom,
          replace: true,
          fly: false,
        });
        postEarth({ type: 'geopilot:earth:order', ids: state.layers.map(item => item.id) });
        toast(`${layer.title}：金字塔已生成，影像已切换为清晰版`);
        return;
      }
      if (data.stage === 'failed') {
        updateCogStatus(layer, '失败', null, 'error');
        toast(`${layer.title}：金字塔生成失败${data.error ? '（' + data.error + '）' : ''}`, 4000);
        return;
      }
      const progress = typeof data.progress === 'number' ? Math.min(1, Math.max(0, data.progress)) : 0;
      updateCogStatus(layer, `${Math.round(progress * 100)}%`, progress, '');
      layer.pollTimer = setTimeout(tick, 600);
    } catch (_) {
      layer.pollRetries += 1;
      if (layer.pollRetries > 15) {
        updateCogStatus(layer, '…', null, '');
        return;
      }
      layer.pollTimer = setTimeout(tick, 1200);
    }
  };
  layer.pollTimer = setTimeout(tick, 500);
}

function stopCogPolling(layer) {
  if (layer.pollTimer) {
    clearTimeout(layer.pollTimer);
    layer.pollTimer = null;
  }
}

function updateCogStatus(layer, text, progress, cssClass) {
  const row = document.querySelector(`#layer-list .layer-row[data-id="${cssEscape(layer.id)}"]`);
  const status = row?.querySelector('.cog-status');
  if (!status) return;
  if (progress !== null && progress !== undefined) {
    status.querySelector('.cog-fill').style.width = `${Math.round(progress * 100)}%`;
  }
  if (text !== null && text !== undefined) {
    status.querySelector('.cog-text').textContent = text;
  }
  status.className = `cog-status${cssClass ? ' ' + cssClass : ''}`;
}

function moveLayer(layer, delta) {
  const from = state.layers.indexOf(layer);
  const to = from + delta;
  if (from < 0 || to < 0 || to >= state.layers.length) return;
  state.layers.splice(from, 1);
  state.layers.splice(to, 0, layer);
  renderLayers();
  postEarth({ type: 'geopilot:earth:order', ids: state.layers.map(item => item.id) });
}

function renderLayers() {
  const panel = $('#layers-panel');
  const list = $('#layer-list');
  panel.hidden = state.layers.length === 0;
  list.innerHTML = '';
  for (const layer of [...state.layers].reverse()) {
    const row = document.createElement('div');
    row.className = 'layer-row' + (layer.visible ? '' : ' off');
    row.dataset.id = layer.id;
    const eye = document.createElement('button');
    eye.className = 'eye';
    eye.textContent = layer.visible ? '◉' : '○';
    eye.title = layer.visible ? '隐藏' : '显示';
    eye.addEventListener('click', () => {
      layer.visible = !layer.visible;
      postEarth({ type: 'geopilot:earth:visibility', id: layer.id, visible: layer.visible });
      renderLayers();
    });
    const main = document.createElement('div');
    main.className = 'layer-main';
    const title = document.createElement('span');
    title.className = 'title';
    title.textContent = layer.title;
    title.title = `${layer.path}\n点击定位`;
    title.addEventListener('click', () => {
      postEarth({ type: 'geopilot:earth:fly', id: layer.id, bounds: layer.bounds });
    });
    main.appendChild(title);
    if (!layer.cogReady) {
      const status = document.createElement('div');
      status.className = 'cog-status';
      status.innerHTML = '<div class="cog-bar"><div class="cog-fill" style="width:0%"></div></div><span class="cog-text">…</span>';
      main.appendChild(status);
    }
    const index = state.layers.indexOf(layer);
    const gear = document.createElement('button');
    gear.className = 'gear';
    gear.textContent = '⚙';
    gear.title = '显示设置（波段 / 伪彩色）';
    gear.addEventListener('click', () => openRenderDialog(layer));
    const moveUp = document.createElement('button');
    moveUp.className = 'move';
    moveUp.textContent = '▲';
    moveUp.title = '上移一层';
    moveUp.disabled = index === state.layers.length - 1;
    moveUp.addEventListener('click', () => moveLayer(layer, 1));
    const moveDown = document.createElement('button');
    moveDown.className = 'move';
    moveDown.textContent = '▼';
    moveDown.title = '下移一层';
    moveDown.disabled = index === 0;
    moveDown.addEventListener('click', () => moveLayer(layer, -1));
    const remove = document.createElement('button');
    remove.className = 'remove';
    remove.textContent = '✕';
    remove.title = '移除';
    remove.addEventListener('click', () => {
      stopCogPolling(layer);
      postEarth({ type: 'geopilot:earth:remove', id: layer.id });
      state.layers = state.layers.filter(item => item !== layer);
      renderLayers();
    });
    row.append(eye, main, moveUp, moveDown, gear, remove);
    list.appendChild(row);
  }
}

// ---------- render (band / pseudocolor) settings ----------

let renderDialogLayer = null;

function buildBandOptions(select, count, descriptions, selected) {
  select.innerHTML = '';
  for (let band = 1; band <= Math.max(1, count); band += 1) {
    const option = document.createElement('option');
    const description = descriptions && descriptions[band - 1] ? descriptions[band - 1] : '';
    option.value = String(band);
    option.textContent = description ? `波段 ${band}（${description}）` : `波段 ${band}`;
    if (band === selected) option.selected = true;
    select.appendChild(option);
  }
}

function syncRenderRows(mode) {
  const rgb = mode === 'rgb';
  const pseudo = mode === 'pseudocolor';
  $('#render-rgb-row').hidden = !rgb;
  $('#render-green-row').hidden = !rgb;
  $('#render-blue-row').hidden = !rgb;
  $('#render-gray-row').hidden = !(pseudo || mode === 'gray');
  $('#render-ramp-row').hidden = !pseudo;
}

function openRenderDialog(layer) {
  if (!layer || layer.kind !== 'raster') return;
  renderDialogLayer = layer;
  $('#render-title').textContent = layer.title || '';
  const render = layer.render || {};
  const mode = render.mode || 'auto';
  const count = layer.bandCount || 3;
  const descriptions = layer.bandDescriptions || [];
  buildBandOptions($('#render-red'), count, descriptions, render.red || 1);
  buildBandOptions($('#render-green'), count, descriptions, render.green || (count > 1 ? 2 : 1));
  buildBandOptions($('#render-blue'), count, descriptions, render.blue || (count > 2 ? 3 : 1));
  buildBandOptions($('#render-gray'), count, descriptions, render.gray || 1);
  $('#render-mode').value = mode;
  $('#render-ramp').value = render.ramp || 'terrain';
  syncRenderRows(mode);
  $('#render-modal').hidden = false;
}

function closeRenderDialog() {
  renderDialogLayer = null;
  $('#render-modal').hidden = true;
}

async function applyRenderConfig() {
  const layer = renderDialogLayer;
  if (!layer) return;
  const mode = $('#render-mode').value;
  const config = { mode };
  if (mode === 'rgb') {
    config.red = Number($('#render-red').value);
    config.green = Number($('#render-green').value);
    config.blue = Number($('#render-blue').value);
  } else if (mode === 'pseudocolor') {
    config.gray = Number($('#render-gray').value);
    config.ramp = $('#render-ramp').value;
  } else if (mode === 'gray') {
    config.gray = Number($('#render-gray').value);
  }
  closeRenderDialog();
  const renderJson = mode === 'auto' ? '' : JSON.stringify(config);
  toast(`正在应用显示设置：${layer.title}`);
  try {
    const meta = await invoke('start_raster_tiles', { path: layer.path, render: renderJson });
    if (!meta.ok) throw new Error(meta.error || '瓦片服务启动失败');
    stopCogPolling(layer);
    layer.tileUrl = meta.tile_url;
    layer.baseUrl = meta.base_url;
    layer.bounds = meta.bounds;
    layer.maxZoom = meta.max_zoom;
    layer.cogReady = meta.cog_ready === true;
    layer.version = 0;
    layer.bandCount = Number(meta.band_count) || layer.bandCount;
    layer.bandDescriptions = Array.isArray(meta.band_descriptions) ? meta.band_descriptions : layer.bandDescriptions;
    layer.render = meta.render || null;
    postEarth({
      type: 'geopilot:earth:raster',
      kind: 'raster',
      id: layer.id,
      tileUrl: layer.tileUrl,
      bounds: layer.bounds,
      maxZoom: layer.maxZoom,
      title: layer.title,
      replace: true,
      fly: false,
    });
    postEarth({ type: 'geopilot:earth:order', ids: state.layers.map(item => item.id) });
    renderLayers();
    if (!layer.cogReady) {
      startCogPolling(layer);
      toast(`${layer.title}：显示设置已更新，后台重建金字塔中`);
    } else {
      toast(`${layer.title}：显示设置已更新`);
    }
  } catch (error) {
    toast(error?.message || String(error), 4000);
  }
}

// ---------- settings & dialogs ----------

async function pickTif() {
  try {
    const path = await invoke('pick_tif');
    if (path) await openFile(path);
  } catch (error) {
    toast(error?.message || String(error));
  }
}

async function initSettings() {
  state.settings = await invoke('get_settings');
}

// ---------- drag & drop (Tauri native file drop) ----------

function initDragDrop() {
  const current = window.__TAURI__?.window?.getCurrentWindow;
  if (!current) return;
  try {
    current().onDragDropEvent(event => {
      const payload = event?.payload || {};
      const kind = payload.event || payload.type;
      const paths = payload.paths || [];
      if (kind === 'drop' || kind === 'dropped') {
        const supported = paths.filter(path => /\.(tiff?|geojson|json|kml|shp|csv|gpkg|gml|tab|mvt)$/i.test(path));
        if (!supported.length && paths.length) {
          toast('支持 GeoTIFF（.tif/.tiff）与矢量（SHP/GPKG/CSV/GeoJSON/KML/GML 等）');
          return;
        }
        for (const path of supported) openFile(path);
      }
    });
  } catch (_) { /* drag & drop is optional */ }
}

// ---------- boot ----------

$('#btn-root').addEventListener('click', addRoot);
$('#btn-open').addEventListener('click', pickTif);
$('#btn-refresh').addEventListener('click', () => { state.expanded.clear(); loadRoot(); });
$('#render-mode').addEventListener('change', () => syncRenderRows($('#render-mode').value));
$('#render-close').addEventListener('click', closeRenderDialog);
$('#render-cancel').addEventListener('click', closeRenderDialog);
$('#render-apply').addEventListener('click', applyRenderConfig);
$('#render-modal').addEventListener('click', event => {
  if (event.target === $('#render-modal')) closeRenderDialog();
});
$('#btn-clear-layers').addEventListener('click', () => {
  for (const layer of state.layers) {
    stopCogPolling(layer);
    postEarth({ type: 'geopilot:earth:remove', id: layer.id });
  }
  state.layers = [];
  renderLayers();
});

(async () => {
  try {
    await initSettings();
    await loadRoot();
    initDragDrop();
  } catch (error) {
    toast(error?.message || String(error));
  }
})();
