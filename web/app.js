'use strict';
// 介面用中文寫；語言是英文時用 en.js 的字典換掉。檔名等使用者的文字用 raw() 包起來，不會被翻譯
const store = { get(k) { try { return localStorage.getItem(k); } catch (e) { return null; } }, set(k, v) { try { localStorage.setItem(k, v); } catch (e) { } } };
const LANG = (() => { const q = new URLSearchParams(location.search).get('lang'); if (q === 'zh' || q === 'en') store.set('lang', q); const v = store.get('lang'); return v === 'zh' || v === 'en' ? v : /^zh/i.test(navigator.language) ? 'zh' : 'en'; })();
document.documentElement.lang = LANG === 'en' ? 'en' : 'zh-Hant';
const tr = LANG === 'en' ? translate : s => s, raw = s => document.createTextNode(s), join = (...a) => raw(a.filter(Boolean).map(x => x.nodeType ? x.textContent : tr(x)).join(LANG === 'en' ? ', ' : '，'));
function put(e, s, own) { if (e._t !== s) { e._t = s; e.textContent = own ? s : tr(s); } }        // 一樣的內容不重寫，讀字的軟體才不會一直重念
function langPick(then) { const l = h('select', { 'aria-label': 'Language', onchange: async () => { store.set('lang', l.value); if (then) await then(l.value); location.replace(location.pathname); } }, h('option', { value: 'en' }, 'English'), h('option', { value: 'zh' }, raw('繁體中文'))); l.value = LANG; return l; }
const $ = s => document.querySelector(s), NS = 'http://www.w3.org/2000/svg';
// 建立元素；文字一律用 textContent，不會執行檔名裡的 HTML
function h(tag, a = {}, ...kids) {
  const svg = tag.startsWith('s:'), e = svg ? document.createElementNS(NS, tag.slice(2)) : document.createElement(tag);
  for (const [k, v] of Object.entries(a || {})) {
    if (v == null || v === false) continue;
    if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else if (k === 'value') e.value = v;
    else e.setAttribute(k, v === true ? '' : /^(aria-label|placeholder|alt|title)$/.test(k) ? tr(v) : v);
  }
  for (const c of kids.flat()) if (c != null && c !== false) e.append(c.nodeType ? c : document.createTextNode(typeof c === 'string' ? tr(c) : c));
  return e;
}
const S = { st: null, meta: null, metaKey: '', temps: [], sel: new Set(), tab: 'job', lost: 0, up: null, files: null, step: 10, seq: 0, log: [], name: 'PrintFerry', set: null, camera: '' };

async function api(path, body, opt = {}) {
  let r;
  try {
    r = await fetch('/api/' + path, body === undefined ? { cache: 'no-store', signal: opt.signal } : { method: 'POST', headers: { 'X-XLB': '1', 'Content-Type': 'application/json' }, body: body === null ? undefined : JSON.stringify(body) });
  } catch (e) { throw Object.assign(new Error('連不到 PrintFerry'), { offline: true }); }
  const j = await r.json().catch(() => ({}));
  if (r.status === 401 && path !== 'login') { stopPoll(); gateLogin(); throw Object.assign(new Error('請先登入'), { quiet: true }); }
  if (!r.ok) throw Object.assign(new Error(j.msg || '操作沒有成功'), { unsaved: j.unsaved });
  return j;
}
function toast(msg, bad) { const t = h('div', { class: 'toast' + (bad ? ' err' : '') }, msg); $('#toasts').append(t); while ($('#toasts').children.length > 3) $('#toasts').firstChild.remove(); setTimeout(() => t.remove(), bad ? 7000 : 3500); }
async function act(op, args = {}, btn) {
  if (btn) btn.disabled = true;
  // 帶上畫面目前看到的那一次列印或校正；開過確認視窗的要在開啟之前就記下來
  const st = S.st || {}, bed = /^(zcal|tram)_/.test(op) && !op.endsWith('_start');
  args = { ...(st.job_id && { job: st.job_id }), ...(bed && st.bed && { gen: st.bed.gen, rev: st.bed.rev }), ...args };
  if (bed) { S.moving = true; refresh(); }
  try { const r = op === 'stop' || op === 'estop' ? await api(op + (args.job ? '?job=' + args.job : ''), null) : await api('cmd', { op, ...args }); if (r.msg) toast(r.msg); if (bed) await fresh(); else poll(); return r; }
  catch (e) { if (!e.quiet) toast(e.message, true); if (bed) await fresh(); }
  finally { if (bed) S.moving = false; if (btn) { btn.disabled = false; refresh(); } }
}
function ask(title, text, yes, cls = 'danger') {
  return new Promise(res => {
    const d = $('#dlg'); let ans = false;
    const go = h('button', { class: 'btn ' + cls, onclick: () => { ans = true; d.close(); } }, yes);
    d.replaceChildren(h('h2', { id: 'dlg-t' }, title), h('p', {}, text), h('div', { class: 'row' }, h('button', { class: 'btn', onclick: () => d.close() }, '返回'), go));
    d.onclose = () => res(ans); d.showModal(); go.focus();
  });
}
const mins = m => { m = Math.max(0, Math.round(m)); const H = Math.floor(m / 60); return H ? `${H} 小時 ${m % 60} 分` : `${m} 分`; };
const mb = b => b > 1048576 ? (b / 1048576).toFixed(1) + ' MB' : Math.ceil(b / 1024) + ' KB';
const base = n => { n = n || ''; const f = n.replace(/\.(gcode|gco|g)$/i, ''); return f === n && /^(讀取檔名中|SD 卡測試|共振補償測試塔|線性擠出測試線)$/.test(n) ? tr(n) : f; };       // 使用者的檔案都有副檔名；沒有的才是板子自己取的名字，要翻譯
const MATS = { PLA: { nozzle: 210, bed: 55, fan: 100 }, PETG: { nozzle: 235, bed: 75, fan: 40 }, TPU: { nozzle: 225, bed: 45, fan: 60 } };
const locked = s => !!(s && (s.off_wait || s.unsure));      // 等插座斷電，或還不知道有沒有列印
const idleNow = () => !!(!locked(S.st) && S.st && S.st.ready && !S.st.halted && S.st.job === 'idle' && !S.up && !S.st.upload && !S.st.filament && !S.st.bed && !S.st.plr);
const money = v => (S.st && S.st.cur || S.cur || '$') + v.toFixed(v < 10 ? 2 : v < 100 ? 1 : 0), kind = s => (/^[a-z]*/i.exec(s || '')[0]).toUpperCase();
const spoolName = s => s.name || s.material || tr('沒有名字的線材');
const costOf = (g, sec, p) => { const s = S.st || {}, c = (p ? p.paid : 0) + (s.spool ? Math.max(0, g - (p ? p.charged : 0)) * s.spool.price / 1000 : 0) + sec / 3600 * (s.elec || 0); return c > 0 ? c : 0; };      // 估算；0 = 還沒設定價錢。p：正在印的這一次，換捲之前的照當時的價錢算
function formDlg(title, kids, yes) {
  return new Promise(res => {
    const d = $('#dlg'); let ans = false;
    d.replaceChildren(h('form', { method: 'dialog', onsubmit: () => { ans = true; } }, h('h2', { id: 'dlg-t' }, title), ...kids, h('div', { class: 'row' }, h('button', { class: 'btn', type: 'button', onclick: () => d.close() }, '返回'), h('button', { class: 'btn main' }, yes))));
    d.onclose = () => res(ans); d.showModal();
  });
}
// 從檔案清單、紀錄或佇列開始列印；大小要和當時的一樣，印表機才會開始
async function startFile(f, btn, queued) {
  let cost = '';
  const warn = []; try { const m = await api(`meta?file=${encodeURIComponent(f.file)}&size=${f.size}`); if (!m.fits) warn.push(`注意：這個檔案的範圍超出 ${area().join(' × ')} mm 的床面，可能是給別台印表機用的。`); const g = m.grams || m.mm * .00298, sp = S.st && S.st.spool, a = kind(m.material), b = kind(sp && sp.material); if (sp && g > sp.left) warn.push(`線材可能不夠：要用約 ${Math.ceil(g)} g，這捲大約只剩 ${Math.round(sp.left)} g。`); if (a && b && a !== b) warn.push(`線材種類不同：檔案是用「${m.material}」切片的，使用中的是「${sp.material}」。`); const c = costOf(g, m.est); if (c) cost = `估計花費 ${money(c)}。`; } catch (e) { if (e.quiet) return; }
  if (await ask('開始列印？', [...warn.flatMap(w => [h('b', {}, w), h('br')]), raw(base(f.name)), h('br'), cost, cost && h('br'), '會印卡片裡目前的這個檔案，請確認床面已清空。'], queued ? '床面已清空，開始列印' : '開始列印', 'main') && await (queued ? act('queue_start', { id: f.id, file: f.file, size: f.size }, btn) : act('start', { file: f.file, size: f.size }, btn))) go('job');
}
const active = () => S.st && (S.st.job === 'printing' || S.st.job === 'paused');

// ---------------------------------------------------------------- 輪詢
let timer = 0, busyPoll = false, uiReady = false;
function stopPoll() { clearInterval(timer); timer = 0; uiReady = false; }
async function poll() {
  if (busyPoll || !uiReady) return; busyPoll = true;
  try {
    const ctl = new AbortController(), to = setTimeout(() => ctl.abort(), 5000);
    const s = await api('state', undefined, { signal: ctl.signal }).finally(() => clearTimeout(to));
    S.st = s; S.lost = 0;
    if (s.temp) { S.temps.push([s.temp.nozzle, s.temp.nozzle_set, s.temp.bed, s.temp.bed_set]); if (S.temps.length > 900) S.temps.shift(); }
    const key = s.print && s.print.has_meta ? s.print.file + s.print.size + '#' + s.job_id : '';
    // 換了一次列印：先清掉舊的零件圖和選取，再讀新的；讀不到或不是這一次的就不顯示。
    // 新狀態和畫面要一起換，不能在等資料時讓舊畫面的按鈕動到新的列印
    const swap = key !== S.metaKey; if (swap) { S.meta = null; S.metaKey = ''; S.sel.clear(); }
    if (uiReady) refresh();
    if (swap) { if (key) { const m = await api('job/meta'); if (m && m.job === (s.job_id || 0)) { S.meta = m; S.metaKey = key; } } }
    if (S.tab === 'control') { const l = await api('log?since=' + S.seq); if (l.length) { S.seq = l[l.length - 1].n; S.log.push(...l); S.log.splice(0, S.log.length - 300); drawLog(); } }
  } catch (e) { if (!e.quiet) S.lost++; }
  busyPoll = false;
  if (uiReady) refresh();
}
async function fresh() { while (busyPoll) await new Promise(r => setTimeout(r, 40)); await poll(); }
document.addEventListener('visibilitychange', () => { if (!document.hidden) poll(); });

