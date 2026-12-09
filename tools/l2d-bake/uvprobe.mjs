import http from 'node:http'; import fs from 'node:fs'; import path from 'node:path';
import { fileURLToPath } from 'node:url';
import puppeteer from 'puppeteer-core';
const HERE = path.dirname(fileURLToPath(import.meta.url));
const mp = process.argv[2]; const md = path.dirname(mp), mf = path.basename(mp);
const srv = http.createServer((q,r)=>{ const u=new URL(q.url,'http://x'); const pn=decodeURIComponent(u.pathname); let f;
  if(pn==='/') f=path.join(HERE,'index.html');
  else if(pn==='/core/live2dcubismcore.min.js') f=path.join(HERE,'vendor','live2dcubismcore.min.js');
  else if(pn.startsWith('/vendor/')) f=path.join(HERE,'node_modules',pn.slice(8));
  else if(pn.startsWith('/model/')) f=path.join(md,pn.slice(7));
  else f=path.join(HERE,pn);
  fs.readFile(f,(e,b)=>{ if(e){r.writeHead(404);r.end();return;} const ext=path.extname(f);
    r.writeHead(200,{'content-type':ext==='.js'?'text/javascript':ext==='.json'?'application/json':ext==='.png'?'image/png':'text/html'}); r.end(b);});});
await new Promise(r=>srv.listen(0,'127.0.0.1',r));
const port = srv.address().port;
const b = await puppeteer.launch({executablePath:'/usr/bin/google-chrome', headless:'new', args:['--no-sandbox','--enable-unsafe-swiftshader']});
const p = await b.newPage();
await p.goto(`http://127.0.0.1:${port}/?model=${encodeURIComponent(mf)}`,{waitUntil:'load',timeout:60000});
await p.waitForFunction('window.__ready || window.__err',{timeout:60000});
const err=await p.evaluate(()=>window.__err); if(err) throw new Error(err);
const out = await p.evaluate(() => {
  const core = window.__model.internalModel.coreModel.getModel();
  const ids = core.drawables.ids;
  const target = ['ArtMesh246','ArtMesh682'].map(id => ids.indexOf(id));
  const info = target.map(i => {
    const uv = core.drawables.vertexUvs[i];
    let umin=1e9,vmin=1e9,umax=-1e9,vmax=-1e9;
    for (let k=0;k<uv.length;k+=2){ const a=uv[k],b=uv[k+1];
      if(a<umin)umin=a; if(b<vmin)vmin=b; if(a>umax)umax=a; if(b>vmax)vmax=b; }
    return { i, id: ids[i], tex: core.drawables.textureIndices[i],
             uv: [umin, vmin, umax, vmax].map(x => +x.toFixed(5)),
             nv: uv.length/2 };
  });
  // 检查其他 drawable 的 UV 是否与目标区域重叠
  const [u0,v0,u1,v1] = info[0].uv;
  const overlaps = [];
  for (let i = 0; i < core.drawables.count; i++) {
    if (target.includes(i)) continue;
    const uv = core.drawables.vertexUvs[i];
    let umin=1e9,vmin=1e9,umax=-1e9,vmax=-1e9;
    for (let k=0;k<uv.length;k+=2){ const a=uv[k],b=uv[k+1];
      if(a<umin)umin=a; if(b<vmin)vmin=b; if(a>umax)umax=a; if(b>vmax)vmax=b; }
    if (core.drawables.textureIndices[i] !== info[0].tex) continue;
    if (umin < u1 && umax > u0 && vmin < v1 && vmax > v0) overlaps.push({ i, id: ids[i], uv:[umin,vmin,umax,vmax].map(x=>+x.toFixed(4)) });
  }
  return { info, overlaps: overlaps.slice(0, 10), overlapCount: overlaps.length };
});
console.log(JSON.stringify(out, null, 1).slice(0, 2000));
await b.close(); srv.close();
