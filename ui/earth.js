let viewer = null;
let localLayers = new Map();
let localRasterLayer = null;
let readyPosted = false;

function postReady(ok, reason) {
  if (readyPosted) return;
  readyPosted = true;
  window.parent.postMessage({ type: ok ? 'geopilot:earth:ready' : 'geopilot:earth:failed', reason: reason || '' }, '*');
}

let lastViewerError = null;

function createViewerOnce() {
  try {
    const probe = document.createElement('canvas');
    if (!probe.getContext('webgl2') && !probe.getContext('webgl')) {
      throw new Error('WebGL 上下文创建失败（GPU 尚未就绪）');
    }
    viewer = new Cesium.Viewer('cesium', {
      baseLayer: false,
      baseLayerPicker: false,
      animation: false,
      timeline: false,
      geocoder: false,
      sceneModePicker: false,
      navigationHelpButton: false,
      infoBox: false,
      selectionIndicator: false,
      terrainProvider: new Cesium.EllipsoidTerrainProvider(),
    });
    viewer.imageryLayers.addImageryProvider(new Cesium.UrlTemplateImageryProvider({
      url: 'https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/{z}/{y}/{x}',
      maximumLevel: 18,
    }));
    return true;
  } catch (error) {
    lastViewerError = error;
    viewer = null;
    return false;
  }
}

const shandongRectangle = (typeof Cesium !== 'undefined') ? Cesium.Rectangle.fromDegrees(114.82, 34.38, 122.71, 38.37) : null;
function flyShandong(){ if (!viewer || !shandongRectangle) return; viewer.camera.flyTo({destination: shandongRectangle, duration: 1.2}); }
function clearLocalRaster(){
  if(localRasterLayer){ viewer.imageryLayers.remove(localRasterLayer, true); localRasterLayer = null; }
}

function addLocalLayer(data) {
  const id = data.id || `layer_${Date.now()}`;
  // "replace" swaps an existing layer in place (e.g. quick blurry preview ->
  // finished COG pyramid); visibility carries over and the camera stays.
  let keepVisible;
  if (data.replace && localLayers.has(id)) {
    const previous = localLayers.get(id);
    keepVisible = previous?.kind === 'raster' ? previous.layer.show : undefined;
    removeLocalLayer(id);
  }
  if (localLayers.has(id)) return id;
  if (data.kind === 'raster' && data.tileUrl) {
    const [w, s, e, n] = data.bounds || [];
    if ([w, s, e, n].every(Number.isFinite)) {
      const rectangle = Cesium.Rectangle.fromDegrees(w, s, e, n);
      const provider = new Cesium.UrlTemplateImageryProvider({
        url: data.tileUrl,
        maximumLevel: Number(data.maxZoom) || 18,
        tilingScheme: new Cesium.WebMercatorTilingScheme(),
        rectangle,
      });
      localRasterLayer = viewer.imageryLayers.addImageryProvider(provider);
      if (keepVisible !== undefined) localRasterLayer.show = keepVisible;
      viewer.imageryLayers.raiseToTop(localRasterLayer);
      localLayers.set(id, { kind: 'raster', layer: localRasterLayer });
      if (data.fly !== false) {
        viewer.camera.flyTo({ destination: rectangle, duration: 1.2 });
      }
    }
  } else if (data.geojson) {
    const source = Cesium.GeoJsonDataSource.load(data.geojson, { clampToGround: true });
    source.then(loaded => {
      viewer.dataSources.add(loaded);
      viewer.flyTo(loaded, { duration: 1.2 }).catch(() => {});
      localLayers.set(id, { kind: 'geojson', source: loaded });
    }).catch(error => {
      console.warn('geojson load failed', error);
    });
  }
  return id;
}

function setLayerVisible(id, visible) {
  const entry = localLayers.get(id);
  if (!entry) return;
  if (entry.kind === 'raster') {
    entry.layer.show = visible;
  } else {
    entry.source.show = visible;
  }
}

function removeLocalLayer(id) {
  const entry = localLayers.get(id);
  if (!entry) return;
  if (entry.kind === 'raster') {
    viewer.imageryLayers.remove(entry.layer, true);
    if (localRasterLayer === entry.layer) localRasterLayer = null;
  } else {
    viewer.dataSources.remove(entry.source, true);
  }
  localLayers.delete(id);
}

function fitAllLocalLayers() {
  const bounds = [];
  for (const entry of localLayers.values()) {
    if (entry.kind === 'geojson' && entry.source && entry.source.entities) {
      try {
        const b = entry.source.entities.computeBoundingSphere();
        if (b) bounds.push(b);
      } catch (_) { /* ignore */ }
    }
  }
  if (!bounds.length) { flyShandong(); return; }
  const sphere = Cesium.BoundingSphere.fromBoundingSpheres(bounds);
  viewer.camera.flyToBoundingSphere(sphere, { duration: 1.2, offset: new Cesium.HeadingPitchRange(0, Cesium.Math.toRadians(-45), 0) });
}