// ---------------------------------------------------------------- 登入與第一次設定
function gate(...kids) { $('#app').replaceChildren(h('div', { class: 'gate' }, ...kids)); }
function gateLogin() {
  const pw = h('input', { type: 'password', id: 'pw', autocomplete: 'current-password', required: true }), b = h('button', { class: 'btn main' }, '登入');
  gate(h('h1', {}, raw(S.name)), h('form', { onsubmit: async e => {
    e.preventDefault(); b.disabled = true;
    try { await api('login', { password: pw.value }); start(); } catch (x) { toast(x.message, true); b.disabled = false; pw.select(); }
  } }, h('input', { type: 'text', autocomplete: 'username', value: 'admin', hidden: true }), h('label', { for: 'pw' }, '管理密碼'), pw, b), h('div', { class: 'lang' }, langPick()));
  pw.focus();
}
function wifiPicker() {
  const list = h('datalist', { id: 'ssids' }), ssid = h('input', { id: 'ssid', list: 'ssids', required: true, maxlength: 32, autocomplete: 'off', autocapitalize: 'none' });
  const note = h('p', { class: 'hint' }, '正在尋找附近的 WiFi…');
  const scan = async () => { try { const r = await api('wifi/scan'); list.replaceChildren(...r.map(x => h('option', { value: x.ssid }))); put(note, r.length ? `找到 ${r.length} 個 WiFi，點欄位選擇，或直接輸入` : '沒有找到，請直接輸入名稱'); } catch (e) { put(note, '請直接輸入 WiFi 名稱'); } };
  return { ssid, list, note, scan };
}
function gateSetup() {
  const w = wifiPicker(), wp = h('input', { id: 'wp', type: 'password', maxlength: 63, autocomplete: 'off' }), pw = h('input', { id: 'np', type: 'password', minlength: 8, maxlength: 64, required: true, autocomplete: 'new-password' });
  const b = h('button', { class: 'btn main' }, '完成設定');
  gate(h('div', { class: 'lang' }, langPick()), h('h1', {}, '把印表機連上 WiFi'), h('p', { class: 'dim' }, '只支援 2.4 GHz 的 WiFi。這些資料只存在這塊板子裡。'),
    h('form', { onsubmit: async e => {
      e.preventDefault(); b.disabled = true;
      try {
        const r = await api('setup', { ssid: w.ssid.value, wifi_pass: wp.value, password: pw.value, lang: LANG });
        gate(h('h1', {}, '設定完成'), r.unsaved && h('p', { class: 'bad' }, '有些列印紀錄沒有存成功。'), h('p', {}, '板子正在重新啟動。請把手機或電腦連回家裡的 WiFi，再打開：'), h('p', { class: 'key', style: 'margin:16px 0' }, 'http://printferry.local'),
          h('p', {}, '在 OrcaSlicer 新增印表機連線時，類型選 OctoPrint，API 金鑰填：'), h('p', { class: 'key', style: 'margin:16px 0' }, r.api_key), h('p', { class: 'hint' }, '之後在「設定」頁也看得到這組金鑰。'));
      } catch (x) { toast(x.message, true); b.disabled = false; }
    } }, h('label', { for: 'ssid' }, 'WiFi 名稱'), w.ssid, w.list, w.note, h('label', { for: 'wp' }, 'WiFi 密碼'), wp,
      h('label', { for: 'np' }, '設一組管理密碼'), pw, h('p', { class: 'hint' }, '至少 8 個字元。之後打開這個網頁要用，才不會讓別人控制你的印表機。'), b));
  w.scan();
}

// ---------------------------------------------------------------- 外框
const TABS = [['job', '列印'], ['files', '檔案'], ['control', '控制'], ['calib', '校正'], ['history', '紀錄'], ['settings', '設定']];
const V = {};
function shell() {
  const nav = h('nav', { class: 'nav', 'aria-label': '主選單' }, TABS.map(([k, n]) => h('button', { 'data-t': k, onclick: () => go(k) }, n)));
  V.banner = h('div', { hidden: true, role: 'alert' });
  V.estop = h('button', { class: 'btn stop estop', onclick: async () => { if (await ask('緊急停止印表機？', '會關掉加熱和馬達，這次列印無法繼續。之後要把印表機關機再開機。網頁要經過 WiFi 才送得到；人在旁邊時，直接關電源最快。', '緊急停止')) act('estop'); } }, '緊急停止');
  V.main = h('main'); V.guide = h('section', { class: 'guide', hidden: true, 'aria-live': 'polite', 'aria-label': '需要你處理的事' }); V.brand = h('div', { class: 'brand' }, raw(S.name));
  $('#app').replaceChildren(V.banner, h('header', { class: 'top' }, V.brand, nav, V.estop), V.guide, V.main);
}

// 換線步驟與斷電續印：不管在哪一頁都會出現在最上面
function drawGuide() {
  const s = S.st, f = s && s.filament, g = V.guide, rec = !!(s && s.recover), calm = !!(s && s.job === 'idle' && !f && !rec && !s.plr), wz = calm && s.wiz && s.wiz.state === 'choose' && S.tab !== 'calib', off = calm && !wz && s.off_in != null && (s.off_in < 0 ? -1 : Math.ceil(s.off_in / 60)), held = (s && s.off_wait) || 0, odd = !!(s && s.unsure), k = JSON.stringify([held, odd, f || (s && s.plr && s.job === 'idle'), s && s.job, s && s.sess, s && s.job_id, rec, rec && s.job_id, wz, off]);
  if (g.dataset.k === k) return; g.dataset.k = k;
  g.hidden = !(held || odd || f || rec || wz || off !== false || (s && s.plr && s.job === 'idle')); if (g.hidden) return g.replaceChildren();
  const B = (n, op, a, c = '') => h('button', { class: 'btn ' + c, onclick: e => act(op, a, e.currentTarget) }, n);
  if (held) return g.replaceChildren(h('div', {}, h('h2', {}, held > 1 ? '插座沒有斷電' : '正在等插座關閉電源'), h('p', {}, held > 1 ? '已要求插座關閉電源，但印表機還有電。請檢查插座和網址。印表機已停機，可以直接關掉它的電源。' : '印表機已停機，斷電前不能開始列印。'), h('div', { class: 'row' }, B(held > 1 ? '知道了' : '不等了', 'off_release', {}))));
  if (odd) return g.replaceChildren(h('div', {}, h('h2', {}, '請看一下印表機'), h('p', {}, '印表機裡有一個檔案還開著，可能是暫停中的列印。是的話，請在印表機螢幕上繼續或停止。'), h('div', { class: 'row' }, h('button', { class: 'btn', onclick: async e => { const b = e.currentTarget; if (await ask('確定沒有暫停中的列印？', '床面上如果有印到一半的東西，請先在印表機螢幕上處理。', '沒有在列印', 'main')) act('still_idle', {}, b); } }, '沒有在列印'))));
  if (wz) return g.replaceChildren(h('div', {}, h('h2', {}, '測試件印完了'), h('p', {}, '看看哪一段最漂亮，選了才會存進印表機。'), h('div', { class: 'row' }, h('button', { class: 'btn main', onclick: () => go('calib') }, '去選結果'))));
  if (off !== false) return g.replaceChildren(h('div', {}, h('h2', {}, off < 0 ? '降溫後會關掉插座' : `${off} 分鐘後關掉插座`), h('p', {}, '開始列印或操作印表機就會重新計時。'), h('div', { class: 'row' }, B('這次不要關', 'off_cancel', {}))));
  if (rec && !f) return g.replaceChildren(h('div', {}, h('h2', {}, '正在準備接著印'), h('p', {}, '印表機正在加熱並讓 X、Y 歸零，完成後會回到上次中斷的地方。'), h('div', { class: 'row' }, B('停止，不要接著印', 'stop', { job: s.job_id }, 'stop'))));
  if (!f) return g.replaceChildren(h('div', {}, h('h2', {}, '上次的列印因為斷電沒印完'), h('p', {}, '床面上的半成品還在原位、沒有鬆脫，才能接著印。印表機會先加熱並讓 X、Y 歸零。'), h('div', { class: 'row' },
    h('button', { class: 'btn main', onclick: async e => { const b = e.currentTarget; if (await ask('接著上次的地方繼續印？', '請確認半成品沒有移動，噴頭附近也沒有東西擋住。', '接著印', 'main')) act('plr_resume', {}, b); } }, '接著印'), B('放棄上次的列印', 'plr_cancel', {}))));
  const who = { sess: s.sess, ...(s.job_id && { job: s.job_id }) };
  const T = {
    unload: ['正在退出舊線材', '等線材退出來之後再拿掉。'], heat: ['噴頭已經降溫', '放了一段時間，為了安全先關掉加熱。加熱好才能插新線材。'], heating: ['正在加熱噴頭', '熱了之後會請你插入線材。'],
    insert: ['插入新線材', '把線材推進擠出機，一直推到底，再按下面的按鈕。噴頭很燙，請小心。'], feed: [f.load ? '正在加熱並擠出線材' : '正在擠出新線材', '看看噴頭有沒有順利出料。'],
    ask: ['出料的顏色乾淨了嗎？', f.empty ? '線材感測器還是偵測不到線材。確定有出料的話可以繼續，這次會先關閉斷料偵測。' : '還混著舊顏色就再擠一點，並把噴頭下面的料清掉。'], resume: [f.load ? '正在完成' : '正在回到原位', '']
  }[f.step], at = { unload: 0, heat: 1, heating: 1, insert: 1, feed: 2, ask: 2, resume: 3 }[f.step], steps = f.load ? ['加熱', '插入線材', '擠出', '完成'] : S.st.job === 'idle' ? null : ['退出舊線材', '插入新線材', '擠出', '繼續列印'];
  g.replaceChildren(h('div', {}, f.runout && h('p', { class: 'why' }, '線材用完了，列印已暫停'), steps && h('ol', { class: 'steps' }, steps.map((n, i) => h('li', { class: i < at ? 'past' : '', 'aria-current': i === at ? 'step' : null }, n))),
    h('h2', {}, T[0]), T[1] && h('p', {}, T[1]), h('div', { class: 'row' }, ...({
      heat: [B('加熱噴頭', 'fil_answer', { step: 'heat', prompt: f.prompt, ask: f.ask, ...who }, 'main')], insert: [B('已插好，開始擠出', 'fil_answer', { step: 'insert', prompt: f.prompt, ask: f.ask, ...who }, 'main')],
      ask: [B('再擠一點', 'fil_answer', { step: 'ask', more: true, prompt: f.prompt, ask: f.ask, ...who }), B(f.empty ? '關閉斷料偵測並繼續' : f.load ? '完成' : '繼續列印', 'fil_answer', { step: 'ask', more: false, prompt: f.prompt, ask: f.ask, ...who }, 'main')]
    }[f.step] || []))));
}
function go(t) {
  S.tab = t; document.querySelectorAll('.nav button').forEach(b => b.dataset.t === t ? b.setAttribute('aria-current', 'page') : b.removeAttribute('aria-current'));
  V.main.replaceChildren(); ({ job: pageJob, files: pageFiles, control: pageControl, calib: pageCalib, history: pageHistory, settings: pageSettings })[t](); refresh(); scrollTo(0, 0);
}
function refresh() {
  const s = S.st, b = V.banner; let m = '', info = false;
  if (S.lost > 3) m = active() ? '連不到 PrintFerry，正在重試。列印不受影響，印表機會自己讀 SD 卡印完。' : '連不到 PrintFerry，正在重試。';
  else if (s && !s.connected) m = '沒有偵測到印表機。請檢查 USB 線，並確認印表機已開機。';
  else if (s && s.halted && !s.off_wait) m = '印表機已停機' + (s.error ? `：${s.error}` : '') + '。請把印表機關機再開機。';
  else if (s && s.job !== 'paused' && !s.filament && s.busy === '等待你在印表機上確認') { m = '印表機在等你確認，請看印表機螢幕。'; info = true; }
  b.hidden = !m; b.className = 'banner' + (info ? ' info' : ''); put(b, m);
  drawGuide();
  if (s) V.estop.disabled = !s.connected || s.halted;
  document.title = active() && s.print ? `${Math.floor(s.print.progress * 100)}% ${S.name}` : S.name;
  if (V.update) V.update();
}

