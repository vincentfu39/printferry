// 介面測試＋截圖：node tests/ui.mjs <網址> <密碼> <輸出資料夾>。需先啟動 xlb-sim 並已開始列印多零件檔案。
import { spawn } from 'node:child_process';
import { mkdirSync, writeFileSync, readdirSync, mkdtempSync } from 'node:fs';
import { homedir, tmpdir } from 'node:os';
const [, , URL_, PW, OUT, PART = ''] = process.argv; // 第四個參數 job 或 calib 只跑一半，可接兩個模擬器同時跑
 mkdirSync(OUT, { recursive: true });
const c = homedir() + '/Library/Caches/ms-playwright', d = readdirSync(c).filter(x => x.startsWith('chromium_headless_shell')).pop();
const port = 9400 + Math.floor(Math.random() * 400);
const pr = spawn(`${c}/${d}/chrome-headless-shell-mac-arm64/chrome-headless-shell`, [`--remote-debugging-port=${port}`, `--user-data-dir=${mkdtempSync(tmpdir() + '/xlbui')}`, '--no-first-run', 'about:blank'], { stdio: 'ignore' });
for (const x of ['SIGINT', 'SIGTERM', 'SIGPIPE', 'SIGHUP']) process.on(x, () => { pr.kill(); process.exit(1); });
const zz = ms => new Promise(r => setTimeout(r, ms)); let t;
for (let i = 0; i < 50 && !t; i++) { await zz(100); try { t = (await (await fetch(`http://127.0.0.1:${port}/json`)).json()).find(x => x.type === 'page'); } catch { } }
const ws = new WebSocket(t.webSocketDebuggerUrl); await new Promise(r => ws.onopen = r);
let id = 0; const wait = new Map(), errs = [];
ws.onmessage = m => { const j = JSON.parse(m.data); if (j.id) { wait.get(j.id)?.(j); wait.delete(j.id); } else if (j.method === 'Runtime.exceptionThrown') errs.push(j.params.exceptionDetails.exception?.description || j.params.exceptionDetails.text); else if (j.method === 'Log.entryAdded' && j.params.entry.level === 'error') errs.push(j.params.entry.text + ' ' + (j.params.entry.url || '')); };
const cdp = (method, params = {}) => new Promise(r => { wait.set(++id, r); ws.send(JSON.stringify({ id, method, params })); });
const ev = async x => { const r = await cdp('Runtime.evaluate', { expression: `(async()=>{${x}})()`, awaitPromise: true, returnByValue: true }); if (r.result.exceptionDetails) errs.push('eval: ' + r.result.exceptionDetails.exception?.description); return r.result.result?.value; };
const size = (w, h, m, dark) => Promise.all([cdp('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor: m ? 2 : 1, mobile: !!m }), cdp('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-color-scheme', value: dark ? 'dark' : 'light' }] })]);
const shot = async (n, full) => { const o = { format: 'png' }; if (full) { const l = (await cdp('Page.getLayoutMetrics')).result.cssContentSize; o.captureBeyondViewport = true; o.clip = { x: 0, y: 0, width: l.width, height: Math.min(l.height, 3000), scale: 1 }; } writeFileSync(`${OUT}/${n}.png`, Buffer.from((await cdp('Page.captureScreenshot', o)).result.data, 'base64')); };
let bad = 0; const ok = (n, v) => { console.log((v ? 'PASS ' : 'FAIL ') + n); if (!v) bad++; };
const overflow = () => ev('return document.documentElement.scrollWidth-innerWidth');
await cdp('Page.enable'); await cdp('Runtime.enable'); await cdp('Log.enable'); await size(1360, 860);
await cdp('Page.navigate', { url: URL_ }); await zz(900); await shot('00-login');
await ev(`document.querySelector('#pw').value=${JSON.stringify(PW)};document.querySelector('.gate form').requestSubmit()`); await zz(2500);
await ev(`window.bad=[];new MutationObserver(m=>m.forEach(x=>x.addedNodes.forEach(n=>n.classList.contains('err')&&bad.push(n.textContent)))).observe(document.querySelector('#toasts'),{childList:true})`);
ok('登入後看到列印頁', await ev(`return !!document.querySelector('.plate')`));
const say = () => ev(`return document.querySelector('.guide').hidden?'':document.querySelector('.guide').innerText`), press = (root, n) => ev(`const b=[...document.querySelectorAll('${root} button')].find(b=>b.textContent===${JSON.stringify(n)}&&!b.disabled&&b.offsetParent);if(!b)throw Error('找不到按鈕 '+${JSON.stringify(n)});b.click()`);
const until = async (f, ms = 12000) => { for (const e = Date.now() + ms; Date.now() < e; await zz(150)) if (await f()) return true; return false; }, sim = e => ev(`await fetch('/sim/${e}')`);
if (PART === 'std') {              // 一般的 Marlin：床面 220 × 222，不支援的功能不出現
  ok('標準模式：有零件圖', await until(() => ev(`return document.querySelectorAll('.part').length>1`))); await shot('s1-job');
  ok('標準模式：床面刻度', await ev(`const t=[...document.querySelectorAll('.tnum')].map(x=>x.textContent);return t.includes('200')&&!t.includes('125')&&S.st.std`));
  ok('標準模式：零件在床面內', await ev(`const b=document.querySelector('.bed').getBoundingClientRect();return [...document.querySelectorAll('.part')].every(p=>{const r=p.getBoundingClientRect();return r.left>=b.left-1&&r.right<=b.right+1&&r.top>=b.top-1&&r.bottom<=b.bottom+1})`));
  ok('標準模式：沒有換線按鈕', await ev(`return ![...document.querySelectorAll('.acts button')].some(b=>b.textContent==='換線'&&b.offsetParent)`));
  await press('.acts', '暫停'); ok('標準模式：暫停', await until(() => ev(`return S.st.job==='paused'`))); await press('.acts', '繼續列印'); ok('標準模式：繼續', await until(() => ev(`return S.st.job==='printing'`)));
  await ev(`await api('stop?job='+S.st.job_id,null)`); ok('標準模式：停止', await until(() => ev(`return S.st.job==='idle'`)));
  for (const [k, n] of [['control', 's2-control'], ['calib', 's3-calib'], ['settings', 's4-settings']]) { await ev(`go('${k}')`); await zz(1200); await shot(n, true); }
  ok('標準模式：設定頁說明', await ev(`return document.querySelector('.page').innerText.includes('目前是標準模式')&&!document.querySelector('.page').innerText.includes('SD 卡傳檔測試')`));
  await ev(`go('calib')`); await zz(900); ok('標準模式：讀到參數', await until(() => ev(`return !!document.querySelector('#t-k')?.offsetParent`)));
  await size(390, 844, true); for (const k of ['job', 'control', 'calib', 'settings']) { await ev(`go('${k}')`); await zz(500); ok('標準模式：' + k + ' 手機沒有橫向捲動', await overflow() <= 0); if (k === 'job') await shot('s5-phone'); }
}
if (PART !== 'calib' && PART !== 'std') {
const n = await ev(`return document.querySelectorAll('.part').length`); ok(`床面有零件（${n}）`, n > 1); await shot('01-job');
// 列印換了一個、零件圖還在路上：舊的零件不能再點，選取也不能帶過去
const sw = await ev(`const f=window.fetch;let go;const g=new Promise(r=>go=r);window.fetch=async(u,o)=>{if(String(u).includes('job/meta'))await g;return f(u,o)};
const old=document.querySelectorAll('.part')[1];while(busyPoll)await new Promise(r=>setTimeout(r,20));S.metaKey='old';S.sel.add(0);const p=poll();for(let i=0;i<100&&S.meta;i++)await new Promise(r=>setTimeout(r,20));await new Promise(r=>setTimeout(r,50));
const mid=document.querySelectorAll('.part').length,t=document.querySelector('.plate-msg').innerText;old.dispatchEvent(new MouseEvent('click',{bubbles:true}));const sel=S.sel.size;go();await p;window.fetch=f;return [mid,sel,document.querySelectorAll('.part').length,S.sel.size,t]`);
ok('換列印時舊零件圖立刻失效', sw && sw[0] === 0 && sw[1] === 0 && sw[2] === n && sw[3] === 0 && sw[4].includes('正在讀取零件圖'));
await ev(`document.querySelectorAll('.part')[6].dispatchEvent(new MouseEvent('click',{bubbles:true}))`); await ev(`document.querySelectorAll('.part')[7].dispatchEvent(new MouseEvent('click',{bubbles:true}))`); await zz(200); await shot('02-select');
await ev(`[...document.querySelectorAll('.pick button')].find(b=>b.textContent==='停止零件').click()`); await zz(200); await shot('03-confirm');
await ev(`document.querySelector('#dlg .danger').click()`); await zz(2500); ok('兩個零件已停止', (await ev(`return document.querySelectorAll('.part.off').length`)) === 2); await shot('04-stopped');
await ev(`document.querySelectorAll('.part')[7].dispatchEvent(new MouseEvent('click',{bubbles:true}))`); await zz(100); await ev(`[...document.querySelectorAll('.pick button')].find(b=>b.textContent==='復原').click()`); await zz(2000); ok('復原一個零件', (await ev(`return document.querySelectorAll('.part.off').length`)) === 1);
await ev(`document.querySelector('.acts .main').click()`); await zz(3500); ok('暫停', (await ev(`return document.querySelector('.say').textContent`)).includes('暫停')); await ev(`document.querySelector('.acts .main').click()`); await zz(2500); ok('繼續', !(await ev(`return document.querySelector('.say').textContent`)).includes('暫停'));
await press('.acts', '換線'); await zz(200); await press('#dlg', '開始換線'); ok('換線：退料', await until(async () => (await say()).includes('正在退出舊線材'))); ok('換線：插線', await until(async () => (await say()).includes('插入新線材\n\n把') || (await say()).includes('已插好'))); await shot('05-insert');
await press('.guide', '已插好，開始擠出'); ok('換線：詢問', await until(async () => (await say()).includes('再擠一點'))); await shot('06-ask'); await press('.guide', '再擠一點'); ok('換線：按下後換到擠料', await until(async () => !(await say()).includes('再擠一點'))); ok('換線：再擠後再問', await until(async () => (await say()).includes('再擠一點'))); await press('.guide', '繼續列印'); ok('換線：接著印', await until(async () => !(await say()) && !(await ev(`return document.querySelector('.say').textContent`)).includes('換線')));
await sim('runout'); ok('斷料提示', await until(async () => (await say()).includes('線材用完了') && (await say()).includes('已插好'))); await press('.guide', '已插好，開始擠出'); ok('感測器仍沒有線材', await until(async () => (await say()).includes('關閉斷料偵測並繼續'))); await size(390, 844, 1); await zz(300); await shot('2-m-runout'); ok('斷料手機沒有橫向捲動', (await overflow()) <= 0); await size(1360, 860); await press('.guide', '關閉斷料偵測並繼續'); ok('換完線後沒有殘留提示', await until(async () => !(await say()) && await ev(`return S.st.job==='printing'&&!document.body.innerText.includes('在等你確認')`)));
for (const t of ['files', 'control', 'history', 'settings']) { await ev(`document.querySelector('[data-t=${t}]').click()`); await zz(1300); await shot('1-' + t, true); ok(`${t} 桌面沒有橫向捲動`, (await overflow()) <= 0); }
await ev(`document.querySelector('[data-t=control]').click()`); await zz(500); await ev(`const m=document.querySelector('#mat');m.value='PETG';m.dispatchEvent(new Event('change'))`); ok('材料預熱', await ev(`return document.querySelector('#ctl').innerText.includes('預熱到 235° / 75°')`)); await ev(`const m=document.querySelector('#mat');m.value='PLA';m.dispatchEvent(new Event('change'))`);
await size(390, 844, 1); for (const t of ['job', 'files', 'control', 'calib', 'history', 'settings']) { await ev(`document.querySelector('[data-t=${t}]').click()`); await zz(1300); await shot('2-m-' + t, t !== 'job'); ok(`${t} 手機沒有橫向捲動`, (await overflow()) <= 0); if (t === 'job') await shot('2-m-job-full', true); }
await size(1360, 860, 0, true); await ev(`document.querySelector('[data-t=job]').click()`); await zz(1300); await shot('3-dark-job'); await size(390, 844, 1, true); await zz(500); await shot('3-dark-m-job');
await size(320, 640, 1); await zz(500); ok('320px 沒有橫向捲動', (await overflow()) <= 0);
}
if (PART !== 'job' && PART !== 'std') {
// 停止後做校正
await size(1360, 860); await ev(`document.querySelector('[data-t=job]').click()`); await press('.acts', '停止整個列印'); await zz(200); await press('#dlg', '停止列印'); ok('停止', await until(() => ev(`return document.querySelector('.say').textContent==='可以開始列印'`)));
ok('顯示上次結果', await until(() => ev(`return document.querySelector('.last').offsetParent!==null&&document.querySelector('.last').innerText.includes('沒有印完')&&!document.querySelector('.last button').disabled`))); await shot('4-last');
await size(390, 844, 1); await zz(300); await shot('4-m-last'); await size(1360, 860);
await ev(`document.querySelector('[data-t=settings]').click()`); await until(() => ev(`return document.body.innerText.includes('測試 SD 卡')`)); await press('.page', '測試 SD 卡'); await zz(200); await press('#dlg', '開始測試'); ok('SD 卡測試', await until(() => ev(`return document.body.innerText.includes('讀寫都正確')`), 60000)); await shot('4-settings', true);
await ev(`const l=[...document.querySelectorAll('.check')].find(x=>x.textContent==='傳通知到手機').querySelector('input');l.checked=true;l.closest('.page').querySelectorAll('.row').forEach(r=>{if([...r.children].some(b=>b.textContent==='傳一則測試通知'))r.children[0].click()})`); ok('通知主題自動產生', await until(() => ev(`return /ferry-[0-9a-f]{16}/.test(document.querySelector('.page').innerText)`))); await press('.page', '傳一則測試通知'); ok('測試通知', await until(() => ev(`return document.querySelector('#toasts').innerText.includes('已送出測試通知')`)));
await ev(`document.querySelector('[data-t=history]').click()`); ok('紀錄頁可以再印一次', await until(() => ev(`const b=[...document.querySelectorAll('.list button')].find(b=>b.textContent==='再印一次');return b&&!b.disabled`))); await shot('4-history'); await press('.list', '再印一次'); await until(() => ev(`return document.querySelector('#dlg').open`)); await press('#dlg', '開始列印'); ok('再印一次開始了', await until(() => ev(`return S.st.job==='printing'&&S.tab==='job'`)));
await until(() => ev(`return !!document.querySelector('.acts').offsetParent`)); await press('.acts', '停止整個列印'); await zz(200); await press('#dlg', '停止列印'); ok('再次停止', await until(() => ev(`return document.querySelector('.say').textContent==='可以開始列印'`)));
await ev(`document.querySelector('[data-t=calib]').click()`); ok('讀到參數', await until(() => ev(`return document.querySelector('#t-k')?.value==='0.05'`))); await shot('4-calib', true); ok('校正頁沒有橫向捲動', (await overflow()) <= 0);
await press('.calib', '開始校正高度'); await zz(200); await press('#dlg', '開始'); ok('Z：開始', await until(() => ev(`return S.st.bed&&S.st.bed.mode==='zcal'&&document.querySelector('.big').offsetParent!==null`)));
for (let i = 0; i < 40; i++) { const z = await ev('return S.st.bed.z'); if (z <= 1.01) break; await press('.calib', '降 1'); await until(() => ev(`return S.st.bed.z<${z}-.9`), 5000); }
ok('Z：靠近床面後停用降 1', await until(() => ev(`return [...document.querySelectorAll('.calib button')].find(b=>b.textContent==='降 1'&&b.offsetParent).disabled`)));
await press('.calib', '降 0.1'); ok('Z：讀數', await until(() => ev(`return S.st.bed.z<1&&document.querySelector('.calib > div .big:not(#tz)').textContent===S.st.bed.z.toFixed(2)+' mm'`)));
for (let i = 0; i < 40; i++) { const z = await ev('return S.st.bed.z'); if (z <= -1) break; await press('.calib', '降 0.1'); await until(() => ev(`return S.st.bed.z<${z}-.05`), 5000); }
await shot('4-calib-z', true); await size(390, 844, 1); await zz(400); await shot('4-m-calib', true); ok('校正手機沒有橫向捲動', (await overflow()) <= 0); await size(1360, 860); await press('.calib', '儲存這個高度'); await zz(200); ok('Z：先確認紙已拿開', await ev(`return document.querySelector('#dlg').open&&document.querySelector('#dlg').textContent.includes('紙')`)); await press('#dlg', '已拿開，儲存'); ok('Z：儲存後結束', await until(() => ev(`return !S.st.bed`), 25000));
await until(() => ev(`return ![...document.querySelectorAll('.calib button')].find(b=>b.textContent==='開始調整').disabled`)); await press('.calib', '開始調整'); await zz(200); await press('#dlg', '開始'); ok('四角', await until(() => ev(`return document.querySelector('.spots').offsetParent!==null`))); await until(() => ev(`return S.st.bed&&!S.st.busy`), 6000); await zz(1500); await press('.calib', '右側'); ok('四角：停在床面上方', await until(() => ev(`return !S.st.busy&&S.st.bed.z>=1.99&&S.st.bed.z<=2.01`))); await press('.calib', '降 0.5'); ok('四角：一步一步降', await until(() => ev(`return Math.abs(S.st.bed.z-1.5)<.02`))); await shot('4-calib-tram', true); await press('.calib', '結束調整'); await until(() => ev(`return document.querySelector('.spots').offsetParent===null`));
await until(() => ev(`return S.st.temp.nozzle<60&&![...document.querySelectorAll('.calib button')].find(b=>b.textContent==='開始校正溫度').disabled`), 60000); await press('.calib', '開始校正溫度'); await zz(4500); await shot('4-calib-pid', true); ok('PID 完成', await until(() => ev(`return document.body.innerText.includes('校正完成')`), 25000)); await press('.calib', '儲存到印表機'); ok('PID 儲存', await until(() => ev(`return !document.body.innerText.includes('校正完成')`)));
await sim('plr'); ok('恢復列印：先確認', await until(async () => (await say()).includes('斷電'))); await press('.guide', '接著印'); await zz(200); await press('#dlg', '接著印'); ok('恢復列印：準備中可以停止', await until(async () => (await say()).includes('停止，不要接著印'), 4000)); await shot('5-recover'); await press('.guide', '停止，不要接著印'); ok('恢復列印：已停止', await until(() => ev(`return !S.st.recover&&S.st.job==='idle'`)));
await sim('plr'); await ev(`document.querySelector('[data-t=job]').click()`); ok('斷電續印提示', await until(async () => (await say()).includes('斷電'))); await shot('5-plr'); await press('.guide', '放棄上次的列印'); ok('放棄斷電列印', await until(async () => !(await say())));
}
const toasts = await ev('return bad'); ok('沒有錯誤提示' + (toasts.length ? '：' + toasts.join(' | ') : ''), !toasts.length);
ok('沒有主控台錯誤' + (errs.length ? '：' + errs.join(' | ').slice(0, 600) : ''), !errs.length);
pr.kill(); process.exit(bad ? 1 : 0);
