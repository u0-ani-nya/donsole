// donsole l2d —— 常驻实时 Live2D 渲染页（跑在 QtWebEngine 里，不需要 Node）
// 对外接口（C++ 侧用 runJavaScript 调）：
//   window.donsole.setState('idle'|'working'|'thinking'|'done')
//   window.donsole.setCursor(nx, ny)      // -1..1，-1 左上，1 右下
//   window.donsole.setLook('user'|'down'|'up'|'away')
//   window.donsole.ready                  // bool
//   window.donsole.state
(() => {
  const QS = new URLSearchParams(location.search);
  const MODEL = QS.get('model') || 'model/model.model3.json';
  const cfg = { fit: 1.0, anchor: 'top', scale: 2.8, offsetY: -0.18 };  // 上半身放大：像趴在窗口对面

  const st = {
    mode: 'idle',
    look: 'user',
    gaze: { x: 0, y: 0 },     // 当前（平滑后）
    target: { x: 0, y: 0 },   // 目标
    cursor: { x: 0, y: 0 },
    t: 0,
    nextIdleThink: 0,
    poseUntil: 0,
    tilt: 0,
    pose: null,               // 'tiltL' | 'tiltR'
    doneUntil: 0,
  };

  let app, model, cm, core, W = 1, H = 1, ready = false;

  let lastT = performance.now();

  const num = (v, d = 0) => (typeof v === 'number' && isFinite(v) ? v : d);

  function setParam(id, v) {
    try { cm.setParameterValueById(id, v); } catch (e) { /* 模型没这个参数就跳过 */ }
  }

  function addParam(id, v) {
    try { cm.addParameterValueById(id, v); } catch (e) {}
  }

  function resize() {
    W = Math.max(1, window.innerWidth);
    H = Math.max(1, window.innerHeight);
    if (!app) return;
    app.renderer.resize(W, H);
    if (!model) return;
    const nw = model.internalModel.width, nh = model.internalModel.height;
    const s = (H * cfg.fit) / nh * cfg.scale;
    model.scale.set(s);
    const w = nw * s, h = nh * s;
    const a = cfg.anchor || 'center-bottom';
    model.x = a.startsWith('left') ? 0 : a.startsWith('right') ? W - w : (W - w) / 2;
    model.y = a.startsWith('top') ? 0 : a === 'center' ? (H - h) / 2 : H - h;
    model.x += (cfg.offsetX || 0) * W;
    model.y += (cfg.offsetY || 0) * H;
  }

  async function boot() {
    PIXI.Ticker.shared.stop();
    app = new PIXI.Application({
      view: document.getElementById('c'),
      width: window.innerWidth,
      height: window.innerHeight,
      backgroundAlpha: 0,
      antialias: true,
      preserveDrawingBuffer: true,
    });
    model = await PIXI.live2d.Live2DModel.from(MODEL, {
      autoInteract: false,
      autoUpdate: false,
    });
    cm = model.internalModel.coreModel;
    core = cm.getModel();
    app.stage.addChild(model);
    resize();
    window.addEventListener('resize', resize);
    window.addEventListener('mousemove', (e) => api.setCursor(
      (e.clientX / window.innerWidth) * 2 - 1,
      (e.clientY / window.innerHeight) * 2 - 1));
    ready = true;
    api.ready = true;
    if (st.pending) { const p = st.pending; st.pending = null; onEnter(p); }
    requestAnimationFrame(loop);
  }

  // ---- 状态进入 ----
  function onEnter(mode) {
    if (mode === 'thinking') {
      st.nextIdleThink = st.t + 1.2;      // 进入后 1.2s 开始第一次小动作
    } else if (mode === 'done') {
      st.doneUntil = st.t + 3.2;
      st.pose = null;
      try { model.motion('Hand', 0); } catch (e) {}      // 举手
      try { model.expression('脸红'); } catch (e) {}
    } else if (mode === 'working') {
      st.pose = null;
      try { model.expression(''); } catch (e) {}
    } else {
      st.pose = null;
    }
  }

  // ---- 每帧：先让模型自己更新（动作/物理/眨眼），再覆盖视线和姿势 ----
  function tick(dt) {
    st.t += dt / 1000;
    if (st.mode === 'done' && st.doneUntil && st.t > st.doneUntil + 2.0) {
      st.mode = 'idle'; api.state = 'idle';
    }
    model.update(dt);

    // 目标视线
    let tx = 0, ty = 0;
    if (st.mode === 'working') {
      // 读书：眼球一行行从左扫到右，扫完跳回左边（带一点换行下移）
      const lineDur = 0.9;                       // 一行 0.9 秒
      const t = st.t;
      const line = Math.floor(t / lineDur) % 3;  // 三行循环
      const phase = (t % lineDur) / lineDur;
      const sweep = -0.75 + 1.5 * Math.min(1, phase * 1.06);   // -0.75 → +0.75
      tx = (phase > 0.94 ? -0.75 : sweep);
      ty = -0.80 - line * 0.06;                  // 越低行越往下看
    } else if (st.mode === 'thinking') {
      // 缓慢左右飘 + 略抬眼（思考时的视线游移）
      tx = -0.2 + Math.sin(st.t * 0.55) * 0.28 + Math.sin(st.t * 1.7) * 0.06;
      ty = 0.5 + Math.sin(st.t * 0.9) * 0.08;
      if (st.t > st.nextIdleThink && st.pose === null && st.t > st.poseUntil) {
        // 纯头部表演：偶尔歪头（不再抬手）
        st.pose = Math.random() < 0.5 ? 'tiltL' : 'tiltR';
        st.poseUntil = st.t + 2.2 + Math.random() * 1.8;
        st.nextIdleThink = st.poseUntil + 3.0 + Math.random() * 4.5;
      }
    } else if (st.mode === 'done') {
      // 完成时也追鼠标（兴奋地看着你）
      if (st.look === 'user') { tx = st.cursor.x; ty = st.cursor.y; }
      else { tx = 0.05; ty = 0.1; }
    } else {
      // idle：盯着用户（光标），没有光标时轻微飘
      if (st.look === 'user') { tx = st.cursor.x; ty = st.cursor.y; }
      else if (st.look === 'down') { tx = 0; ty = -0.8; }
      else if (st.look === 'up') { tx = 0; ty = 0.8; }
      else { tx = 0.8; ty = 0; }
      tx += Math.sin(st.t * 0.7) * 0.06;
    }

    // 姿势（托腮 / 挠头）覆盖
    if (st.pose && st.t > st.poseUntil) st.pose = null;

    // 平滑
    const k = Math.min(1, dt / 140);
    st.gaze.x += (tx - st.gaze.x) * k;
    st.gaze.y += (ty - st.gaze.y) * k;

    // 头部 / 眼球
    setParam('ParamEyeBallX', st.gaze.x);
    setParam('ParamEyeBallY', st.gaze.y);
    setParam('ParamAngleX', st.gaze.x * 18);
    setParam('ParamAngleY', st.gaze.y * 14);
    setParam('ParamBodyAngleX', st.gaze.x * 6);

    // 呼吸
    setParam('ParamBreath', 0.5 + Math.sin(st.t * 1.6) * 0.5);

    // 姿势细节：只做头部（歪头平滑过渡），手臂不动
    let tiltTarget = 0;
    if (st.pose === 'tiltL') tiltTarget = -11;
    else if (st.pose === 'tiltR') tiltTarget = 12;
    if (st.mode === 'done') tiltTarget = Math.sin(st.t * 9) * 5;
    st.tilt += (tiltTarget - st.tilt) * Math.min(1, dt / 220);
    setParam('ParamAngleZ', st.tilt);
    setParam('ParamBodyAngleZ', st.mode === 'done' ? Math.sin(st.t * 9) * 4 : 0);

    app.renderer.render(app.stage);
  }

  function loop(now) {
    const dt = Math.min(50, now - lastT);
    lastT = now;
    try { tick(dt); } catch (e) { console.error(e); }
    requestAnimationFrame(loop);
  }

  const api = {
    ready: false,
    state: 'idle',
    setState(mode) {
      // 即使页面还没 ready 也先记住，boot 完成后自动生效
      st.mode = mode;
      api.state = mode;
      if (ready) onEnter(mode);
      else st.pending = mode;
      return true;
    },
    setCursor(nx, ny) {
      st.cursor.x = Math.max(-1, Math.min(1, num(nx)));
      st.cursor.y = Math.max(-1, Math.min(1, num(ny)));
    },
    setLook(which) { st.look = which; },
    setLayout(o) {
      if (!o) return;
      if (typeof o.fit === 'number') cfg.fit = Math.max(0.2, Math.min(2, o.fit));
      if (typeof o.scale === 'number') cfg.scale = Math.max(0.05, Math.min(8, o.scale));
      if (typeof o.anchor === 'string') cfg.anchor = o.anchor;
      if (typeof o.offsetY === 'number') cfg.offsetY = Math.max(-10, Math.min(10, o.offsetY));
      if (typeof o.offsetX === 'number') cfg.offsetX = Math.max(-10, Math.min(10, o.offsetX));
      resize();
      return cfg;
    },
    loadModel(url) {
      return PIXI.live2d.Live2DModel.from(url, { autoInteract: false, autoUpdate: false })
        .then((m) => {
          if (model) { app.stage.removeChild(model); model.destroy(); }
          model = m; cm = model.internalModel.coreModel; core = cm.getModel();
                app.stage.addChild(model);
          resize();
          return true;
        })
        .catch((e) => { console.error('loadModel failed', e); return false; });
    },
    debug() {
      return { mode: st.mode, gaze: st.gaze, pose: st.pose, t: st.t,
               w: W, h: H, model: !!model };
    },
  };
  window.donsole = api;
  boot().catch((e) => {
    console.error('l2d boot failed', e);
    window.donsole = api;
    api.error = String((e && e.stack) || e);
  });
})();

