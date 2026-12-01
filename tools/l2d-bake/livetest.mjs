import http from 'node:http'; import fs from 'node:fs'; import path from 'node:path';
import puppeteer from 'puppeteer-core';
const ROOT = '/home/mark/deepseek-harness/default-workspace/donsole/assets/web';
const MIME = { '.html':'text/html; charset=utf-8', '.js':'text/javascript', '.json':'application/json', '.png':'image/png' };
const srv = http.createServer((q,r)=>{
  const u = new URL(q.url,'http://x'); const pn = decodeURIComponent(u.pathname);
  const f = path.join(ROOT, pn === '/' ? 'index.html' : pn);
  fs.readFile(f,(e,b)=>{ if(e){ r.writeHead(404); r.end('404'); return; }
    r.writeHead(200,{'content-type': MIME[path.extname(f)] || 'application/octet-stream'}); r.end(b); });
});
await new Promise(r=>srv.listen(0,'127.0.0.1',r));
const port = srv.address().port;
const b = await puppeteer.launch({executablePath:'/usr/bin/google-chrome', headless:'new',
  args:['--no-sandbox','--enable-unsafe-swiftshader','--hide-scrollbars']});
const p = await b.newPage();
await p.setViewport({width: 900, height: 620, deviceScaleFactor: 1});
p.on('pageerror', e => console.log('[pageerror]', String(e).slice(0,200)));
p.on('console', m => { if (m.type()==='error') console.log('[console]', m.text().slice(0,200)); });
await p.goto(`http://127.0.0.1:${port}/`, {waitUntil:'load', timeout:60000});
try {
  await p.waitForFunction('window.donsole && (window.donsole.ready || window.donsole.error)', {timeout:60000});
} catch (e) { console.log('等待超时'); }
const info = await p.evaluate(()=>({ready: window.donsole && window.donsole.ready, err: window.donsole && window.donsole.error}));
console.log('ready:', JSON.stringify(info));
if (!info.ready) { await b.close(); srv.close(); process.exit(1); }
for (const mode of ['idle','working','thinking','done']) {
  await p.evaluate((m)=>window.donsole.setState(m), mode);
  await new Promise(r=>setTimeout(r, 2200));
  await p.screenshot({path:`/tmp/live-${mode}.png`, omitBackground:true});
  const dbg = await p.evaluate(()=>window.donsole.debug());
  console.log(mode, '->', JSON.stringify(dbg).slice(0,200));
}
await b.close(); srv.close();
