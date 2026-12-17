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
  } else if (data?.type === 'geopilot:earth:failed') {
    toast('数字地球初始化失败：' + (data.reason || ''));
  }
});

function basename(path) {
  return String(path).replace(/\\/g, '/').split('/').filter(Boolean).pop() || String(path);
}

// ---------- file tree ----------

async function loadRoot() {
  const tree = $('#tree');
  if (!state.settings?.rootDir) {
    tree.innerHTML = `<div class="tree-empty">尚未设置根目录<br>选择一个包含 GeoTIFF 的文件夹<button id="btn-pick-root-2">选择根目录</button></div>`;
    $('#btn-pick-root-2')?.addEventListener('click', pickRoot);
    return;
  }
  tree.innerHTML = '<div class="tree-empty">加载中…</div>';
  try {
    const entries = await invoke('list_dir', { path: null });
    tree.innerHTML = '';
    for (const entry of entries) {
      tree.appendChild(entry.isDir ? renderDirRow(entry) : renderTifRow(entry));
    }
    if (!tree.children.length) {
      tree.innerHTML = '<div class="tree-empty">根目录下没有文件夹或 GeoTIFF</div>';
    }
  } catch (error) {
    tree.innerHTML = `<div class="tree-empty">${error?.message || String(error)}</div>`;
  }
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
  row.className = 'tree-row tif';
  row.innerHTML = `<span class="icon">▦</span><span class="name"></span>`;
  row.querySelector('.name').textContent = entry.name;
  row.title = entry.path;
  row.addEventListener('dblclick', () => addToEarth(entry.path, entry.name));
  row.addEventListener('click', () => {
    document.querySelectorAll('.tree-row.tif').forEach(item => item.style.background = '');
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
      bounds: meta.bounds,
      maxZoom: meta.max_zoom,
      tileUrl: meta.tile_url,
      baseUrl: meta.base_url,
      cogReady: meta.cog_ready === true,
      version: 0,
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
    $('#empty-state').hidden = true;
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
    const remove = document.createElement('button');
    remove.className = 'remove';
    remove.textContent = '✕';
    remove.title = '移除';
    remove.addEventListener('click', () => {
      stopCogPolling(layer);
      postEarth({ type: 'geopilot:earth:remove', id: layer.id });
      state.layers = state.layers.filter(item => item !== layer);
      renderLayers();
      if (!state.layers.length) $('#empty-state').hidden = false;
    });
    row.append(eye, main, remove);
    list.appendChild(row);
  }
}

// ---------- settings & dialogs ----------

async function pickRoot() {
  try {
    const folder = await invoke('pick_root_folder');
    if (!folder) return;
    state.settings = await invoke('set_settings', { rootDir: folder, tilesExe: null, gdalBin: null });
    $('#root-label').textContent = folder;
    $('#root-label').title = folder;
    state.expanded.clear();
    await loadRoot();
    toast('根目录已更新');
  } catch (error) {
    toast(error?.message || String(error));
  }
}

async function pickTif() {
  try {
    const path = await invoke('pick_tif');
    if (path) await addToEarth(path);
  } catch (error) {
    toast(error?.message || String(error));
  }
}

async function initSettings() {
  state.settings = await invoke('get_settings');
  if (state.settings?.rootDir) {
    $('#root-label').textContent = state.settings.rootDir;
    $('#root-label').title = state.settings.rootDir;
  }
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
        const tiffs = paths.filter(path => /\.tiff?$/i.test(path));
        if (!tiffs.length && paths.length) {
          toast('仅支持 GeoTIFF（.tif / .tiff）文件');
          return;
        }
        for (const path of tiffs) addToEarth(path);
      }
    });
  } catch (_) { /* drag & drop is optional */ }
}

// ---------- boot ----------

$('#btn-root').addEventListener('click', pickRoot);
$('#btn-open').addEventListener('click', pickTif);
$('#btn-open-2').addEventListener('click', pickTif);
$('#btn-refresh').addEventListener('click', () => { state.expanded.clear(); loadRoot(); });
$('#btn-clear-layers').addEventListener('click', () => {
  for (const layer of state.layers) {
    stopCogPolling(layer);
    postEarth({ type: 'geopilot:earth:remove', id: layer.id });
  }
  state.layers = [];
  renderLayers();
  $('#empty-state').hidden = false;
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