// ---------------------------------------------------------------- 列印頁
// 畫面固定用 125 格寬來畫，不同大小的床面按比例縮放，線條和文字才不會忽大忽小
const area = () => (S.st && S.st.area) || [220, 220], unit = () => 125 / Math.max(...area());
function plate() {
  const g = h('s:g'), bed = h('s:g'), svg = h('s:svg', { class: 'plate', viewBox: '-9 -7 136 134', role: 'group', 'aria-label': '列印床俯視圖' });
  const pat = h('s:pattern', { id: 'hatch', width: 3, height: 3, patternUnits: 'userSpaceOnUse', patternTransform: 'rotate(45)' }, h('s:rect', { width: 3, height: 3, fill: '#4B5B61' }), h('s:rect', { width: 1.1, height: 3, fill: '#74868C' }));
  svg.append(h('s:defs', {}, pat), bed, g); let k = '';
  return { svg, g, size() {
    const [X, Y] = area(), key = X + 'x' + Y; if (key === k) return; k = key; bed.replaceChildren(); g.dataset.k = '';
    const u = unit(), W = X * u, H = Y * u, max = Math.max(X, Y), big = max <= 150 ? 25 : max <= 320 ? 50 : 100, small = big / 5;
    svg.setAttribute('viewBox', `-9 -7 ${W + 11} ${H + 9}`);
    bed.append(h('s:rect', { class: 'bed', width: W, height: H, rx: 1.5 }));
    for (const [n, L, v] of [[X, W, true], [Y, H, false]]) for (let i = 0; i <= n + .01; i += small) {
      const p = v ? i * u : H - i * u, major = i % big === 0, t = major ? 3.2 : 1.6;
      bed.append(v ? h('s:line', { class: 'tick', x1: p, x2: p, y1: -1, y2: -1 - t }) : h('s:line', { class: 'tick', y1: p, y2: p, x1: -1, x2: -1 - t }));
      if (!major || !i || i > n - small) continue;
      bed.append(v ? h('s:line', { class: 'grid', x1: p, x2: p, y1: 0, y2: H }) : h('s:line', { class: 'grid', y1: p, y2: p, x1: 0, x2: W }), v ? h('s:text', { class: 'tnum', x: p + .8, y: -3.2 }, i) : h('s:text', { class: 'tnum', x: -8.6, y: p - .8 }, i));
    }
  } };
}
const NOLABEL = '這個檔案不能單獨停止零件。在 OrcaSlicer 的「其他」打開「物件排除」，再重新切片一次就可以。';
function drawParts(g) {
  const o = S.meta ? S.meta.objects : [], pr = S.st && S.st.print, off = new Set(pr ? pr.cancelled : []);
  const key = S.metaKey + '|' + [...off] + '|' + [...S.sel] + '|' + (pr ? pr.object : '') + S.st?.job;
  if (g.dataset.k === key) return;
  const mine = S.metaKey, focus = document.activeElement?.dataset?.i; g.dataset.k = key; g.replaceChildren();
  o.forEach((p, i) => {
    if (p.hull.length < 3) return;
    const u = unit(), H = area()[1], q = p.hull.map(([x, y]) => [x * u, (H - y) * u]), pts = q.map(([x, y]) => `${x.toFixed(2)},${y.toFixed(2)}`).join(' ');
    const xs = q.map(v => v[0]), ys = q.map(v => v[1]), cx = (Math.min(...xs) + Math.max(...xs)) / 2, cy = (Math.min(...ys) + Math.max(...ys)) / 2;
    const isOff = off.has(i), now = pr && pr.object === i && !isOff && S.st.job === 'printing', sel = S.sel.has(i), one = o.length === 1;
    const pick = () => { if (S.metaKey !== mine) return; if (!p.can) return toast(S.meta.comments ? NOLABEL : '印表機最多只能單獨停止前 32 個零件', true); sel ? S.sel.delete(i) : S.sel.add(i); refresh(); };
    const e = h('s:g', { class: `part${isOff ? ' off' : ''}${now ? ' now' : ''}${sel ? ' sel' : ''}${p.can ? '' : ' fixed'}`, role: 'checkbox', tabindex: 0, 'data-i': i, 'aria-checked': String(sel), 'aria-label': `第 ${i + 1} 個零件${p.name ? '，' + p.name : ''}${isOff ? '，已停止' : now ? '，正在印' : ''}`, onclick: pick, onkeydown: k => { if (k.key === ' ' || k.key === 'Enter') { k.preventDefault(); pick(); } } },
      h('s:polygon', { class: 'face', points: pts }), now && h('s:polygon', { class: 'ring', points: pts }), !one && h('s:text', { x: cx, y: cy }, i + 1));
    g.append(e);
  });
  if (focus != null) g.querySelector(`[data-i="${focus}"]`)?.focus();
}
function ruler() {
  const svg = h('s:svg', { role: 'progressbar', 'aria-label': '列印進度', 'aria-valuemin': 0, 'aria-valuemax': 100 });
  let k = '';
  return { svg, set(p, text, end) {
    const W = Math.round(svg.clientWidth || 600), n = `${W}|${p.toFixed(4)}|${text}|${end}`; if (n === k) return; k = n;
    svg.setAttribute('aria-valuenow', Math.floor(p * 100)); svg.replaceChildren();
    const x = Math.min(W, Math.max(0, W * p)), kids = [h('s:rect', { class: 'body', x: .5, y: 26.5, width: W - 1, height: 40, rx: 3 }), h('s:rect', { class: 'fill', x: 1, y: 27, width: Math.max(0, x - 1), height: 39, rx: 2.5 })];
    const N = W < 480 ? 50 : 100;
    for (let i = 1; i < N; i++) { const big = i % (N / 10) === 0, mid = i % (N / 20) === 0; kids.push(h('s:line', { class: 't' + (big ? ' big' : ''), x1: W * i / N, x2: W * i / N, y1: 27, y2: big ? 47 : mid ? 40 : 34 })); }
    const right = x > W * .72;
    kids.push(h('s:line', { class: 'cur', x1: x, x2: x, y1: 14, y2: 70 }), h('s:text', { x: right ? x - 8 : x + 8, y: 18, 'text-anchor': right ? 'end' : 'start' }, text));
    if (end && !right) kids.push(h('s:text', { x: W, y: 18, 'text-anchor': 'end', style: 'fill:var(--dim)' }, end));
    svg.append(...kids);
  } };
}
function chart() {
  const svg = h('s:svg', { class: 'chart', role: 'img', 'aria-label': '噴頭與熱床溫度曲線' });
  return { svg, draw() {
    const W = svg.clientWidth || 500, H = 130, d = S.temps, L = 34; svg.replaceChildren(); if (d.length < 2) return;
    const top = Math.max(60, Math.ceil(Math.max(...d.map(p => Math.max(p[0], p[1], p[2], p[3]))) / 50) * 50), y = v => H - 8 - v / top * (H - 20), x = i => L + (W - L - 2) * i / (d.length - 1);
    for (const v of [0, top / 2, top]) svg.append(h('s:line', { class: 'ax', x1: L, x2: W, y1: y(v), y2: y(v) }), h('s:text', { x: 0, y: y(v) + 4 }, Math.round(v) + '°'));
    const step = Math.max(1, Math.floor(d.length / 300)), line = c => d.reduce((a, p, i) => i % step && i !== d.length - 1 ? a : a + `${a ? 'L' : 'M'}${x(i).toFixed(1)} ${y(p[c]).toFixed(1)}`, '');
    svg.append(h('s:path', { class: 'set', d: line(1), stroke: 'var(--red)' }), h('s:path', { class: 'set', d: line(3), stroke: 'var(--bed)' }), h('s:path', { d: line(0), stroke: 'var(--red)' }), h('s:path', { d: line(2), stroke: 'var(--bed)' }));
  } };
}
function tempsBlock(cls = '') {
  const n = h('b'), b = h('b'), ns = h('span', { class: 'dim num' }), bs = h('span', { class: 'dim num' }), c = chart();
  const el = h('section', { class: 'temps ' + cls, 'aria-label': '溫度' }, h('div', { class: 'tline' }, h('div', {}, h('i', { style: 'background:var(--red)' }), '噴頭', n, ns), h('div', {}, h('i', { style: 'background:var(--bed)' }), '熱床', b, bs)), c.svg);
  return { el, update() {
    const t = S.st && S.st.temp; n.textContent = t ? Math.round(t.nozzle) + '°' : '–'; b.textContent = t ? Math.round(t.bed) + '°' : '–';
    put(ns, t && t.nozzle_set ? `目標 ${t.nozzle_set}°` : '沒有加熱'); put(bs, t && t.bed_set ? `目標 ${t.bed_set}°` : '沒有加熱');
    if (el.offsetParent) c.draw();
  } };
}
function sentence() {
  const s = S.st; if (!s) return '讀取中…';
  if (S.up || s.upload) return '正在把檔案寫進印表機的 SD 卡';
  if (!s.connected) return '等待印表機連線'; if (s.halted) return s.off_wait ? '等插座斷電，先不能列印' : '印表機已停機'; if (!s.ready) return '正在和印表機連線';
  if (s.filament && active()) return s.filament.runout ? '線材用完了，等你換線' : '正在換線';
  if (s.job === 'paused') return '列印已暫停';
  if (s.pid && s.pid.state === 'running') return '正在校正噴頭溫度';
  if (s.job === 'printing') {
    const p = s.print, t = s.temp; if (!p) return '正在列印';
    if (p.layer === 0 && t && t.nozzle_set && t.nozzle < t.nozzle_set - 3) return '正在加熱噴頭'; if (p.layer === 0 && t && t.bed_set && t.bed < t.bed_set - 2) return '正在加熱熱床';
    if (p.remaining_min < 0) return '正在列印'; const e = new Date(Date.now() + p.remaining_min * 6e4), day = e.toDateString() !== new Date().toDateString();
    return `還要 ${mins(p.remaining_min)}，${day ? `${e.getMonth() + 1} 月 ${e.getDate()} 日 ` : ''}${String(e.getHours()).padStart(2, '0')}:${String(e.getMinutes()).padStart(2, '0')} 印完`;
  }
  if (locked(s)) return s.off_wait ? '等插座斷電，先不能列印' : '等你確認印表機的狀態';
  return '可以開始列印';
}
function dropTarget(el) {
  const on = e => { e.preventDefault(); el.classList.add('drag'); }, off = () => el.classList.remove('drag');
  el.addEventListener('dragover', on); el.addEventListener('dragleave', off); el.addEventListener('drop', e => { e.preventDefault(); off(); if (e.dataTransfer.files[0]) chooseUpload(e.dataTransfer.files[0]); });
}
function filePick() { const i = h('input', { type: 'file', accept: '.gcode,.gco,.g', onchange: () => i.files[0] && chooseUpload(i.files[0]) }); i.click(); }