function clearAllLocalLayers() {
  for (const id of [...localLayers.keys()]) removeLocalLayer(id);
}

async function loadTiles(url){
  if(!url) return;
  const tileset = await Cesium.Cesium3DTileset.fromUrl(url);
  viewer.scene.primitives.add(tileset);
  viewer.flyTo(tileset, {duration: 1.2});
}
async function loadGeoJson(url){
  if(!url) return;
  const source = await Cesium.GeoJsonDataSource.load(url, {clampToGround: true});
  viewer.dataSources.add(source);
  viewer.flyTo(source, {duration: 1.2});
}
async function loadLocalGeoJson(file){
  const text = await file.text();
  const source = await Cesium.GeoJsonDataSource.load(JSON.parse(text), {clampToGround: true});
  viewer.dataSources.add(source);
  viewer.flyTo(source, {duration: 1.2});
}
const $ = (selector, root = document) => root.querySelector(selector);

function onViewerReady() {
  window.addEventListener('message', event => {
    const data = event.data;
    if (data?.type === 'geopilot:earth:ready') {
      window.parent.postMessage({ type: 'geopilot:earth:ready' }, '*');
      return;
    }
    if (data?.type === 'geopilot:earth:raster' || data?.type === 'geopilot:earth:geojson' || data?.type === 'geopilot:earth:fly') {
      const id = addLocalLayer(data);
      window.parent.postMessage({ type: 'geopilot:earth:added', id }, '*');
      if (data.type === 'geopilot:earth:fly' && Array.isArray(data.bounds)) {
        const [w,s,e,n] = data.bounds;
        viewer.camera.flyTo({destination: Cesium.Rectangle.fromDegrees(w,s,e,n), duration: 1.2});
      }
      return;
    }
    if (data?.type === 'geopilot:earth:visibility') {
      setLayerVisible(data.id, data.visible !== false);
      return;
    }
    if (data?.type === 'geopilot:earth:remove') {
      removeLocalLayer(data.id);
      return;
    }
    if (data?.type === 'geopilot:earth:fit') {
      fitAllLocalLayers();
      return;
    }
    if (data?.type === 'geopilot:earth:clear') {
      clearAllLocalLayers();
      return;
    }
  });
  try {
    $('#load-url').onclick = async () => {
      const url = $('#earth-url').value.trim();
      if(!url) return;
      try { /\.(geojson|json)(\?.*)?$/i.test(url) ? await loadGeoJson(url) : await loadTiles(url); }
      catch(error) { alert('加载失败：' + error.message); }
    };
    $('#load-file').onclick = () => $('#earth-file').click();
    $('#earth-file').onchange = async event => { const file = event.target.files[0]; if(file) { try { await loadLocalGeoJson(file); } catch(error) { alert('加载失败：' + error.message); } } };
    $('#fly-shandong').onclick = flyShandong;
    $('#clear-layers').onclick = () => {
      clearAllLocalLayers();
      viewer.dataSources.removeAll();
      viewer.scene.primitives.removeAll();
      const hint = $('#earth-hint-text');
      if(hint) hint.textContent = 'Cesium · Digital Earth · 支持 3D Tiles、GeoJSON 与本地 GDAL 栅格叠加';
    };
  } catch (error) {
    console.warn('earth toolbar wiring failed', error);
  }
  flyShandong();
  postReady(true);
}
(function bootstrapViewer() {
  const delays = [0, 500, 1500, 3000, 5000];
  let attemptIndex = 0;
  function attempt() {
    if (createViewerOnce()) {
      onViewerReady();
      return;
    }
    attemptIndex += 1;
    if (attemptIndex < delays.length) {
      setTimeout(attempt, delays[attemptIndex]);
      return;
    }
    const message = String(lastViewerError && lastViewerError.message ? lastViewerError.message : lastViewerError);
    const fallback = document.getElementById('earth-fallback');
    const reason = document.getElementById('earth-fallback-reason');
    if (fallback) fallback.hidden = false;
    if (reason) reason.textContent = message;
    postReady(false, message);
  }
  attempt();
})();

window.__earthDebug = () => ({
  viewer: !!viewer,
  layers: localLayers.size,
  imagery: viewer ? viewer.imageryLayers.length : -1,
  cameraHeight: viewer ? Math.round(viewer.camera.positionCartographic.height) : -1,
});
