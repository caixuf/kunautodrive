import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { ok, done } from './test-utils.mjs';

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const previewHtml = fs.readFileSync(
  path.join(repo, 'tools/flowboard/map_preview.html'), 'utf8');
const previewJs = fs.readFileSync(
  path.join(repo, 'tools/flowboard/js/mapPreview.js'), 'utf8');
const indexHtml = fs.readFileSync(
  path.join(repo, 'tools/flowboard/index.html'), 'utf8');
const appJs = fs.readFileSync(
  path.join(repo, 'tools/flowboard/js/app.js'), 'utf8');

console.log('=== isolated map preview contracts ===\n');

ok('preview owns a real canvas',
  previewHtml.includes('<canvas id="scene3d-canvas"></canvas>'));
ok('preview initializes renderer with the canvas',
  previewJs.includes('init3DScene(canvas)'));
ok('preview never passes its container div as a canvas',
  !previewJs.includes("init3DScene(document.getElementById('scene3d'))"));
ok('preview installs THREE before loading view modules',
  previewJs.includes("import './bootstrap.js'"));
ok('preview does not override renderer software fallback',
  !previewJs.includes("setPerfTier('high')"));
ok('modal has a dedicated draggable panel and handle',
  indexHtml.includes('id="map-preview-panel"') &&
  indexHtml.includes('id="map-preview-handle"'));
ok('dragging uses pointer capture',
  appJs.includes('setPointerCapture') && appJs.includes("'pointermove'"));
ok('modal exposes a close control',
  indexHtml.includes('flowboard.closeMapPreview()'));
ok('preview includes extentFocus auto-framing for maps without route',
  previewJs.includes('function extentFocus') && previewJs.includes('extentFocus(edges)'));
ok('preview exports extentFocus',
  previewJs.includes('extentFocus }'));
ok('preview HUD has title/meta/legend info layer',
  previewHtml.includes('id="hud-title"') && previewHtml.includes('id="hud-meta"')
  && previewHtml.includes('id="legend"'));
ok('preview pan mode has a button, not only keyboard',
  previewHtml.includes('id="pan-toggle"') && previewJs.includes('panBtn'));
ok('preview stats overlay hidden by default with toggle (D3)',
  previewHtml.includes('id="stats-toggle"')
  && previewJs.includes("getElementById('stats-view')"));
ok('preview loading/error card has retry path',
  previewHtml.includes('id="msg-retry"') && previewJs.includes('msgRetry'));
ok('preview canvas touch-action none for drag smoothness',
  previewHtml.includes('touch-action: none'));

done();