function pageJob() {
  const P = plate(), R = ruler(), T = tempsBlock(), T2 = tempsBlock('mob');
  const say = h('h1', { class: 'say' }), fname = h('p', { class: 'fname dim' }), facts = h('div', { class: 'facts' }), rul = h('div', { class: 'ruler' }, R.svg);
  const pause = h('button', { class: 'btn main', onclick: () => act(S.st.job === 'paused' ? 'resume' : 'pause', { job: S.st.job_id }, pause) }), stop = h('button', { class: 'btn stop', onclick: async () => { const job = S.st.job_id; if (await ask('停止整個列印？', '會關掉加熱並結束這次列印，不能從中間繼續。只想放棄其中一個零件的話，請在床面圖上點它。', '停止列印')) act('stop', { job }); } }, '停止整個列印');
  const swap = h('button', { class: 'btn', onclick: async () => { const job = S.st.job_id; if (await ask('現在換線？', '印表機會停車並退出線材，請到印表機旁邊完成後面的步驟。', '開始換線', 'main')) act('fil_change', { job }, swap); } }, '換線');
  const lastP = h('p'), again = h('button', { class: 'btn', onclick: () => startFile(S.st.last, again) }, '再印一次'), last = h('div', { class: 'last', hidden: true }, lastP, again);
  const nextP = h('p'), nextB = h('button', { class: 'btn main', onclick: () => startFile(S.st.queue.next, nextB, true) }, '清空床面後開始'), next = h('div', { class: 'last', hidden: true }, nextP, nextB);
  const dueP = h('p'), due = h('div', { class: 'last', hidden: true }, dueP, h('button', { class: 'btn', onclick: () => go('history') }, '去看保養'));
  const acts = h('div', { class: 'acts' }, pause, swap, stop), pick = h('div', { class: 'pick' }), msg = h('div', { class: 'plate-msg' }); dropTarget(msg);
  const cam = c => { const i = h('img', { class: 'cam' + c, alt: '攝影機畫面', src: S.camera }); i.onerror = () => { i.hidden = true; }; return i; };
  V.main.append(h('div', { class: 'job' }, h('section', { class: 'bench', 'aria-label': '零件' }, P.svg, msg, pick), h('section', { class: 'info' }, say, fname, last, next, due, rul, facts, acts, T.el, S.camera && cam('')), h('div', { class: 'job-more' }, T2.el, S.camera && cam(' mob'))));
  let mk = '', pk = '';
  V.update = () => {
    const s = S.st, on = active(), p = s && s.print, u = S.up || (s && s.upload); const left = on && p && S.meta && S.meta.objects.length ? S.meta.objects.length - p.cancelled.length : -1; put(say, left === 0 ? '所有零件都已停止，可以結束列印了' : sentence());
    rul.hidden = facts.hidden = !(on || u); acts.hidden = !on; pause.hidden = !!(s && s.filament); swap.hidden = !(s && s.job === 'printing' && !s.filament && !s.std);
    put(fname, u ? base(u.name) : p ? base(p.name || '讀取檔名中') + (s.job === 'paused' && !s.filament && !s.std ? (LANG === 'en' ? '. ' : '。') + tr('暫停 45 秒後噴頭會降溫，按「繼續列印」會先重新加熱。') : '') : s && s.ready ? '在 OrcaSlicer 按「列印」，或把 G-code 檔案拖到床面上。' : '', !!(u || p));
    const L = !on && !u && s && s.ready && s.last; last.hidden = !L;
    if (L) { const t = `上次的「${base(L.name) || '未知檔案'}」${L.ok ? `印完了，花了 ${mins(L.secs / 60)}` : `沒有印完：${L.why || '原因不明'}`}`; put(lastP, t); again.hidden = !L.file || !L.size; again.disabled = !idleNow(); }
    const Q = !on && !u && s && s.ready && s.queue && s.queue.next, D = !on && !u && s && s.ready && s.due; next.hidden = !Q; due.hidden = !D;
    if (Q) { put(nextP, Q.file ? `下一個：「${base(Q.name)}」${s.queue.n > 1 ? `，後面還有 ${s.queue.n - 1} 個` : ''}` : `佇列的下一個檔案已經換過或刪除：「${base(Q.name)}」。請到「檔案」頁移除。`); nextB.hidden = !Q.file; nextB.disabled = !idleNow(); }
    if (D) put(dueP, `該保養了：${D.map(k => tr(SVC[k])).join(LANG === 'en' ? ', ' : '、')}`);
    if (u) { const q = u.total ? Math.min(1, u.received / u.total) : 0; R.set(q, `${Math.floor(q * 100)}%`, mb(u.total)); facts.replaceChildren(); }
    else if (on && p) {
      R.set(p.progress, `${(p.progress * 100).toFixed(p.progress < .1 ? 1 : 0)}%`, p.layers ? `共 ${p.layers} 層` : '');
      const f = (a, b) => h('div', {}, h('span', {}, a), h('b', {}, b));
      facts.replaceChildren(...[p.layers && f('圖層', `${p.layer} / ${p.layers}`), f('已經印了', mins(p.elapsed / 60)), S.meta && S.meta.grams > 0 && f('線材', `${S.meta.grams.toFixed(1)} g`), S.meta && (c => c > 0 && f('估計花費', money(c)))(costOf(S.meta.grams || S.meta.mm * .00298, S.meta.est, p)), s.short && h('div', { class: 'bad' }, `這捲大約只剩 ${Math.round(s.spool.left)} g，可能不夠`)].filter(Boolean));
      put(pause, s.job === 'paused' ? '繼續列印' : '暫停');
    }
    P.size(); drawParts(P.g);
    const parts = on && S.meta && S.meta.objects.length;
    const k = `${on}|${!!u}|${!!parts}|${s && s.ready}|${s && s.job}|${p && p.has_meta}|${!!S.meta}|${locked(s)}`;
    if (k !== mk) { mk = k; msg.hidden = !!parts; msg.replaceChildren(...(u ? [h('p', {}, s && s.std ? '這台印表機經序列埠收檔，會比較慢。傳完之前請不要拔 SD 卡或關機' : '傳完之前請不要拔 SD 卡或關機')] : on ? [h('p', {}, p && p.has_meta && !S.meta ? '正在讀取零件圖…' : p && p.has_meta ? '這個檔案沒有標示零件' : '沒有這個檔案的零件資料'), h('p', { class: 'dim small' }, '在 OrcaSlicer 的「其他」打開「物件排除」，再從 OrcaSlicer 或這個網頁傳檔，就能在這裡單獨停止零件。')] : [h('button', { class: 'btn main', disabled: !(s && s.ready) || locked(s), onclick: filePick }, '選擇 G-code 檔案')])); }
    const off = new Set(p ? p.cancelled : []), sel = [...S.sel].filter(i => parts && i < parts).sort((a, b) => a - b), a = sel.filter(i => !off.has(i)), z = sel.filter(i => off.has(i)), q = `${parts}|${a}|${z}|${off.size}|${s && s.job_id}`, job = s && s.job_id;
    if (q !== pk) {
      pk = q; const list = v => v.length > 4 ? `${v.length} 個零件` : `第 ${v.map(i => i + 1).join('、')} 個零件`;
      const many = async (v, cancel) => { for (const i of v) if (!await act('object', { index: i, cancel, job })) break; S.sel.clear(); refresh(); };
      pick.replaceChildren(...(!parts ? [] : !sel.length ? [h('p', { class: 'dim' }, S.meta.comments ? NOLABEL : off.size ? `已停止 ${off.size} 個，其他零件繼續印。點零件可以停止或復原。` : '有零件印壞了？點它就能單獨停止，其他的會繼續印。')] :
        [h('p', {}, h('b', {}, `已選 ${list(sel)}`), sel.length === 1 && S.meta.objects[sel[0]].name ? raw((LANG === 'en' ? ' ' : '　') + S.meta.objects[sel[0]].name) : ''), h('div', { class: 'row' }, h('button', { class: 'btn text', onclick: () => { S.sel.clear(); refresh(); } }, '取消選取'),
          z.length > 0 && h('button', { class: 'btn', onclick: () => many(z, false) }, a.length ? `復原${list(z)}` : '復原'),
          a.length > 0 && h('button', { class: 'btn danger', onclick: async () => { if (await ask(`停止${list(a)}？`, '印表機會跳過選取的零件，其他零件繼續印。' + (S.st.std ? '這台印表機不會回報零件狀態，按下後請看一下是否真的跳過。' : '') + '停止後仍可復原，但中間少印的部分補不回來。', '停止零件')) many(a, true); } }, '停止零件'))].filter(Boolean)));
    }
    T.update(); T2.update();
  };
}

// ---------------------------------------------------------------- 傳檔
async function chooseUpload(f) {
  if (!/\.(gcode|gco|g)$/i.test(f.name)) return toast('只能傳 .gcode、.gco 或 .g 檔案', true);
  if (S.up) return toast('正在傳另一個檔案', true); if (active()) return toast('正在列印，等列印結束後再傳', true);
  const d = $('#dlg'); let mode = -1; const b = (n, m, c) => h('button', { class: 'btn ' + c, onclick: () => { mode = m; d.close(); } }, n);
  d.replaceChildren(h('h2', { id: 'dlg-t' }, raw(base(f.name))), h('p', {}, `${mb(f.size)}。列印前請確認床面已清空。同名的舊檔案會被取代。`), h('div', { class: 'row' }, b('返回', -1, ''), b('只傳檔', 0, ''), b('加入佇列', 2, ''), b('傳檔並列印', 1, 'main')));
  d.onclose = () => { if (mode >= 0) upload(f, mode === 1 ? 1 : 0, mode === 2); }; d.showModal();
}
function upload(f, print, queue) {
  const x = new XMLHttpRequest(); S.up = { name: f.name, received: 0, total: f.size }; go('job');
  x.open('POST', `/api/upload?name=${encodeURIComponent(f.name)}&print=${print}`); x.setRequestHeader('X-XLB', '1');
  x.upload.onprogress = e => { if (S.up) { S.up.received = e.loaded; refresh(); } };
  const end = (m, bad) => { S.up = null; S.files = null; toast(m, bad); poll(); };
  x.onload = () => { let j = {}; try { j = JSON.parse(x.responseText); } catch (e) { } if (x.status === 401) { S.up = null; stopPoll(); return gateLogin(); } end(j.msg || '傳檔沒有成功', x.status !== 200); if (queue && x.status === 200) act('queue_add', { file: j.file, size: j.size }); };
  x.onerror = () => end('傳輸中斷，沒有開始列印。請再傳一次。', true); x.send(f);
}

// ---------------------------------------------------------------- 檔案頁
function pageFiles() {
  const find = h('input', { type: 'search', 'aria-label': '搜尋檔名', placeholder: '搜尋檔名', autocomplete: 'off', oninput: () => draw() }), sort = h('select', { 'aria-label': '排序', onchange: () => { store.set('sort', sort.value); draw(); } }, [['card', '卡片上的順序'], ['name', '依名稱'], ['est', '印得快的在前'], ['size', '檔案大的在前']].map(([v, n]) => h('option', { value: v }, n)));
  sort.value = store.get('sort') || 'card'; if (sort.selectedIndex < 0) sort.value = 'card';
  const tools = h('div', { class: 'tools', hidden: true }, find, sort), none = h('p', { class: 'dim', hidden: true }, '沒有符合的檔案。');
  const list = h('ul', { class: 'list' }), note = h('p', { class: 'dim' }, '讀取 SD 卡…');
  const re = h('button', { class: 'btn', onclick: () => load(true) }, '重新讀取'), up = h('button', { class: 'btn main', onclick: filePick }, '選擇檔案');
  const ln = h('p'), lb = h('button', { class: 'btn', onclick: async () => { if (await act('clean_left', { file: S.st.left }, lb)) load(true); } }, '刪除'), left = h('div', { hidden: true }, ln, h('div', { class: 'row' }, lb));
  const ql = h('ol', { class: 'list plain queue' }), qs = h('section', { hidden: true }, h('h3', {}, '佇列'), h('p', { class: 'dim' }, '不會自己開始。每次印完，清空床面後再到「列印」頁按開始。'), ql); let qr = -1; const qb = [];
  const loadQ = async () => { const rev = S.st && S.st.queue ? S.st.queue.rev : -1; qr = rev; let q; try { q = await api('queue'); } catch (e) { qr = -1; return; } qs.hidden = !q.length; qb.length = 0; ql.replaceChildren(...q.map((x, i) => { const st = h('button', { class: 'btn', onclick: () => startFile(x, st, true) }, '開始'); if (x.file) qb.push(st); return h('li', {}, h('div', {}, h('div', { class: 'n' }, raw(`${i + 1}. ${base(x.name)}`)), !x.file && h('div', { class: 'bad small' }, '檔案已經換過或刪除，請移除後重新加入')), h('div', { class: 'row' }, h('button', { class: 'btn text', onclick: e => act('queue_del', { id: x.id }, e.currentTarget) }, '移除'), i > 0 && h('button', { class: 'btn', onclick: e => act('queue_up', { id: x.id }, e.currentTarget) }, '往前'), x.file && st)); })); };
  const drop = h('div', { class: 'drop' }, up, h('span', { class: 'dim' }, '或把 G-code 檔案拖到這裡')); dropTarget(drop);
  V.main.append(h('div', { class: 'page' }, h('div', { class: 'row', style: 'justify-content:space-between' }, h('h2', {}, 'SD 卡裡的檔案'), re), drop, left, qs, note, tools, none, list));
  async function load(force) {
    re.disabled = true;
    try { const r = await api('files' + (force ? '?refresh=1' : '')); S.files = r.files; draw(); put(note, r.note ? `${r.note}。${r.files.length ? '下面是上次讀到的清單。' : ''}` : r.files.length ? '' : 'SD 卡裡沒有 G-code 檔案。'); note.hidden = !note._t; }
    catch (e) { if (!e.quiet) put(note, e.message); } re.disabled = false;
  }
  const btns = [];
  function draw() {
    btns.length = 0; tools.hidden = S.files.length < 5;
    const q = tools.hidden ? '' : find.value.trim().toLowerCase(), fs = S.files.filter(f => f.name.toLowerCase().includes(q)), by = tools.hidden ? 'card' : sort.value;
    if (by === 'name') fs.sort((a, b) => a.name.localeCompare(b.name, LANG === 'en' ? 'en' : 'zh-Hant', { numeric: true })); else if (by === 'est') fs.sort((a, b) => (a.est || 1e9) - (b.est || 1e9)); else if (by === 'size') fs.sort((a, b) => b.size - a.size);
    none.hidden = !!fs.length || !S.files.length;
    list.replaceChildren(...fs.map(f => {
      const go1 = h('button', { class: 'btn', onclick: () => startFile(f, go1) }, '列印'), del = h('button', { class: 'btn text', onclick: async () => { if (await ask('刪除這個檔案？', `${f.name} 會從 SD 卡刪除，不能復原。`, '刪除') && await act('delete', { file: f.file }, del)) load(false); } }, '刪除'), add = h('button', { class: 'btn', onclick: () => act('queue_add', { file: f.file, size: f.size }, add) }, '加入佇列'); btns.push(go1, del);
      return h('li', {}, f.meta ? h('img', { class: 'thumb', alt: '', loading: 'lazy', src: `/api/thumb?file=${encodeURIComponent(f.file)}&size=${f.size}`, onerror: e => e.target.replaceWith(h('span', { class: 'thumb' })) }) : h('span', { class: 'thumb' }),
        h('div', {}, h('div', { class: 'n' }, raw(base(f.name))), h('div', { class: 'dim small num' }, join(f.est && mins(f.est / 60), f.objects > 1 && `${f.objects} 個零件`, mb(f.size)))), h('div', { class: 'row' }, del, add, go1));
    })); V.update();
  }
  V.update = () => { const idle = S.st && S.st.ready && !S.st.halted && S.st.job === 'idle' && !S.up && !S.st.upload; btns.forEach(b => b.disabled = !idle); const Q = S.st && S.st.queue; if (Q && Q.rev !== qr) loadQ(); const can = idleNow(); qb.forEach(b => { b.disabled = !can; }); up.disabled = lb.disabled = !idle; const l = S.st && S.st.left; left.hidden = !l; if (l) put(lb, l === '?' ? '清除紀錄' : '刪除'); if (l) put(ln, l === '?' ? '板子讀不到「沒傳完的檔案」紀錄，或是紀錄太多了。不知道哪個檔案不完整，所以先不能列印或傳檔。清除紀錄後，請把最近傳的檔案重新上傳再印。' : `SD 卡裡有一個不能印的檔案：${l}（沒傳完，或是用過的校正測試件）。請不要從印表機螢幕選它。`); };
  load(false);
}

