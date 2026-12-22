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

// ============================================================ 背景层（壁纸 + 染色）
// C++ 侧在设置变化/页面加载完成后调用：
//   window.donsole.setBg({url:'file:///...', opacity:0.84, tint:'#0a0e18', strength:0.2, base:'#0e1220'})
// 背景由页面画，Qt 那边不再绘制壁纸，这样窗口里只有一个不透明的 Chromium 表面。
(() => {
  const wall = document.getElementById('wall');
  const tint = document.getElementById('tint');
  if (!wall) return;
  const api = window.donsole || (window.donsole = {});
  api.setBg = (o) => {
    if (!o) return false;
    if (typeof o.base === 'string' && o.base) document.body.style.backgroundColor = o.base;
    wall.style.backgroundImage = o.url ? "url('" + o.url + "')" : 'none';
    if (typeof o.opacity === 'number')
      wall.style.opacity = String(Math.max(0, Math.min(1, o.opacity)));
    if (tint) {
      tint.style.backgroundColor = (typeof o.tint === 'string' && o.tint) ? o.tint : 'transparent';
      tint.style.opacity = (typeof o.strength === 'number')
        ? String(Math.max(0, Math.min(1, o.strength))) : '0';
    }
    return true;
  };
})();

// ============================================================ 终端 / 标签 / 分屏（画在 webgl 画布之上）
// C++ 侧每次变化推一次整个 scene（布局由 C++ 算好，页面只负责画）：
//   { tabBar, tabs:[{title,active,rect,close}], activeTab,
//     panes:[{id,rect,active,term:{cw,ch,size,lines,colors,cur,sel,pre}}],
//     seps:[[x,y,w,h]], newTab:[x,y,w,h] }
// 背景和立绘始终整窗（不参与切分），只有每个 pane 的终端内容按 rect 裁剪。
(() => {
  const termCanvas = document.getElementById('term');
  if (!termCanvas) return;
  const ctx = termCanvas.getContext('2d');

  // 全局文字样式（来自 setTermStyle）
  const style = { fg: '#e2e8f4', family: '', weight: 400, shadow: true, shadowStrength: 0.9 };
  let scene = null;

  // 字体族：C++ 侧可以指定任意已装字体（黑体 / 微软雅黑 / 方正喵呜 / 华康少女…）
  const famCss = () => {
    const f = (style.family || '').trim();
    return f ? "'" + f.replace(/'/g, "\\'") + "', " : '';
  };
  const weightCss = (extraBold) => {
    if (extraBold) return 'bold ';
    const w = style.weight || 400;
    return w >= 600 ? 'bold ' : (w >= 500 ? '500 ' : '');
  };
  const asciiFont = (size, bold) =>
    weightCss(bold) + size + 'px ' + famCss() + '"Consolas", "Courier New", monospace';
  const cjkFont = (size, bold) =>
    weightCss(bold) + size + 'px ' + famCss() +
    '"Microsoft YaHei UI", "Microsoft YaHei", "SimHei", "SimSun", sans-serif';
  const pickFont = (ch, size, bold) =>
    (ch && ch.codePointAt(0) >= 0x2E80 ? cjkFont(size, bold) : asciiFont(size, bold));

  // 东亚洲宽字符：占两个单元格宽度（payload 里后面跟一个补位空格）
  function isWideCp(cp) {
    if (!cp) return false;
    return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x9FFF) ||
           (cp >= 0xA960 && cp <= 0xA97F) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
           (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE6F) ||
           (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0x1F000 && cp <= 0x1FAFF) ||
           (cp >= 0x20000 && cp <= 0x3FFFD);
  }
  // 单元格列号 → 像素 x（宽字符按两格推进）
  function xForCol(line, c, cw) {
    let x = 0, col = 0, i = 0;
    while (i < line.length && col < c) {
      const ch = line[i];
      if (isWideCp(ch.codePointAt(0))) { x += cw * 2; col += 2; i += 2; }
      else { x += cw; col += 1; i += 1; }
    }
    if (col < c) x += (c - col) * cw;
    return x;
  }
  // 文字阴影：可开关、可调强度（不是整屏压暗的黑底）
  const applyShadow = () => {
    if (style.shadow) {
      const a = (typeof style.shadowStrength === 'number') ? style.shadowStrength : 0.9;
      ctx.shadowColor = 'rgba(0,0,0,' + a + ')';
      ctx.shadowBlur = 2;
      ctx.shadowOffsetX = 0;
      ctx.shadowOffsetY = 1;
    } else {
      clearShadow();
    }
  };
  const clearShadow = () => {
    ctx.shadowColor = 'transparent';
    ctx.shadowBlur = 0;
    ctx.shadowOffsetX = 0;
    ctx.shadowOffsetY = 0;
  };

  // 每行每个字符的 x 位置：按字体「自然步进」测量，而不是用固定单元格宽度。
  // 固定单元格在非等宽字体（方正喵呜 / 华康少女之类）下会让字之间出现空隙。
  const xsCache = new Map();
  function lineXs(line, size, bold) {
    const key = size + '|' + (style.family || '') + '|' + (style.weight || 400) + '|' +
                (bold ? 1 : 0) + '|' + line;
    let xs = xsCache.get(key);
    if (xs) return xs;
    xs = new Float32Array(line.length + 1);
    let x = 0, i = 0;
    while (i < line.length) {
      const ch = line[i];
      const wide = isWideCp(ch.codePointAt(0));
      xs[i] = x;
      ctx.font = pickFont(ch, size, bold);
      x += ctx.measureText(ch).width;
      if (wide) {
        // payload 里宽字符后面跟一个补位空格：位置记在它身上，但不占宽度
        if (i + 1 < line.length) xs[i + 1] = x;
        i += 2;
      } else {
        i += 1;
      }
    }
    xs[line.length] = x;
    if (xsCache.size > 400) xsCache.clear();
    xsCache.set(key, xs);
    return xs;
  }
  // 第 c 个单元格的 x 起点 / 宽度（越界就贴到行尾）
  function xsAt(xs, len, c) {
    const idx = Math.max(0, Math.min(c, len));
    return xs[idx];
  }

  // 画一个窗格里的终端内容（坐标平移到 pane 左上角）
  function paintTerm(t, ox, oy) {
    if (!t) return;
    const cw = t.cw || 8, chh = t.ch || 16, size = t.size || 12;
    const cols = t.cols || 0;
    const lines = t.lines || [];
    const colors = t.colors || [];
    const sel = t.sel || null;
    const cursor = t.cur || null;
    const pre = t.pre || null;
    const fgDefault = t.fg || style.fg || '#e2e8f4';

    ctx.textBaseline = 'middle';
    // 两种排版：
    //   - 普通屏幕（shell/prompt/普通输出）：按字体自然步进，比例字体下字距自然；
    //   - 备用屏（whiptail/vim/htop 等全屏程序）：必须按列网格，否则对话框边框
    //     和背景块会错位（比例字体里空格只有几像素宽，整屏背景会被切成竖条）。
    const grid = !!t.alt;
    const xsOf = (line) => grid ? null : lineXs(line, size, false);
    const ax = (line, xs, c) => grid ? c * cw : xsAt(xs, line.length, c);
    // 背景/选区按设备像素对齐：CSS 坐标取整在 1.5x 缩放屏上仍会落出半像素，
    // 格子边缘会被抗锯齿画出一道细线。
    const dpr = window.devicePixelRatio || 1;
    const snap = (v) => Math.round(v * dpr) / dpr;

    // 选区（画在文字下面）
    if (sel && sel.length === 4) {
      let [r1, c1, r2, c2] = sel;
      if (r1 > r2 || (r1 === r2 && c1 > c2)) { const tmp = [r1, c1]; [r1, c1] = [r2, c2]; [r2, c2] = tmp; }
      ctx.fillStyle = 'rgba(120,170,255,0.38)';
      for (let r = r1; r <= r2; r++) {
        const from = (r === r1) ? c1 : 0;
        const to = (r === r2) ? c2 : (cols - 1);
        if (to < from) continue;
        const line = lines[r] || '';
        const xs = xsOf(line);
        const x1 = ax(line, xs, from);
        const x2 = ax(line, xs, to + 1);
        ctx.fillRect(ox + x1, oy + r * chh, Math.max(cw, x2 - x1), chh);
      }
    }
    // 背景色块：不带文字阴影（否则每格边缘压出暗线，整屏像棋盘）
    clearShadow();
    for (const item of colors) {
      const [r, c, fg, bg, bold] = item;
      if (!bg) continue;
      const line = lines[r] || '';
      const xs = xsOf(line);
      const ch = line[c] || ' ';
      const wide = isWideCp(ch.codePointAt(0));
      ctx.fillStyle = '#' + (bg & 0xffffff).toString(16).padStart(6, '0');
      // 网格模式：宽字符背景占 2 格；自然模式：背景到下一列的位置。
      let x0, x1;
      if (grid) {
        x0 = snap(ox + c * cw);
        x1 = snap(ox + (c + (wide ? 2 : 1)) * cw);
      } else {
        x0 = snap(ox + ax(line, xs, c));
        x1 = snap(ox + ax(line, xs, c + 1));
      }
      const y0 = snap(oy + r * chh);
      const y1 = snap(oy + (r + 1) * chh);
      ctx.fillRect(x0, y0, Math.max(1, x1 - x0), Math.max(1, y1 - y0));
    }
    applyShadow();
    // 文字
    for (let r = 0; r < lines.length; r++) {
      const line = lines[r];
      if (!line) continue;
      const xs = xsOf(line);
      let i = 0;
      while (i < line.length) {
        const ch = line[i];
        const wide = isWideCp(ch.codePointAt(0));
        if (ch !== ' ') {
          ctx.fillStyle = fgDefault;
          ctx.font = pickFont(ch, size, false);
          ctx.fillText(ch, ox + (grid ? i * cw : xs[i]), oy + r * chh + chh / 2);
        }
        i += wide ? 2 : 1;
      }
    }
    // 上色（非默认色 / 加粗）
    for (const item of colors) {
      const [r, c, fg, bg, bold] = item;
      if (!fg && !bold) continue;
      const line = lines[r] || '';
      const ch = line[c] || ' ';
      const xs = xsOf(line);
      ctx.fillStyle = fg ? '#' + (fg & 0xffffff).toString(16).padStart(6, '0') : '#ffffff';
      ctx.font = pickFont(ch, size, !!bold);
      ctx.fillText(ch, ox + ax(line, xs, c), oy + r * chh + chh / 2);
    }
    clearShadow();
    // 光标
    if (cursor && cursor[2]) {
      const line = lines[cursor[1]] || '';
      const xs = xsOf(line);
      ctx.fillStyle = 'rgba(200,220,255,0.45)';
      ctx.fillRect(ox + ax(line, xs, cursor[0]), oy + cursor[1] * chh, cw, chh);
    }
    // 输入法组合文字（带下划线）
    if (pre && pre.t) {
      applyShadow();
      const px = ox + (pre.c || 0) * cw, py = oy + (pre.r || 0) * chh;
      ctx.fillStyle = 'rgba(255,255,255,0.92)';
      ctx.font = pickFont(pre.t, size, false);
      ctx.fillText(pre.t, px, py + chh / 2);
      clearShadow();
      ctx.fillRect(px, py + chh - 2, ctx.measureText(String(pre.t)).width, 2);
    }
  }

  // 工具栏（新建标签页 / 拆分视图 / 复制 / 粘贴 / 设置）——按钮矩形由 C++ 算
  function paintToolbar(sc) {
    const H = sc.toolbarH || 0;
    if (!H) return;
    ctx.fillStyle = 'rgba(16,21,31,0.92)';
    ctx.fillRect(0, 0, window.innerWidth, H);
    ctx.textBaseline = 'middle';
    ctx.font = '12px "Microsoft YaHei UI", "Microsoft YaHei", sans-serif';
    for (const b of (sc.toolbar || [])) {
      const r = b.rect || [];
      if (r.length !== 4) continue;
      const [x, y, w, h] = r;
      ctx.fillStyle = 'rgba(38,52,72,0.9)';
      ctx.fillRect(x, y, w, h);
      ctx.strokeStyle = 'rgba(120,150,190,0.35)';
      ctx.lineWidth = 1;
      ctx.strokeRect(x + 0.5, y + 0.5, w - 1, h - 1);
      ctx.fillStyle = '#dbe6f5';
      ctx.fillText(b.label || '', x + 10, y + h / 2);
    }
  }

  // 标签条：每个标签 = [状态] Donsole-<对话标题>，矩形也是 C++ 算的
  function paintTabs(sc) {
    const H = sc.tabBar || 0;
    if (!H) return;
    const barY = sc.toolbarH || 0;
    ctx.fillStyle = 'rgba(9,12,20,0.9)';
    ctx.fillRect(0, barY, window.innerWidth, H);
    ctx.font = '12px "Microsoft YaHei UI", "Microsoft YaHei", sans-serif';
    ctx.textBaseline = 'middle';
    for (const tab of (sc.tabs || [])) {
      const r = tab.rect || [];
      if (r.length !== 4) continue;
      const [x, y, w, h] = r;
      ctx.fillStyle = tab.active ? 'rgba(38,52,72,0.95)' : 'rgba(20,26,38,0.8)';
      ctx.fillRect(x, y, w, h);
      if (tab.active) {
        ctx.fillStyle = 'rgba(90,200,190,0.95)';
        ctx.fillRect(x + 6, y + h - 2, w - 12, 2);
      }
      // 状态字形：红=未连接 / 黄=忙碌 / 绿=空闲
      const state = String(tab.state || 'offline');
      const dot = state === 'offline' ? '#d9534f'
                : (state === 'working' || state === 'thinking') ? '#f0ad4e' : '#5cb85c';
      ctx.fillStyle = dot;
      ctx.fillText(String(tab.mark || '\u25CF'), x + 9, y + h / 2);
      // Donsole-<AI 对话标题>
      const t0 = String(tab.title || '');
      const label = t0 ? 'Donsole-' + t0 : 'Donsole';
      ctx.fillStyle = tab.active ? '#eaf2ff' : '#9fb0c8';
      const cr = tab.close || [];
      const maxW = w - 44;
      let shown = label;
      while (shown.length > 1 && ctx.measureText(shown).width > maxW) shown = shown.slice(0, -1);
      if (shown.length < label.length) shown = shown.slice(0, -1) + '\u2026';
      ctx.fillText(shown, x + 24, y + h / 2);
      if (cr.length === 4) {
        ctx.strokeStyle = tab.active ? '#cfe6ff' : '#8fa0b8';
        ctx.lineWidth = 1.4;
        ctx.beginPath();
        ctx.moveTo(cr[0] + 3, cr[1] + 3);
        ctx.lineTo(cr[0] + cr[2] - 3, cr[1] + cr[3] - 3);
        ctx.moveTo(cr[0] + cr[2] - 3, cr[1] + 3);
        ctx.lineTo(cr[0] + 3, cr[1] + cr[3] - 3);
        ctx.stroke();
      }
    }
    const nt = sc.newTab || [];
    if (nt.length === 4) {
      const cx = nt[0] + nt[2] / 2, cy = nt[1] + nt[3] / 2;
      ctx.strokeStyle = '#9fb0c8';
      ctx.lineWidth = 1.6;
      ctx.beginPath();
      ctx.moveTo(cx - 5, cy); ctx.lineTo(cx + 5, cy);
      ctx.moveTo(cx, cy - 5); ctx.lineTo(cx, cy + 5);
      ctx.stroke();
    }
  }

  function paint() {
    const dpr = window.devicePixelRatio || 1;
    const W = window.innerWidth, H = window.innerHeight;
    if (termCanvas.width !== Math.ceil(W * dpr) || termCanvas.height !== Math.ceil(H * dpr)) {
      termCanvas.width = Math.ceil(W * dpr);
      termCanvas.height = Math.ceil(H * dpr);
    }
    termCanvas.style.width = W + 'px';
    termCanvas.style.height = H + 'px';
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    clearShadow();
    ctx.clearRect(0, 0, W, H);
    if (!scene) return;
    paintToolbar(scene);
    paintTabs(scene);
    for (const p of (scene.panes || [])) {
      const r = p.rect || [];
      if (r.length !== 4) continue;
      ctx.save();
      ctx.beginPath();
      ctx.rect(r[0], r[1], r[2], r[3]);
      ctx.clip();
      paintTerm(p.term || {}, r[0], r[1]);
      // 回滚指示条（历史行数 > 0 时出现在窗格右缘）
      const sc = p.term && p.term.scroll;
      if (sc && sc.hist > 0) {
        const rows = (p.term.rows || 1);
        const total = sc.hist + rows;
        const barH = Math.max(24, r[3] * rows / total);
        const frac = sc.hist > 1 ? Math.min(1, sc.off / sc.hist) : 0;
        const barY = r[1] + (r[3] - barH) * (1 - frac);
        ctx.fillStyle = sc.off > 0 ? 'rgba(160,200,240,0.55)' : 'rgba(150,180,220,0.3)';
        ctx.fillRect(r[0] + r[2] - 6, barY, 4, barH);
      }
      if (p.active) {
        clearShadow();
        ctx.strokeStyle = 'rgba(90,200,190,0.45)';
        ctx.lineWidth = 1;
        ctx.strokeRect(r[0] + 0.5, r[1] + 0.5, r[2] - 1, r[3] - 1);
      }
      ctx.restore();
    }
    // 分屏标题条：移到新标签页 / 最大化 / 关闭（Konsole 的 TerminalHeaderBar）
    for (const p of (scene.panes || [])) {
      const hr = p.header || [];
      if (hr.length !== 4) continue;
      ctx.fillStyle = 'rgba(18,24,34,0.92)';
      ctx.fillRect(hr[0], hr[1], hr[2], hr[3]);
      ctx.textBaseline = 'middle';
      ctx.font = '11px "Microsoft YaHei UI", "Microsoft YaHei", sans-serif';
      ctx.fillStyle = p.active ? '#cfe0f5' : '#8fa3bd';
      let t = String(p.htitle || '');
      const maxW = hr[2] - 78;
      while (t.length > 1 && ctx.measureText(t).width > maxW) t = t.slice(0, -1);
      ctx.fillText(t, hr[0] + 8, hr[1] + hr[3] / 2);
      for (const b of (p.hbtns || [])) {
        const r = b.rect || [];
        if (r.length !== 4) continue;
        ctx.fillStyle = b.id === 'close' ? 'rgba(140,70,70,0.4)' : 'rgba(70,95,130,0.4)';
        ctx.fillRect(r[0], r[1], r[2], r[3]);
        ctx.fillStyle = '#d8e6f8';
        ctx.font = '12px sans-serif';
        const g = b.id === 'move' ? '\u2197' : (b.id === 'max' ? (p.max ? '\u25A0' : '\u25A1') : '\u00D7');
        ctx.fillText(g, r[0] + r[2] / 2 - 4, r[1] + r[3] / 2);
        ctx.font = '11px "Microsoft YaHei UI", "Microsoft YaHei", sans-serif';
      }
    }
    // 分割条
    clearShadow();
    for (const s of (scene.seps || [])) {
      if (!s || s.length !== 4) continue;
      ctx.fillStyle = 'rgba(120,150,190,0.18)';
      ctx.fillRect(s[0], s[1], s[2], s[3]);
      ctx.fillStyle = 'rgba(140,170,210,0.55)';
      if (s[2] < s[3]) ctx.fillRect(s[0] + s[2] / 2 - 1, s[1] + 4, 2, s[3] - 8);
      else ctx.fillRect(s[0] + 4, s[1] + s[3] / 2 - 1, s[2] - 8, 2);
    }
  }

  window.addEventListener('resize', () => paint());

  const api = window.donsole || {};
  // C++ 侧每次推整个场景（标签条 + 每个窗格的终端内容 + 分割条）
  api.setScene = (s) => { if (!s) return; scene = s; paint(); };
  // C++ 侧：字体族 / 字重 / 颜色 / 阴影
  api.setTermStyle = (o) => {
    if (!o) return;
    if (typeof o.fg === 'string' && o.fg) style.fg = o.fg;
    if (typeof o.font === 'string') style.family = o.font;
    if (typeof o.weight === 'number') style.weight = o.weight;
    if (typeof o.shadow === 'boolean') style.shadow = o.shadow;
    if (typeof o.shadowStrength === 'number')
      style.shadowStrength = Math.max(0, Math.min(1, o.shadowStrength));
    paint();
  };
  window.donsole = api;
})();
