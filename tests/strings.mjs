// 找出程式裡所有給使用者看的中文，供英文字典檢查用
import { readFileSync } from 'node:fs';
export const CJK = /[\u3400-\u9fff\uff01-\uff5e\u3000-\u303f]/;
// 走過 JS 原始碼，回傳每個字串；樣板裡的 ${…} 換成 {}，裡面的字串另外列出
export function jsStrings(src) {
  const out = []; let i = 0;
  const code = end => {
    let last = '';
    while (i < src.length) {
      const c = src[i];
      if (c === end && end) { i++; return; }
      if (c === '/' && src[i + 1] === '/') { while (i < src.length && src[i] !== '\n') i++; continue; }
      if (c === '/' && src[i + 1] === '*') { i = src.indexOf('*/', i) + 2; continue; }
      if (c === '/' && /[(,=:[!&|?{};\n]|^$/.test(last)) { i++; let set = false; while (src[i] !== '/' || set) { if (src[i] === '\\') i++; else if (src[i] === '[') set = true; else if (src[i] === ']') set = false; i++; } i++; last = '/'; continue; }
      if (c === "'" || c === '"') { let s = ''; i++; while (src[i] !== c) { if (src[i] === '\\') i++; s += src[i++]; } i++; out.push(s); last = c; continue; }
      if (c === '`') { let s = ''; i++; while (src[i] !== '`') { if (src[i] === '\\') { i++; s += src[i++]; } else if (src[i] === '$' && src[i + 1] === '{') { i += 2; code('}'); s += '{}'; } else s += src[i++]; } i++; out.push(s); last = c; continue; }
      if (c === '{') { i++; code('}'); last = '}'; continue; }
      if (!/\s/.test(c)) last = c; i++;
    }
  };
  code(''); return out.filter(s => CJK.test(s));
}
export function cStrings(src) {
  const out = []; let i = 0;
  while (i < src.length) {
    const c = src[i];
    if (c === '/' && src[i + 1] === '/') { while (i < src.length && src[i] !== '\n') i++; }
    else if (c === '/' && src[i + 1] === '*') i = src.indexOf('*/', i) + 2;
    else if (c === "'") { i++; while (src[i] !== "'") { if (src[i] === '\\') i++; i++; } i++; }
    else if (c === '"') { let s = ''; i++; while (src[i] !== '"') { if (src[i] === '\\') { i++; s += src[i] === 'n' ? '\n' : src[i]; i++; } else s += src[i++]; } i++; out.push(s.replace(/%[-+0-9.]*(?:ll|l|z)?[dufgsxXc]/g, '{}').replace(/%%/g, '%')); }
    else i++;
  }
  return out.filter(s => CJK.test(s));
}
export const files = { js: ['web/app.js'], c: ['core/app.cpp', 'core/stock.cpp', 'core/api.cpp', 'core/printer.cpp', 'core/gcode_scan.cpp', 'core/multipart.cpp', 'core/testprint.cpp', 'core/util.cpp', 'main/plat.cpp', 'main/httpd.cpp', 'main/usb_link.cpp', 'main/uart_link.cpp'] };
if (process.argv[1].endsWith('strings.mjs')) for (const [k, l] of Object.entries(files)) for (const f of l) { let t; try { t = readFileSync(f, 'utf8'); } catch { continue; } console.log('## ' + f); for (const s of new Set((k === 'js' ? jsStrings : cStrings)(t))) console.log(s); }