// ---------------------------------------------------------------- 控制頁
function drawLog() { const l = V.log; if (!l || !l.isConnected) return; const end = l.scrollHeight - l.scrollTop - l.clientHeight < 40; l.replaceChildren(...S.log.map(x => h('div', { class: x.d === '>' ? 'o' : /error|!/i.test(x.d + x.t) && x.d !== '>' && (x.d === '!' || /^error/i.test(x.t)) ? 'e' : '' }, x.d === '!' ? x.t : raw((x.d === '>' ? '> ' : '') + x.t)))); if (end) l.scrollTop = 1e9; }
function pageControl() {
  const std = !!S.st?.std;
  const T = tempsBlock(''), idle = [], live = [], I = b => (idle.push(b), b), L = b => (live.push(b), b);
  const B = (n, op, a, c = '') => h('button', { class: 'btn ' + c, onclick: e => act(op, typeof a === 'function' ? a() : a, e.currentTarget) }, n);
  const nz = h('input', { type: 'number', id: 'nz', min: 0, max: S.st?.limits?.[0] ?? 250, inputmode: 'numeric', placeholder: '噴頭' , 'aria-label': '噴頭目標溫度' }), bd = h('input', { type: 'number', min: 0, max: S.st?.limits?.[1] ?? 110, inputmode: 'numeric', placeholder: '熱床', 'aria-label': '熱床目標溫度' });
  const slide = (n, op, min, max, val, unit = '%') => { const id = 's-' + op, r = h('input', { type: 'range', id, min, max, step: 5, value: val }), o = h('output', { for: id }, val + unit); let drag = false; r.oninput = () => { drag = true; o.textContent = r.value + unit; }; r.onchange = async () => { await act(op, { value: +r.value }); drag = false; }; return { el: h('div', { class: 'slide' }, h('label', { for: id }, n), r, o), set(v) { if (!drag && document.activeElement !== r) { r.value = v; o.textContent = v + unit; } } }; };
  const sp = slide('速度', 'speed', 50, 200, 100), fl = slide('流量', 'flow', 80, 120, 100), fan = slide('風扇', 'fan', 0, 100, 0);
  const jog = (n, a, s) => I(h('button', { class: 'btn', 'aria-label': `${a} 軸移動 ${s > 0 ? '正' : '負'}向`, onclick: e => act('jog', { axis: a, mm: s * (a === 'Z' ? Math.min(S.step, 10) : S.step) }, e.currentTarget) }, n));
  const seg = h('div', { class: 'seg', role: 'group', 'aria-label': '每次移動距離' }, [1, 10, 50].map(v => h('button', { 'aria-pressed': String(S.step === v), onclick: e => { S.step = v; [...seg.children].forEach(c => c.setAttribute('aria-pressed', String(c === e.currentTarget))); } }, v + ' mm')));
  const mat = h('select', { id: 'mat', onchange: () => { store.set('mat', mat.value); label(); } }, Object.keys(MATS).map(k => h('option', { value: k }, k))), M = () => MATS[mat.value]; mat.value = store.get('mat') || 'PLA'; if (mat.selectedIndex < 0) mat.value = 'PLA';
  const pre = I(B('', 'temp', () => ({ nozzle: M().nozzle, bed: M().bed }))), label = () => { put(pre, `預熱到 ${M().nozzle}° / ${M().bed}°`); }; label();
  const cmd = h('input', { 'aria-label': 'G-code 指令', placeholder: '例如 M503', autocomplete: 'off', autocapitalize: 'characters', spellcheck: 'false', maxlength: 75 }); V.log = h('div', { class: 'log', tabindex: 0, 'aria-label': '印表機訊息' });
  V.main.append(h('div', { class: 'page', style: 'max-width:1100px' }, h('h2', {}, '控制'), h('div', { class: 'cols', id: 'ctl' },
    h('section', {}, T.el, h('div', { class: 'row', style: 'margin-top:14px;flex-wrap:nowrap' }, nz, bd, h('button', { class: 'btn main', onclick: e => { const a = {}; if (nz.value !== '') a.nozzle = +nz.value; if (bd.value !== '') a.bed = +bd.value; act('temp', a, e.currentTarget); } }, '套用')), h('div', { class: 'row', style: 'margin-top:10px' }, h('label', { for: 'mat', class: 'inline' }, '材料'), mat, pre, I(B('關閉加熱', 'temp', { nozzle: 0, bed: 0 }))), h('p', { class: 'hint' }, `${std ? '用完記得關閉加熱。' : '選的材料也會用在下面的進料和退料。噴頭熱著放 15 分鐘沒擠料，印表機會自己關掉加熱；只加熱熱床時不會。'}`)),
    h('section', {}, h('h3', { style: 'margin-top:0' }, '列印中微調'), sp.el, fl.el, fan.el, h('div', { class: 'row', style: 'margin-top:12px' }, h('span', { style: 'font-weight:600' }, '噴頭高度'), L(B('降低 0.05', 'babystep', { z: -.05 })), L(B('抬高 0.05', 'babystep', { z: .05 }))), h('p', { class: 'hint' }, '第一層黏不住就降低，刮到床面就抬高。每次只動 0.05 mm，看一下效果再按。')),
    h('section', {}, h('h3', {}, '移動'), h('div', { class: 'row', style: 'margin-bottom:12px' }, seg), h('div', { class: 'row', style: 'align-items:start;gap:26px' }, h('div', { class: 'pad' }, h('span'), jog('後', 'Y', 1), h('span'), jog('左', 'X', -1), I(B('歸零', 'home', { axes: '' })), jog('右', 'X', 1), h('span'), jog('前', 'Y', -1), h('span')), h('div', { class: 'pad', style: 'grid-template-columns:84px' }, jog('Z 上升', 'Z', 1), jog('Z 下降', 'Z', -1), I(B('放鬆馬達', 'motors_off', {})))),
      h('div', { class: 'row', style: 'margin-top:14px' }, I(B('進料 10 mm', 'jog', { axis: 'E', mm: 10 })), I(B('退料 10 mm', 'jog', { axis: 'E', mm: -10 })), !std && I(B('加熱並進料', 'fil_load', () => ({ temp: M().nozzle }))), !std && I(B('加熱並退料', 'fil_unload', () => ({ temp: M().nozzle })))), h('p', { class: 'hint' }, `按 10 mm 的按鈕前，噴頭要先加熱到 170° 以上。${std ? '' : '加熱並進料、退料會照上面選的材料自動加熱，完成後記得關閉加熱。'}`)),
    h('section', {}, h('h3', {}, '印表機訊息'), V.log, h('form', { class: 'send', onsubmit: e => { e.preventDefault(); if (cmd.value.trim()) act2(cmd.value.trim()); cmd.value = ''; } }, cmd, h('button', { class: 'btn' }, '送出'))))));
  const act2 = async l => { try { await api('cmd', { op: 'gcode', line: l, job: S.st && S.st.job_id }); } catch (e) { if (!e.quiet) toast(e.message, true); } poll(); };
  V.update = () => { const s = S.st, ok = s && s.ready && !locked(s) && !s.halted && !s.upload && !s.filament && !s.bed && !(s.pid && s.pid.state === 'running'); idle.forEach(b => b.disabled = !(ok && !active())); live.forEach(b => b.disabled = !(ok && active())); if (s) { sp.set(s.feed); fl.set(s.flow); } T.update(); };
  drawLog(); V.log.scrollTop = 1e9; poll();
}