// ============================================================ 终端文字层（画在 webgl 画布之上）
// C++ 侧每帧推一次屏幕内容：window.donsole.setTerm({rows,cols,cw,ch,font,size,lines,colors,cur})
(() => {
  const termCanvas = document.getElementById('term');
  if (!termCanvas) return;
  const ctx = termCanvas.getContext('2d');
  let cur = { rows: 0, cols: 0, cw: 8, ch: 16, font: 'monospace', size: 12, glass: 0.25 };
  let lines = [], colors = [], cursor = null, sel = null;
  // 中文字形回退：QtWebEngine 对单一字体族的缺字形回退不如 Chrome，必须显式列出
  const asciiFont = () => cur.size + 'px ' + cur.font + ', "Consolas", "Courier New", monospace';
  const cjkFont = () => cur.size + 'px "Microsoft YaHei UI", "Microsoft YaHei", "SimSun", sans-serif';
  const pickFont = (ch) => (ch && ch.codePointAt(0) >= 0x2E80 ? cjkFont() : asciiFont());

  function paint() {
    const dpr = window.devicePixelRatio || 1;
    // 画布铺满整个窗口（否则拉伸窗口时玻璃底会露出边）
    const W = window.innerWidth, H = window.innerHeight;
    if (termCanvas.width !== Math.ceil(W * dpr) || termCanvas.height !== Math.ceil(H * dpr)) {
      termCanvas.width = Math.ceil(W * dpr);
      termCanvas.height = Math.ceil(H * dpr);
    }
    termCanvas.style.width = W + 'px';
    termCanvas.style.height = H + 'px';
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, W, H);
    if (cur.glass > 0) {
      ctx.fillStyle = 'rgba(8,10,18,' + cur.glass + ')';
      ctx.fillRect(0, 0, W, H);
    }
    // 选区高亮（画在文字下面、立绘上面）
    if (sel && sel.length === 4) {
      let [r1, c1, r2, c2] = sel;
      if (r1 > r2 || (r1 === r2 && c1 > c2)) { const t = [r1, c1]; [r1, c1] = [r2, c2]; [r2, c2] = t; }
      ctx.fillStyle = 'rgba(120,170,255,0.38)';
      for (let r = r1; r <= r2; r++) {
        const from = (r === r1) ? c1 : 0;
        const to = (r === r2) ? c2 : (cur.cols - 1);
        if (to < from) continue;
        ctx.fillRect(from * cur.cw, r * cur.ch, (to - from + 1) * cur.cw, cur.ch);
      }
    }
    ctx.font = asciiFont();
    ctx.textBaseline = 'middle';
    // 深色描边阴影：叠在立绘上也看得清
    ctx.shadowColor = 'rgba(0,0,0,0.9)';
    ctx.shadowBlur = 2;
    ctx.shadowOffsetX = 0;
    ctx.shadowOffsetY = 1;

    // 背景色块
    for (const [r, c, fg, bg, bold] of colors) {
      if (!bg) continue;
      ctx.fillStyle = '#' + (bg & 0xffffff).toString(16).padStart(6, '0');
      ctx.fillRect(c * cur.cw, r * cur.ch, cur.cw, cur.ch);
    }
    // 文字
    for (let r = 0; r < lines.length; r++) {
      const line = lines[r];
      if (!line) continue;
      ctx.fillStyle = cur.fg || '#e2e8f4';
      let x = 0;
      for (const ch of line) {
        if (ch !== ' ') {
          ctx.fillStyle = cur.fg || '#e2e8f4';
          ctx.font = pickFont(ch);
          ctx.fillText(ch, x, r * cur.ch + cur.ch / 2);
        }
        x += cur.cw;
      }
      ctx.font = asciiFont();
    }
    // 上色（非默认色/加粗）
    for (const [r, c, fg, bg, bold] of colors) {
      if (!fg && !bold) continue;
      const line = lines[r] || '';
      const ch = Array.from(line)[c] || ' ';
      ctx.fillStyle = fg ? '#' + (fg & 0xffffff).toString(16).padStart(6, '0') : '#ffffff';
      ctx.font = (bold ? 'bold ' : '') + pickFont(ch);
      ctx.fillText(ch, Array.from(line).slice(0, c).join('').length * cur.cw,
                   r * cur.ch + cur.ch / 2);
      ctx.font = asciiFont();
    }
    ctx.shadowColor = 'transparent';
    ctx.shadowBlur = 0;
    // 光标
    if (cursor && cursor[2]) {
      ctx.fillStyle = 'rgba(200,220,255,0.45)';
      ctx.fillRect(cursor[0] * cur.cw, cursor[1] * cur.ch, cur.cw, cur.ch);
    }
  }

  window.addEventListener('resize', () => paint());

  // C++ 侧：文字颜色 / 玻璃底
  window.donsole = window.donsole || {};
  window.donsole.setTermStyle = (o) => {
    if (!o) return;
    if (typeof o.fg === 'string' && o.fg) cur.fg = o.fg;
    if (typeof o.glass === 'number') cur.glass = Math.max(0, Math.min(0.85, o.glass));
    paint();
  };
  window.donsole.getLayout = () => ({ scale: cfg.scale, offsetX: cfg.offsetX || 0, offsetY: cfg.offsetY || 0, anchor: cfg.anchor });

  const api = window.donsole || {};
  api.setTerm = (payload) => {
    if (!payload) return;
    cur.rows = payload.rows || cur.rows;
    cur.cols = payload.cols || cur.cols;
    cur.cw = payload.cw || cur.cw;
    cur.ch = payload.ch || cur.ch;
    cur.font = payload.font || cur.font;
    cur.size = payload.size || cur.size;
    cur.fg = payload.fg || cur.fg;
    if (typeof payload.glass === 'number') cur.glass = payload.glass;
    lines = payload.lines || [];
    colors = payload.colors || [];
    cursor = payload.cur || null;
    sel = payload.sel || null;
    paint();
  };
  window.donsole = api;
})();
