#!/usr/bin/env node
// l2d-bake —— 把 Live2D(Cubism 4) 模型烘焙成 donsole-t 能吃的 PNG 帧序列
//
//   node bake.mjs --model /path/cat.model3.json --out /tmp/myl2d \
//        --states idle:Idle,thinking:TapBody --fps 12 --seconds 4 --height 720 \
//        --chrome /usr/bin/google-chrome
//
// 产物：<out>/<state>/NNN.png + <out>/manifest.json
import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import puppeteer from 'puppeteer-core';

const HERE = path.dirname(fileURLToPath(import.meta.url));

function arg(name, def = undefined) {
  const i = process.argv.indexOf('--' + name);
  if (i === -1) return def;
  const v = process.argv[i + 1];
  return v && !v.startsWith('--') ? v : true;
}

const modelPath = path.resolve(String(arg('model', '')));
const outDir = path.resolve(String(arg('out', './l2d-out')));
const fps = Number(arg('fps', 12));
const seconds = Number(arg('seconds', 4));
const height = Number(arg('height', 720));
const chrome = String(arg('chrome', process.env.CHROME_PATH || '/usr/bin/google-chrome'));
const width = Number(arg('width', 0)); // 0 = 按模型比例算
const offsetY = Number(arg('offset-y', 0));
const anchor = String(arg('anchor', 'right-bottom'));
const fitRatio = Number(arg('fit-ratio', 0.85));

if (!modelPath || !fs.existsSync(modelPath)) {
  console.error('缺少 --model <xxx.model3.json> 或文件不存在:', modelPath);
  process.exit(2);
}

// ---- 状态表：idle:Idle,thinking:TapBody 或者 done:Idle:0 ----
const statesSpec = String(arg('states', 'idle:Idle'));
const states = statesSpec.split(',').map((s) => {
  const [name, motion, idx] = s.split(':');
  return { name: name.trim(), motion: (motion || 'Idle').trim(), index: Number(idx || 0) };
});

// ---- 静态服务器：/ → index.html，/vendor/* → node_modules，/model/* → 模型目录 ----
const modelDir = path.dirname(modelPath);
const modelFile = path.basename(modelPath);
const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript',
  '.mjs': 'text/javascript',
  '.json': 'application/json',
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.webp': 'image/webp',
};

const corePath = path.join(HERE, 'vendor', 'live2dcubismcore.min.js');
if (!fs.existsSync(corePath)) {
  console.error('缺少 Cubism Core:', corePath);
  console.error('下载: curl -o tools/l2d-bake/vendor/live2dcubismcore.min.js \\');
  console.error('      https://cubism.live2d.com/sdk-web/cubismcore/live2dcubismcore.min.js');
  process.exit(2);
}

const server = http.createServer((req, res) => {
  const url = new URL(req.url, 'http://x');
  const pathname = decodeURIComponent(url.pathname);
  let file;
  if (pathname === '/') file = path.join(HERE, 'index.html');
  else if (pathname === '/core/live2dcubismcore.min.js') file = corePath;
  else if (pathname.startsWith('/vendor/')) file = path.join(HERE, 'node_modules', pathname.slice('/vendor/'.length));
  else if (pathname.startsWith('/model/')) file = path.join(modelDir, pathname.slice('/model/'.length));
  else file = path.join(HERE, pathname);

  fs.readFile(file, (err, buf) => {
    if (err) { res.writeHead(404); res.end('404 ' + url.pathname); return; }
    res.writeHead(200, { 'content-type': MIME[path.extname(file)] || 'application/octet-stream' });
    res.end(buf);
  });
});

const listen = () => new Promise((ok) => server.listen(0, '127.0.0.1', () => ok(server.address().port)));

// ---- 主流程 ----
const port = await listen();
const frameCount = Math.max(1, Math.round(fps * seconds));
const dt = 1000 / fps;

const browser = await puppeteer.launch({
  executablePath: chrome,
  headless: 'new',
  args: [
    '--no-sandbox',
    '--enable-unsafe-swiftshader',
    '--hide-scrollbars',
  ],
});

try {
  const page = await browser.newPage();
  page.on('console', (m) => console.error('[page:' + m.type() + ']', m.text()));
  page.on('pageerror', (e) => console.error('[pageerror]', e.message));
  page.on('error', (e) => console.error('[crash]', e.message));
  page.on('requestfailed', (r) => console.error('[reqfail]', r.url().slice(0, 120), r.failure()?.errorText));

  const first = await page.goto(`http://127.0.0.1:${port}/?model=${encodeURIComponent(modelFile)}`,
    { waitUntil: 'load', timeout: 30000 });
  if (!first || !first.ok()) throw new Error('页面加载失败');

  await page.waitForFunction('window.__ready || window.__err', { timeout: 30000 });
  const boot = await page.evaluate(() => ({ err: window.__err, motions: window.__motions, nat: window.__nat }));
  if (boot.err) throw new Error('模型加载失败: ' + boot.err);
  console.log('动作组:', JSON.stringify(boot.motions), '原始尺寸:', boot.nat.w + 'x' + boot.nat.h);

  // 用模型真实比例决定画布宽度，再在页面里 fit 一次（避免重复导航）
  const W = width > 0 ? width : Math.round((boot.nat.w / boot.nat.h) * height);
  const H = height;
  await page.setViewport({ width: W, height: H, deviceScaleFactor: 1 });
  const fitted = await page.evaluate((w, h) => window.fit(w, h), W, H);
  console.log('画布:', fitted.w + 'x' + fitted.h, 'scale=' + fitted.scale.toFixed(3));

  fs.mkdirSync(outDir, { recursive: true });
  const manifestStates = {};

  for (const st of states) {
    const dir = path.join(outDir, st.name);
    fs.rmSync(dir, { recursive: true, force: true });
    fs.mkdirSync(dir, { recursive: true });

    const ok = await page.evaluate((m, i) => window.setMotion(m, i), st.motion, st.index);
    if (!ok) console.warn(`  状态 ${st.name}: 动作组 "${st.motion}" 不存在，退回默认`);

    const frames = [];
    for (let f = 0; f < frameCount; f++) {
      await page.evaluate((d) => window.step(d), dt);
      const name = String(f).padStart(3, '0') + '.png';
      await page.screenshot({
        path: path.join(dir, name),
        omitBackground: true,
        clip: { x: 0, y: 0, width: W, height: H },
        captureBeyondViewport: false,
      });
      frames.push(`${st.name}/${name}`);
    }
    manifestStates[st.name] = { fps, loop: true, frames };
    console.log(`  ${st.name}: ${frames.length} 帧 (motion=${st.motion}[${st.index}])`);
  }

  const manifest = {
    version: 1,
    anchor,
    scale: 1.0,
    offset: [0, offsetY],
    fit: { mode: 'height', ratio: fitRatio },
    default: states[0].name,
    source: { model: modelPath, bakedAt: new Date().toISOString() },
    states: manifestStates,
  };
  fs.writeFileSync(path.join(outDir, 'manifest.json'), JSON.stringify(manifest, null, 2));
  console.log('完成:', outDir, '尺寸', W + 'x' + H);
} finally {
  await browser.close();
  server.close();
}