// ---------------------------------------------------------------- 校正頁
function pageCalib() {
  const std = !!S.st?.std;
  const B = (n, op, a, c = '') => h('button', { class: 'btn ' + c, onclick: e => act(op, a, e.currentTarget) }, n), idle = [], I = b => (idle.push(b), b);
  const go2 = (n, title, text, op) => I(h('button', { class: 'btn', onclick: async e => { const b = e.currentTarget; if (await ask(title, text, '開始', 'main')) act(op, {}, b); } }, n));
  const steps = [], step = (m, op) => { const b = B(m < 0 ? `降 ${-m}` : `升 ${m}`, op, { mm: m }); steps.push([b, m]); return b; };
  // 四角
  const spots = [['lb', '左後', 1, 1], ['rb', '右後', 3, 1], ['c', '中央', 2, 2], ['r', '右側', 3, 2], ['lf', '左前', 1, 3], ['rf', '右前', 3, 3]];
  const tram0 = h('div', { class: 'row' }, go2('開始調整', '開始調整床面旋鈕？', '印表機會先歸零，再用感測器量床面中央。請清空床面，準備一張 A4 紙，並且人在印表機旁邊。', 'tram_start')), tram1 = h('div', { hidden: true },
    h('div', { class: 'spots', role: 'group', 'aria-label': '床面位置，下方是靠近你的一側' }, spots.map(([k, n, c, r]) => { const b = B(n, 'tram_go', { at: k }); steps.push([b, 0]); b.style.gridArea = `${r}/${c}`; return b; })), h('output', { class: 'big num', id: 'tz' }), h('div', { class: 'row' }, [-.5, -.2, -.1, .1, .5].map(m => step(m, 'tram_move'))), h('p', { class: 'hint' }, '先在中央降到 0.00，記住抽紙的阻力。再依序到每個旋鈕附近降到 0.00，轉旋鈕讓阻力和中央一樣，重複兩輪。三顆旋鈕的床面用左後、左前、右側；四顆的用四個角。還沒到 0.00 紙就夾緊時不要再降，先把旋鈕往下調。'), h('div', { class: 'row' }, B('結束調整', 'tram_end', {}, 'main')));
  // Z
  const zv = h('output', { class: 'big num' }), z0 = h('div', { class: 'row' }, go2('開始校正高度', '開始校正噴頭高度？', '印表機會先歸零，用感測器量床面中央，再把噴頭停在中央上方。請先清空床面、把噴頭上的殘料清乾淨，準備一張 A4 紙，並且人在印表機旁邊。', 'zcal_start'));
  const save = h('button', { class: 'btn main', onclick: async e => { const b = e.currentTarget, { gen, rev } = S.st.bed; if (await ask('紙拿開了嗎？', '接下來印表機會抬高噴頭、重新歸零，再量測床面，約 2 分鐘，全部成功才會存檔。請先把紙拿開並清空床面。', '已拿開，儲存', 'main')) act('zcal_save', { clear: true, gen, rev }, b); } }, '儲存這個高度'), z1 = h('div', { hidden: true }, zv, h('div', { class: 'row' }, [-1, -.1, -.02, .02, .1].map(m => step(m, 'zcal_move'))), h('p', { class: 'hint' }, '把紙放在噴頭下，一邊抽動一邊慢慢降，抽紙時剛好有一點阻力就停。數字是和目前設定的差距，變成負的是正常的。'), h('div', { class: 'row' }, save, B('不儲存，結束', 'zcal_end', {})));
  // PID
  const pt = h('input', { type: 'number', id: 'pt', min: 150, max: 240, value: 210, inputmode: 'numeric' }), pb = I(h('button', { class: 'btn', onclick: e => act('pid', { temp: +pt.value }, e.currentTarget) }, '開始校正溫度')), pr = h('progress', { max: 6, 'aria-label': '校正進度' }), pm = h('p'), prow = h('div', { class: 'row' });
  const p0 = h('div', { class: 'row end' }, h('div', {}, h('label', { for: 'pt' }, '校正溫度 °C'), pt), pb), p1 = h('div', { hidden: true }, pr, pm, prow); let pk = '', was = '';
  // 參數
  const F = [['k', '線性擠出 K', .005, '轉角鼓起就調高，轉角缺料就調低'], ['fx', 'X 共振頻率（Hz）', .5], ['dx', 'X 阻尼', .01], ['fy', 'Y 共振頻率（Hz）', .5], ['dy', 'Y 阻尼', .01]], In = {}, C = {}; let old = null;
  const box = (k, n, hint) => { const i = h('input', { type: 'checkbox' }); C[k] = i; return h('div', {}, h('label', { class: 'check' }, i, n), h('p', { class: 'hint' }, hint)); };
  const zo = h('p');
  const note = h('p', { class: 'dim' }, '正在讀取印表機的設定…'), sv = h('button', { class: 'btn main', type: 'submit' }, '儲存到印表機'), re = h('button', { class: 'btn', type: 'button', onclick: () => load() }, '重新讀取');
  const form = h('form', { hidden: true, onsubmit: async e => {
    e.preventDefault(); const a = {};
    for (const [k] of F) if (old[k] != null && In[k].value !== '' && +In[k].value !== old[k]) a[k] = +In[k].value; for (const k in C) if (old[k] != null && C[k].checked !== old[k]) a[k] = C[k].checked;
    if (!Object.keys(a).length) return toast('沒有更改任何設定'); if (await act('tune', a, sv)) load();
  } }, h('div', { class: 'cols' }, F.map(([k, n, step, hint]) => { const i = h('input', { type: 'number', id: 't-' + k, step, inputmode: 'decimal' }); In[k] = i; return h('div', {}, h('label', { for: 't-' + k }, n), i, hint && h('p', { class: 'hint' }, hint)); })),
    h('div', { class: 'cols', style: 'margin-top:14px' }, box('runout', '線材用完時自動暫停', '需要線材感測器。沒裝卻一直誤報時可以關閉。'), box('plr', '斷電後可以接著印', '每一層都會寫 SD 卡記錄進度。斷電太久半成品可能已經鬆脫。')), h('div', { class: 'row', style: 'margin-top:18px' }, sv, re));
  async function load() {
    note.hidden = false; if (S.st && S.st.wiz) { form.hidden = true; return put(note, '校正測試結束後才能看，現在可能是測試用的數值。'); }
    put(note, '正在讀取印表機的設定…'); re.disabled = true;
    try { old = await api('tune'); put(zo, old.z_offset == null ? '' : `目前是 ${old.z_offset.toFixed(2)} mm。`); for (const [k] of F) { In[k].value = old[k] ?? ''; In[k].disabled = old[k] == null; } for (const k in C) { C[k].checked = !!old[k]; C[k].disabled = old[k] == null; } form.hidden = false; note.hidden = true; }
    catch (e) { if (!e.quiet) { old = null; form.hidden = true; note.replaceChildren(e.message + '。', h('button', { class: 'btn text', onclick: load }, '再讀一次')); } } re.disabled = false;
  }
  const W = wizard();
  const page = h('div', { class: 'page calib' }, h('h2', {}, '校正'), h('p', { class: 'dim' }, std ? '剛換噴頭或第一層印不好時做一次。' : '剛換韌體、換噴頭或第一層印不好時，由上往下做一次。調過旋鈕的話，要再做一次噴頭高度，它會一起重新調平。'),
    std ? h('p', { class: 'hint' }, '噴頭高度和床面旋鈕的引導校正需要 PrintFerry 強化版韌體，這台請用印表機螢幕上的功能。') : [h('h3', {}, '噴頭高度（Z 偏移）'), h('p', {}, '決定第一層壓得多緊。'), zo, z0, z1,
    h('h3', {}, '床面旋鈕'), h('p', {}, '讓床面四周和噴頭的距離差不多。'), tram0, tram1],
    h('h3', {}, '自動調平'), h('p', {}, '需要調平感測器。量測床面後，列印時會自動補償高低差。'), h('div', { class: 'row' }, go2('開始自動調平', '開始自動調平？', '印表機會歸零並量測床面，成功後會自動存檔。請先清空床面。', 'level')),
    h('h3', {}, '噴頭溫度（PID）'), h('p', {}, '讓噴頭溫度更穩。噴頭要先降到 60° 以下，約 5 分鐘。噴頭會加熱到高溫，請留在印表機旁邊。'), p0, p1,
    W.el, h('h3', {}, '印表機參數'), note, form); V.main.append(page);
  V.update = () => {
    const s = S.st || {}, bed = s.bed && s.bed.mode, run = s.pid && s.pid.state === 'running', ok = s.ready && !locked(s) && !s.halted && !s.upload && !s.filament && !bed && !run && !active();
    idle.forEach(b => b.disabled = !ok || !!s.wiz); sv.disabled = !ok || !!s.wiz; if (W.update(s, ok)) load();
    tram0.hidden = bed === 'tram'; tram1.hidden = bed !== 'tram'; z0.hidden = bed === 'zcal'; z1.hidden = bed !== 'zcal';
    if (was === 'zcal' && !bed) load(); was = bed;
    if (bed === 'zcal') { zv.textContent = s.bed.z.toFixed(2) + ' mm'; save.disabled = S.moving || s.bed.z > s.bed.coarse; }
    if (bed === 'tram') page.querySelector('#tz').textContent = s.bed.z.toFixed(2) + ' mm';
    if (bed) steps.forEach(([b, m]) => { b.disabled = S.moving || m < 0 && (bed === 'tram' && s.bed.z + m < -.001 || m < (bed === 'tram' ? -.201 : -.101) && s.bed.z + m < s.bed.coarse - .001); });
    const k = JSON.stringify(s.pid || 0); if (k === pk) return; pk = k; p0.hidden = !!s.pid; p1.hidden = !s.pid; if (!s.pid) return;
    const p = s.pid; pr.hidden = !run; pr.value = p.cycle + .3;
    put(pm, run ? (p.cycle ? `正在校正，第 ${Math.min(p.cycle + 1, p.cycles)} 輪，共 ${p.cycles} 輪` : `正在加熱到 ${p.temp}°`) : p.state === 'done' ? `校正完成：P ${p.p}、I ${p.i}、D ${p.d}。已經生效，儲存後關機也會保留。` : `校正沒有完成：${p.why}。原本的設定沒有改變。`);
    prow.replaceChildren(...(run ? [B('取消', 'pid_cancel', {})] : p.state === 'done' ? [h('button', { class: 'btn main', onclick: async e => { if (await act('save', {}, e.currentTarget)) act('pid_clear'); } }, '儲存到印表機'), B('重新校正', 'pid_clear', {})] : [B('知道了', 'pid_clear', {})]));
  };
  load();
}

// 校正精靈：印一個測試件，照著實物選最漂亮的一段。選單的排列和印出來的一樣，由下往上數
function wizard() {
  const el = h('section', { class: 'wiz' }), sel = {}; let k = null, had = false, ok = false, btns = [];
  const run = (kind, extra = {}) => { const p = { kind, nozzle: +store.get('wn') || 210, bed: store.get('wb') === null ? 55 : +store.get('wb'), fan: +(store.get('wf') ?? 100), bowden: store.get('wd') === '1', ...extra }; return p; };
  const start = async (b, kind, extra) => { const la = kind === 'advance'; if (await ask(la ? '開始印測試線？' : '開始印測試塔？', la ? '會印 13 條有編號的線，大約 5 分鐘，用不到 1 g 線材。請先清空床面。' : '會印一座空心的方塔，大約 25 分鐘，用約 10 g 線材。請先清空床面，並確認加熱溫度適合現在的線材。', '開始列印', 'main') && await act('wiz_start', run(kind, extra), b)) go('job'); };
  const go1 = (n, kind, extra, c = '') => { const b = h('button', { class: 'btn ' + c, onclick: () => start(b, kind, extra) }, n); btns.push(b); return b; };
  function intro() {
    const mat = h('select', { id: 'wm', onchange: () => { const m = MATS[mat.value]; nz.value = m.nozzle; bd.value = m.bed; store.set('wf', m.fan); keep(); } }, Object.keys(MATS).map(m => h('option', { value: m }, m))), keep = () => { store.set('wm', mat.value); store.set('wn', nz.value); store.set('wb', bd.value); store.set('wd', ex.value === 'b' ? '1' : '0'); };
    mat.value = store.get('wm') || 'PLA'; if (mat.selectedIndex < 0) mat.value = 'PLA'; const p = run('');
    const nz = h('input', { id: 'wn', type: 'number', min: 180, max: S.st?.limits?.[0] ?? 250, value: p.nozzle, inputmode: 'numeric', onchange: () => keep() }), bd = h('input', { id: 'wb', type: 'number', min: 0, max: S.st?.limits?.[1] ?? 110, value: p.bed, inputmode: 'numeric', onchange: () => keep() });
    const ex = h('select', { id: 'wd', onchange: () => keep() }, h('option', { value: 'd' }, '近端（在噴頭上）'), h('option', { value: 'b' }, '遠端（有長管）')); ex.value = p.bowden ? 'b' : 'd';
    const F = (id, n, i) => h('div', {}, h('label', { for: id }, n), i);
    return [h('p', {}, '印一個測試件，看哪一段最漂亮，選了就存進印表機。印完會先還原原本的設定，沒選就什麼都不會改。'), h('div', { class: 'wset' }, F('wm', '材料', mat), F('wn', '噴頭 °C', nz), F('wb', '熱床 °C', bd), F('wd', '擠出機', ex)),
      h('div', { class: 'cols' }, h('div', {}, h('h4', {}, '1. 轉角旁的波紋'), h('p', { class: 'hint' }, '共振補償。先做這個。'), h('div', { class: 'row' }, go1('印測試塔', 'shaper'))), h('div', {}, h('h4', {}, '2. 轉角鼓起或缺料'), h('p', { class: 'hint' }, '線性擠出。換不同材料時要重做。'), h('div', { class: 'row' }, go1('印測試線', 'advance'))))];
  }
  function choose(w) {
    const la = w.kind === 'advance', n = w.vals.length, val = v => la ? v.toFixed(3) : v.toFixed(1) + ' Hz', sides = la ? ['k'] : ['x', 'y'], cells = [];
    const paint = () => { cells.forEach(([b, a, i]) => b.setAttribute('aria-pressed', String(sel[a] === i))); const got = sides.filter(a => sel[a] != null);
      sum.replaceChildren(...got.map(a => h('p', {}, h('b', {}, a === 'k' ? 'K' : a.toUpperCase()), raw(` ${val(w.old[a === 'y' ? 1 : 0])} → ${val(w.vals[sel[a]])}`)))); save.disabled = !ok || !got.length;
      const at = got.map(a => sel[a]), lo = w.vals[Math.max(0, Math.min(...at) - 1)], hi = w.vals[Math.min(n - 1, Math.max(...at) + 1)]; fine.hidden = !got.length || (la ? hi - lo < .012 : hi < lo * 1.15) || (Math.min(...at) - 1 <= 0 && Math.max(...at) + 1 >= n - 1); fine.onclick = () => start(fine, w.kind, { lo, hi }); };
    const cell = (a, i) => { const b = h('button', { 'aria-pressed': 'false', 'aria-label': la ? `第 ${i + 1} 條，K ${w.vals[i].toFixed(3)}` : `${a.toUpperCase()} 軸第 ${i + 1} 段，${val(w.vals[i])}`, onclick: () => { sel[a] = sel[a] === i ? null : i; paint(); } }, h('b', {}, i + 1), h('span', { class: 'num' }, val(w.vals[i]))); cells.push([b, a, i]); return b; };
    const sum = h('div', { class: 'wsum' }), save = h('button', { class: 'btn main', onclick: () => { const a = { id: w.id }; for (const x of sides) if (sel[x] != null) a[x] = sel[x]; act('wiz_pick', a, save); } }, '存進印表機'), fine = h('button', { class: 'btn' }, '在這附近再印一次，分得更細'), drop = h('button', { class: 'btn text', onclick: async () => { if (await ask('不選就結束？', '印表機的設定不會改變，測試件的編號也不會留著。', '結束', 'main')) act('wiz_cancel', { id: w.id }, drop); } }, '不選，結束'); btns.push(fine);
    paint();
    return [w.unsure && h('p', { class: 'bad' }, '不確定測試件有沒有印完。看一下實物，沒印完就按「不選，結束」再重印。'),
      h('p', {}, la ? '找整條粗細最均勻的線：中間加速和減速的地方沒有變粗，也沒有斷開。' : '每一段用不同的頻率，分段處有一圈凹槽。看直角後面的波紋，哪一段最平就選哪一段。'),
      h('div', { class: 'wpick' }, h('div', {}, !la && h('div', { class: 'whead' }, h('span', {}, '右側面 → X'), h('span', {}, '背面 → Y')), h('div', { class: la ? 'lines' : 'tower', role: 'group', 'aria-label': la ? '測試線，由下往上數' : '測試塔，由下往上數' }, [...Array(n).keys()].reverse().map(i => h('div', {}, sides.map(a => cell(a, i))))), h('p', { class: 'hint' }, la ? '最下面是靠近你的第 1 條。' : '最下面是第 1 段。切掉一角的是左前方。兩面可以只選一面。')), h('div', {}, sum, h('div', { class: 'row' }, save, fine), h('div', { class: 'row' }, drop)))].filter(Boolean);
  }
  return { el, update(s, idle) {
    const w = s.wiz, key = w ? JSON.stringify(w) : '-'; ok = idle;
    const saved = had && !w; had = !!w;
    if (key !== k) { k = key; btns = []; for (const a in sel) delete sel[a];
      el.replaceChildren(h('h3', {}, '讓轉角更漂亮（校正精靈）'), ...(!w ? intro() : w.state === 'choose' ? choose(w) : [h('p', {}, w.state === 'restore' ? '測試件結束了，正在還原原本的設定…' : '正在印測試件。印完之後回到這裡選結果。')])); }
    btns.forEach(b => b.disabled = !ok); const m = el.querySelector('.wsum + .row .main'); if (m) m.disabled = !ok || !el.querySelector('[aria-pressed=true]');
    return saved;
  } };
}

// ---------------------------------------------------------------- 紀錄頁
const SVC = { oil: '光軸上油', belt: '檢查皮帶', nozzle: '檢查或更換噴嘴' };
// 線材圖示：線的厚度代表還剩多少（以 1 公斤為滿）
function reel(s) {
  const r = 6 + 11 * Math.sqrt(Math.min(1, s.left / 1000));
  return h('s:svg', { class: 'reel', viewBox: '0 0 40 40', 'aria-hidden': 'true' }, h('s:circle', { class: 'rim', cx: 20, cy: 20, r: 18.5 }), h('s:circle', { cx: 20, cy: 20, r, fill: s.color || 'var(--dim)' }), h('s:circle', { class: 'hub', cx: 20, cy: 20, r: 6 }));
}
async function editSpool(s) {
  const I = (l, id, a) => { const i = h('input', { id, autocomplete: 'off', ...a }); return [i, h('div', {}, h('label', { for: id }, l), i)]; };
  const [nm, ne] = I('名稱', 'sn', { value: s ? s.name : '', maxlength: 20, placeholder: '例如：白色 PLA' }), [mt, me] = I('材料', 'sm', { value: s ? s.material : 'PLA', maxlength: 16, list: 'mats' }), [lf, le] = I('線材淨重（g）', 'sg', { type: 'number', min: 0, max: 20000, step: 'any', required: true, value: s ? Math.round(s.left) : 1000, inputmode: 'decimal' });
  const [pr, pe] = I('每公斤價格', 'sp', { type: 'number', min: 0, step: 'any', value: s ? s.price : 0, inputmode: 'decimal' }), [co, ce] = I('顏色', 'sc', { type: 'color', value: s && s.color || '#d9d9d9' }), was = lf.value;
  if (!await formDlg(s ? '修改線材' : '新增線材', [ne, h('div', { class: 'cols two' }, me, ce, le, pe), h('datalist', { id: 'mats' }, ['PLA', 'PETG', 'TPU', 'ABS', 'ASA'].map(m => h('option', { value: m }))), h('p', { class: 'hint' }, '淨重是扣掉空線盤的重量。價格填 0 就不算線材的花費。')], '儲存')) return false;
  return act('spool_save', { ...(s && { id: s.id }), name: nm.value, material: mt.value, color: co.value, price: +pr.value || 0, ...((!s || lf.value !== was) && { left: +lf.value }), ...(!s && { use: true }) });      // 重量沒改就不送，免得蓋掉剛扣的用量
}
async function pageHistory() {
  const list = h('ul', { class: 'list plain' }), sum = h('p', { class: 'dim' }, '讀取中…'), total = h('p'), svc = h('ul', { class: 'list plain' }), sl = h('ul', { class: 'list' }), left = h('p', { class: 'dim' }), bs = []; let busy = false;
  const stats = async () => {
    const t = await api('stats'); S.cur = t.cur; put(total, t.jobs ? `這塊板子累計印了 ${mins(t.secs / 60)}，${t.jobs} 次${t.grams >= 1 ? `，用掉約 ${Math.round(t.grams)} g 線材` : ''}${t.cost > 0 ? `，花費約 ${money(t.cost)}` : ''}。` : '還沒有累計資料。');
    svc.replaceChildren(...Object.keys(SVC).map((k, i) => {
      const [secs, at] = t.svc[i], E = t.every[i], H = Math.floor(secs / 3600), over = E > 0 && secs >= E * 3600;
      const b = h('button', { class: 'btn', onclick: async () => { if (await ask(`${SVC[k]}做好了？`, '這一項會從 0 重新計時，列印紀錄和其他項目不受影響。', '已完成', 'main') && await act('serviced', { item: k }, b)) stats(); } }, '已完成');
      return h('li', {}, h('div', {}, h('div', { class: 'n' }, SVC[k]), h('div', { class: 'small ' + (over ? 'bad' : 'dim') }, join(E ? `${H} / ${E} 小時` : `${H} 小時，不提醒`, over && '該做了', at > 0 && `上次 ${new Date(at * 1000).toLocaleDateString(LANG === 'en' ? 'en-GB' : 'zh-TW')}`))), h('div', { class: 'row' }, b));
    }));
  };
  const spools = async () => {
    const t = await api('spools'); put(left, t.list.length ? t.use ? '用量會自動從使用中的那一捲扣掉。換線時請在這裡改選。' : '還沒選使用中的線材，用量不會扣。' : '記下每一捲的重量，用量會自動扣掉，不夠印時會提醒你。');
    sl.replaceChildren(...t.list.map(s => {
      const on = s.id === t.use, use = h('button', { class: 'btn', onclick: async () => { if (await act('spool_use', { id: on ? 0 : s.id }, use)) spools(); } }, on ? '停用' : '使用'), del = h('button', { class: 'btn text', onclick: async () => { if (await ask('刪除這捲線材？', [raw(spoolName(s)), h('br'), '只會刪除這塊板子上的紀錄。'], '刪除') && await act('spool_del', { id: s.id }, del)) spools(); } }, '刪除');
      return h('li', { class: on ? 'on' : '' }, reel(s), h('div', {}, h('div', { class: 'n' }, raw(spoolName(s))), h('div', { class: 'dim small num' }, join(on && '使用中', s.name && s.material && raw(s.material), `還剩 ${Math.round(s.left)} g`, s.price > 0 && `每公斤 ${money(s.price)}`))), h('div', { class: 'row' }, del, h('button', { class: 'btn', onclick: async () => { if (await editSpool(s)) spools(); } }, '修改'), use));
    }));
  };
  const add = h('button', { class: 'btn', onclick: async () => { if (await editSpool()) spools(); } }, '新增一捲');
  V.update = () => { const ok = idleNow() && !busy; bs.forEach(b => { b.disabled = !ok; }); };
  V.main.append(h('div', { class: 'page' }, h('h2', {}, '列印紀錄'), total, h('h3', {}, '線材'), left, sl, h('div', { class: 'row spool' }, add), h('h3', {}, '保養'), svc, h('h3', {}, '最近的列印'), sum, list));
  try {
    await stats(); await spools();
    const r = await api('history'), ok = r.filter(x => x.ok); put(sum, r.length ? `最近 ${r.length} 次，成功 ${ok.length} 次，共印了 ${mins(r.reduce((a, x) => a + x.secs, 0) / 60)}。` : '還沒有列印紀錄。印完第一件後會出現在這裡。'); sum.style.marginBottom = '18px';
    list.replaceChildren(...r.map(x => h('li', {}, h('div', {}, h('div', { class: 'n' }, x.name ? raw(base(x.name)) : '未知檔案'), h('div', { class: 'dim small num' }, join(x.at && new Date(x.at * 1000).toLocaleString(LANG === 'en' ? 'en-GB' : 'zh-TW', { month: 'long', day: 'numeric', hour: '2-digit', minute: '2-digit', hour12: false }), mins(x.secs / 60), x.ok && x.grams > 0 && x.grams.toFixed(1) + ' g', x.cost > 0 && money(x.cost), x.cancelled > 0 && `中途停止 ${x.cancelled} 個零件`))), h('div', { class: 'row' }, h('span', { class: x.ok ? 'good' : 'bad' }, x.ok ? '完成' : x.why || '沒有印完'), x.file && x.size > 0 && (() => { const b = h('button', { class: 'btn', onclick: async () => { busy = true; await startFile(x, b); busy = false; refresh(); } }, '再印一次'); bs.push(b); return b; })())))); refresh();
  } catch (e) { if (!e.quiet) put(sum, e.message); }
}

// ---------------------------------------------------------------- 設定頁
async function pageSettings() {
  V.update = null; const page = h('div', { class: 'page' }, h('h2', {}, '設定')); V.main.append(page); let s; try { s = await api('settings'); } catch (e) { if (!e.quiet) page.append(h('p', {}, e.message)); return; } if (S.tab !== 'settings') return;
  const F = (l, a, hint) => { const id = 'f-' + a.name, i = h('input', { id, autocomplete: 'off', ...a }); return { i, el: h('div', {}, h('label', { for: id }, l), i, hint && h('p', { class: 'hint' }, hint)) }; };
  const save = async (b, body, then) => { b.disabled = true; try { toast((await api('settings', body)).msg); then && then(); } catch (e) { if (!e.quiet) toast(e.message, true); } b.disabled = false; };
  const btn = (n, f, c = '') => h('button', { class: 'btn ' + c, type: 'button', onclick: e => f(e.currentTarget) }, n), end = b => h('div', { class: 'row', style: 'margin-top:16px' }, b);
  const nm = F('名稱', { name: 'name', value: s.name, maxlength: 16 }), cam = F('攝影機網址', { name: 'cam', value: s.camera, placeholder: 'http://', inputmode: 'url' }, '可以填 ESP32-CAM 或網路攝影機的 MJPEG 或圖片網址。沒有就留空。');
  const N = (l, n, v, hint) => F(l, { name: n, type: 'number', value: v, inputmode: 'numeric' }, hint), auto = S.st && S.st.area ? `0 = 自動（目前 ${S.st.area.join(' × ')}）` : '0 = 自動';
  const bx = N('床面寬度 X（mm）', 'bx', s.bed_x, auto), by = N('床面深度 Y（mm）', 'by', s.bed_y), nm2 = N('噴頭溫度上限 °C', 'nm2', s.nozzle_max, '不要超過你的噴頭能承受的溫度。鐵氟龍管通到底的噴頭建議 240 以下。'), bm = N('熱床溫度上限 °C', 'bm', s.bed_max), bd = N('鮑率', 'bd', s.baud, '要和印表機韌體一樣，常見是 115200 或 250000。主機板 USB 直連時不影響。');
  const on = h('input', { type: 'checkbox' }); on.checked = s.mqtt_on;
  const mh = F('MQTT 伺服器位址', { name: 'mh', value: s.mqtt_host, placeholder: '192.168.1.10' }, '通常就是 Home Assistant 的 IP。HA 要先安裝 Mosquitto broker。'), mp = F('連接埠', { name: 'mp', type: 'number', value: s.mqtt_port }), mu = F('帳號', { name: 'mu', value: s.mqtt_user }), mw = F('密碼', { name: 'mw', type: 'password', placeholder: s.mqtt_has_pass ? '已儲存，不改就留空' : '' });
  const non = h('input', { type: 'checkbox' }); non.checked = s.ntfy_on;
  const ntv = v => { put(nt, v || '儲存後會自動產生'); }, nt = h('div', { class: 'key' }), ns = F('通知伺服器', { name: 'ns', value: s.ntfy_server, inputmode: 'url' }, '一般不用改。自己架 ntfy 的話填自己的網址。'); ntv(s.ntfy_topic);
  const nsave = async (b, body) => { await save(b, body, async () => { ntv((await api('settings')).ntfy_topic); }); };
  const fo = h('input', { type: 'checkbox' }), po = h('input', { type: 'checkbox' }); fo.checked = s.first_on; po.checked = s.photo_on; const sn = F('拍照用的網址', { name: 'sn', value: s.snap, inputmode: 'url', placeholder: 'http://192.168.1.60/capture' }, '打開後會直接看到一張照片的網址，不是影片。ESP32-CAM 通常是 http://IP/capture。');
  const so = N('光軸上油（小時）', 'so', s.svc_oil), sb = N('檢查皮帶（小時）', 'sb', s.svc_belt), sz = N('檢查或更換噴嘴（小時）', 'sz', s.svc_nozzle), cu = F('錢的符號', { name: 'cu', value: s.cur, maxlength: 6, placeholder: 'NT$' }), wt = N('平均耗電（W）', 'wt', s.watts, '列印時的平均值，可以用有電量計的智慧插座量。這類小型印表機大約 60 到 150。0 = 不算電費。'), kw = F('每度電價格', { name: 'kw', type: 'number', step: 'any', min: 0, value: s.kwh, inputmode: 'decimal' });
  const oo = h('input', { type: 'checkbox' }); oo.checked = s.off_on; const ou = F('關閉插座的網址', { name: 'ou', value: s.off_url, inputmode: 'url', placeholder: 'http://192.168.1.50/relay/0?turn=off' }, '照你的插座填，把 IP 換成插座的。Shelly：http://IP/relay/0?turn=off。Tasmota：http://IP/cm?cmnd=Power%20Off。Home Assistant：自動化的 webhook 網址。');
  const sdr = h('p', { role: 'status' }), sdb = btn('測試 SD 卡', async b => { if (!await ask('測試 SD 卡？', '會在印表機的卡片寫入 4 MB 的暫存檔，讀回來核對後刪除。通常不到一分鐘，期間不要拔卡或關機。第一次請用不重要的卡片。', '開始測試', 'main')) return; b.disabled = true; sdr.className = 'dim'; put(sdr, '正在寫入並核對，請稍等…'); try { const r = await api('cmd', { op: 'sdtest' }); sdr.className = 'good'; put(sdr, r.msg + '。'); } catch (e) { if (!e.quiet) { sdr.className = 'bad'; put(sdr, e.message + '。'); } } b.disabled = false; });
  const w = wifiPicker(), wp = F('WiFi 密碼', { name: 'wp', type: 'password' }), wc = F('目前的管理密碼', { name: 'wc', type: 'password' }), pc = F('目前的管理密碼', { name: 'pc', type: 'password', autocomplete: 'current-password' }), pn = F('新密碼', { name: 'pn', type: 'password', autocomplete: 'new-password', minlength: 8 }, '至少 8 個字元。其他裝置會被登出。');
  const key = h('div', { class: 'key' }, s.api_key), bar = h('progress', { max: 1, value: 0, hidden: true, 'aria-label': '更新進度' }), det = (n, ...k) => h('details', {}, h('summary', { style: 'cursor:pointer;min-height:44px;padding:10px 0;font-weight:600' }, n), ...k);
  const upd = btn('選擇更新檔', () => { const i = h('input', { type: 'file', accept: '.bin', onchange: async () => { const f = i.files[0]; if (!f || !await ask('更新 PrintFerry？', `${f.name}。更新約一分鐘，期間請不要拔電。新版無法啟動時會自動退回舊版。`, '開始更新', 'main')) return; const x = new XMLHttpRequest(); upd.disabled = true; bar.hidden = false; x.open('POST', '/api/ota'); x.setRequestHeader('X-XLB', '1'); x.upload.onprogress = e => { bar.value = e.loaded / e.total; }; const done = (m, b) => { upd.disabled = false; bar.hidden = true; toast(m, b); }; x.onload = () => { let j = {}; try { j = JSON.parse(x.responseText); } catch (e) { } done(j.msg || '更新沒有成功', x.status !== 200); }; x.onerror = () => done('傳輸中斷，沒有更新', true); x.send(f); } }); i.click(); });
  const lvl = s.net.rssi > -60 ? '很好' : s.net.rssi > -72 ? '普通' : '偏弱，傳檔會比較慢';
  page.append(...[
    h('h3', {}, 'OrcaSlicer 連線'), h('p', {}, '在 OrcaSlicer 的印表機旁按 WiFi 圖示，類型選 OctoPrint，再填這兩項：'), h('div', { class: 'cols' }, h('div', {}, h('label', {}, '主機名稱、IP 或 URL'), h('div', { class: 'key' }, s.net.ip)), h('div', {}, h('label', {}, 'API 金鑰'), key)),
    end([btn('複製金鑰', () => { const r = document.createRange(); r.selectNodeContents(key); const g = getSelection(); g.removeAllRanges(); g.addRange(r); toast(document.execCommand('copy') ? '已複製' : '請手動複製已選取的文字'); }), btn('換一組金鑰', async b => { if (await ask('換一組 API 金鑰？', '舊的金鑰會立刻失效，OrcaSlicer 要改填新的。', '更換')) save(b, { new_api_key: true }, async () => { key.textContent = (await api('settings')).api_key; }); }, 'text')].flat().reduce((r, b) => (r.append(b), r), h('span', { class: 'row' }))),
    h('h3', {}, '一般'), h('label', { for: 'f-lang' }, '語言'), (() => { const l = langPick(async v => { try { await api('settings', { lang: v }); } catch (e) { } }); l.id = 'f-lang'; return l; })(), h('p', { class: 'hint' }, '手機通知和 Home Assistant 也會用這個語言。'), nm.el, cam.el, end(btn('儲存', b => save(b, { name: nm.i.value, camera: cam.i.value.trim() }, () => { S.name = nm.i.value; S.camera = cam.i.value.trim(); V.brand.textContent = S.name; }), 'main')),
    h('h3', {}, '印表機'), h('p', {}, S.st && S.st.std ? '目前是標準模式：印表機用一般的 Marlin 韌體。可以傳檔、列印、暫停、停止和監控；檔案經序列埠寫進卡片，比較慢。' : S.st && S.st.ready ? '目前是強化模式：印表機用 PrintFerry 強化版韌體，全部功能都可以用。' : '還沒連上印表機。'), h('div', { class: 'cols' }, bx.el, by.el, nm2.el, bm.el, bd.el),
    end(btn('儲存', b => save(b, { bed_x: +bx.i.value, bed_y: +by.i.value, nozzle_max: +nm2.i.value, bed_max: +bm.i.value, baud: +bd.i.value }, poll), 'main')),
    h('h3', {}, '手機通知'), h('p', {}, '印完、沒印完、線材用完或印表機停機時，手機會收到通知。手機先安裝免費的 ntfy App，按「＋」訂閱下面的主題。'), h('label', { class: 'check' }, non, '傳通知到手機'), h('label', { class: 'check' }, fo, '第一層印好時也通知'), h('label', { class: 'check' }, po, '第一層印好和全部印完時附上照片'), h('p', { class: 'hint' }, '照片會經過通知伺服器，拍到什麼就傳什麼。用 ntfy.sh 時大約保留 3 小時。'), sn.el,
    h('label', {}, '訂閱主題'), nt, h('p', { class: 'hint' }, '通知會經過 ntfy.sh（或你自己填的伺服器），內容包含檔名。知道主題的人就看得到通知，請不要公開。'), det('通知伺服器', ns.el),
    h('div', { class: 'row', style: 'margin-top:16px' }, btn('儲存', b => nsave(b, { ntfy_on: non.checked, ntfy_server: ns.i.value.trim(), first_on: fo.checked, photo_on: po.checked, snap: sn.i.value.trim() }), 'main'), btn('傳一則測試通知', async b => { b.disabled = true; try { toast((await api('notify/test', {})).msg); } catch (e) { if (!e.quiet) toast(e.message, true); } b.disabled = false; }), btn('換一個主題', async b => { if (await ask('換一個通知主題？', '手機要重新訂閱新的主題，舊的不會再收到通知。', '更換', 'main')) nsave(b, { ntfy_topic: '', ntfy_on: true }).then(() => { non.checked = true; }); }, 'text')),
    h('h3', {}, '保養提醒'), h('p', {}, '照列印的時數提醒。0 = 不提醒。做完後到「紀錄」頁重新計時。'), h('div', { class: 'cols' }, so.el, sb.el, sz.el), end(btn('儲存', b => save(b, { svc_oil: +so.i.value, svc_belt: +sb.i.value, svc_nozzle: +sz.i.value }), 'main')),
    h('h3', {}, '列印花費'), h('p', {}, '花費 = 線材 + 電費。每捲線材的價格在「紀錄」頁填。'), h('div', { class: 'cols' }, cu.el, wt.el, kw.el), end(btn('儲存', b => save(b, { cur: cu.i.value.trim(), watts: +wt.i.value, kwh: +kw.i.value }), 'main')),
    !(S.st && S.st.std) && [h('h3', {}, 'SD 卡傳檔測試'), h('p', {}, '確認經過 USB 寫進卡片的資料完全正確，並量出實際速度。換卡片或第一次使用時做一次。'), h('div', { class: 'row', style: 'margin:12px 0' }, sdb), sdr],
    ...(S.st && S.st.std ? [h('h3', {}, '印完自動關電源'), h('p', {}, '需要 PrintFerry 強化版韌體。一般的 Marlin 沒辦法確保斷電那一刻沒有人剛好開始列印，所以這裡不提供。')] : [h('h3', {}, '印完自動關電源'), h('p', {}, '印表機插在智慧插座上時，印完、噴頭降到 50° 以下，再過 5 分鐘沒有人操作，就會關掉插座。停止或印壞時不會關。斷電前印表機會先停機；萬一插座沒斷電，要重開印表機才能再用。'), h('label', { class: 'check' }, oo, '印完自動關掉插座'), ou.el, h('div', { class: 'row', style: 'margin-top:16px' }, btn('儲存', b => save(b, { off_on: oo.checked, off_url: ou.i.value.trim() }), 'main'), btn('現在關掉插座', async b => { if (await ask('現在關掉插座？', '印表機會先停機再斷電，之後要重開才能用。這塊板子如果是由印表機供電，也會一起關掉。', '關掉插座')) act('off_now', {}, b); }))]),
    h('h3', {}, 'Home Assistant'), h('label', { class: 'check' }, on, '把狀態和按鈕送到 Home Assistant'), mh.el, h('div', { class: 'cols' }, mp.el, mu.el, mw.el), end(btn('儲存', b => save(b, { mqtt_on: on.checked, mqtt_host: mh.i.value.trim(), mqtt_port: +mp.i.value, mqtt_user: mu.i.value, mqtt_pass: mw.i.value }), 'main')),
    h('h3', {}, '網路與安全'), h('p', {}, `已連上「${s.net.ssid || '熱點'}」，訊號${lvl}。`),
    det('換 WiFi', h('label', { for: 'ssid' }, 'WiFi 名稱'), w.ssid, w.list, w.note, wp.el, wc.el, end(btn('切換 WiFi', b => save(b, { ssid: w.ssid.value, wifi_pass: wp.i.value, password: wc.i.value }), 'main'))),
    det('改管理密碼', pc.el, pn.el, end(btn('更改密碼', b => save(b, { password: pc.i.value, new_password: pn.i.value }, () => { pc.i.value = pn.i.value = ''; }), 'main'))),
    h('h3', {}, '這塊板子'), h('p', { class: 'dim' }, `PrintFerry ${s.sys.version}，已開機 ${mins(s.sys.uptime / 60)}。印表機韌體：${(S.st && S.st.firmware) || '還沒讀到'}。`), bar,
    h('div', { class: 'row', style: 'margin-top:14px' }, upd, btn('重新啟動', async () => { if (await ask('重新啟動 PrintFerry？', '只會重開這塊 WiFi 板子，不影響正在進行的列印。', '重新啟動', 'main')) try { toast((await api('restart', {})).msg); } catch (e) { if (!e.unsaved) return toast(e.message, true); if (await ask('還有紀錄沒存好', '板子的內部儲存寫不進去。現在重新啟動，最近的列印紀錄、佇列、保養和線材用量會遺失。', '還是要重新啟動')) try { toast((await api('restart?force=1', {})).msg); } catch (x) { toast(x.message, true); } } }), btn('登出', async () => { try { await api('logout', {}); } catch (e) { } stopPoll(); gateLogin(); }, 'text'))].flat().filter(Boolean));
  page.querySelectorAll('details')[0].addEventListener('toggle', w.scan, { once: true });
}

// ---------------------------------------------------------------- 開始
async function start() {
  let x; try { x = await api('hello'); } catch (e) { gate(h('h1', {}, '連不到 PrintFerry'), h('p', {}, '請確認和它在同一個 WiFi。正在重試…')); return setTimeout(start, 3000); }
  S.name = x.name || S.name; document.title = S.name; if (!x.configured) return gateSetup(); if (!x.login) return gateLogin();
  try { S.camera = (await api('settings')).camera; const t = await api('temps'); S.temps = t.points.flatMap(p => Array(t.step).fill(p)).slice(-900); } catch (e) { if (e.quiet) return; }
  shell(); uiReady = true; go('job'); poll(); clearInterval(timer); timer = setInterval(() => { if (!document.hidden) poll(); }, 1000);
}
addEventListener('resize', () => uiReady && refresh());
addEventListener('dragover', e => e.preventDefault()); addEventListener('drop', e => e.preventDefault());
start();
