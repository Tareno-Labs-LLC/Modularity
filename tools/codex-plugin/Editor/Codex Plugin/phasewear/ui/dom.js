/**
 * Small DOM + formatting helpers shared by every module.
 */

/** Element properties that must be assigned as properties rather than attributes. */
const PROPS = new Set(['value', 'checked', 'disabled', 'textContent', 'htmlFor', 'tabIndex', 'hidden', 'title', 'placeholder', 'type', 'id']);

/**
 * Hyperscript-style element factory.
 *
 * - `class`, `dataset`, `style` (object), `html`, `text` are handled specially.
 * - `onXxx` function props become event listeners.
 * - `true` booleans become empty attributes; `null`/`false`/`undefined` are skipped.
 *
 * @param {string} tag
 * @param {object} [props]
 * @param {...any} children Strings, Nodes, arrays (flattened) or null.
 * @returns {HTMLElement}
 */
export function h(tag, props = {}, ...children) {
  const el = document.createElement(tag);
  for (const [key, val] of Object.entries(props || {})) {
    if (val == null || val === false) continue;
    if (key === 'class') el.className = val;
    else if (key === 'dataset') Object.assign(el.dataset, val);
    else if (key === 'style' && typeof val === 'object') Object.assign(el.style, val);
    else if (key === 'html') el.innerHTML = val;
    else if (key === 'text') el.textContent = val;
    else if (key.startsWith('on') && typeof val === 'function') el.addEventListener(key.slice(2).toLowerCase(), val);
    else if (PROPS.has(key)) el[key] = val;
    else if (val === true) el.setAttribute(key, '');
    else el.setAttribute(key, String(val));
  }
  append(el, children);
  return el;
}

/** Append children (strings, nodes, nested arrays, nullish skipped). */
export function append(parent, children) {
  for (const child of [children].flat(Infinity)) {
    if (child == null || child === false) continue;
    parent.append(child instanceof Node ? child : document.createTextNode(String(child)));
  }
  return parent;
}

/** Remove all children of an element, then optionally append new ones. */
export function replaceChildren(el, ...children) {
  el.replaceChildren();
  return append(el, children);
}

/** Clamp a number into [min, max]. */
export function clamp(v, min, max) {
  return Math.min(max, Math.max(min, v));
}

/** Trailing-edge debounce. The returned function has a `.flush()` method. */
export function debounce(fn, ms) {
  let timer = null;
  let lastArgs = null;
  const run = () => { timer = null; fn(...lastArgs); };
  const wrapped = (...args) => {
    lastArgs = args;
    clearTimeout(timer);
    timer = setTimeout(run, ms);
  };
  wrapped.flush = () => { if (timer) { clearTimeout(timer); run(); } };
  return wrapped;
}

/** Format seconds as m:ss (or h:mm:ss). Non-finite values render as 0:00. */
export function fmtTime(sec) {
  if (!Number.isFinite(sec) || sec < 0) sec = 0;
  const s = Math.floor(sec);
  const hours = Math.floor(s / 3600);
  const mins = Math.floor((s % 3600) / 60);
  const secs = String(s % 60).padStart(2, '0');
  return hours ? `${hours}:${String(mins).padStart(2, '0')}:${secs}` : `${mins}:${secs}`;
}

/** Format an elapsed duration compactly: "8s", "1m 05s", "1h 02m". */
export function fmtElapsed(sec) {
  if (!Number.isFinite(sec) || sec < 0) return '0s';
  const s = Math.floor(sec);
  if (s < 60) return `${s}s`;
  if (s < 3600) return `${Math.floor(s / 60)}m ${String(s % 60).padStart(2, '0')}s`;
  return `${Math.floor(s / 3600)}h ${String(Math.floor((s % 3600) / 60)).padStart(2, '0')}m`;
}

/** Format an ISO timestamp as M/D/YYYY (local time). */
export function fmtDate(iso) {
  const d = iso ? new Date(iso) : null;
  if (!d || Number.isNaN(d.getTime())) return '—';
  return `${d.getMonth() + 1}/${d.getDate()}/${d.getFullYear()}`;
}

/** Format an ISO timestamp as a short relative/locale time for job lists. */
export function fmtWhen(iso) {
  const d = iso ? new Date(iso) : null;
  if (!d || Number.isNaN(d.getTime())) return '';
  const diff = (Date.now() - d.getTime()) / 1000;
  if (diff < 60) return 'just now';
  if (diff < 3600) return `${Math.floor(diff / 60)} min ago`;
  if (diff < 86400) return `${Math.floor(diff / 3600)} h ago`;
  return fmtDate(iso);
}

/** 32-bit FNV-1a string hash. */
export function hashStr(str) {
  let h32 = 0x811c9dc5;
  for (let i = 0; i < str.length; i++) {
    h32 ^= str.charCodeAt(i);
    h32 = Math.imul(h32, 0x01000193);
  }
  return h32 >>> 0;
}

/** True when keyboard events from this target should be treated as typing. */
export function isTypingTarget(target) {
  if (!(target instanceof Element)) return false;
  if (target.isContentEditable) return true;
  const tag = target.tagName;
  if (tag === 'TEXTAREA' || tag === 'SELECT') return true;
  if (tag === 'INPUT') {
    const type = (target.getAttribute('type') || 'text').toLowerCase();
    return !['button', 'checkbox', 'radio', 'submit', 'reset'].includes(type);
  }
  return false;
}

/** Safe localStorage JSON accessors (storage may be unavailable). */
export const storage = {
  get(key, fallback = null) {
    try {
      const raw = localStorage.getItem(key);
      return raw == null ? fallback : JSON.parse(raw);
    } catch {
      return fallback;
    }
  },
  set(key, value) {
    try {
      localStorage.setItem(key, JSON.stringify(value));
    } catch {
      /* storage full or blocked: draft persistence is best-effort */
    }
  },
};

/**
 * Deep-merge saved values over defaults, keeping only keys present in defaults
 * and only when the saved value has the same primitive type.
 */
export function mergeDefaults(defaults, saved) {
  if (!saved || typeof saved !== 'object') return structuredClone(defaults);
  const out = structuredClone(defaults);
  for (const key of Object.keys(defaults)) {
    const def = defaults[key];
    const val = saved[key];
    if (val === undefined) continue;
    if (def && typeof def === 'object' && !Array.isArray(def)) out[key] = mergeDefaults(def, val);
    else if (def === null || typeof def === typeof val) out[key] = val;
  }
  return out;
}

/** Copy text to the clipboard, falling back to a hidden textarea. */
export async function copyText(text) {
  try {
    await navigator.clipboard.writeText(text);
    return true;
  } catch {
    const ta = h('textarea', { style: { position: 'fixed', opacity: '0', top: '0' } });
    ta.value = text;
    document.body.append(ta);
    ta.select();
    let ok = false;
    try { ok = document.execCommand('copy'); } catch { ok = false; }
    ta.remove();
    return ok;
  }
}

/** Trigger a browser download of a same-origin URL. */
export function downloadUrl(url, filename = '') {
  const a = h('a', { href: url, download: filename || true, style: { display: 'none' } });
  document.body.append(a);
  a.click();
  a.remove();
}

/** Create a small inline spinner element. */
export function spinner(className = '') {
  return h('span', { class: `spinner ${className}`.trim(), 'aria-hidden': 'true' });
}

/** Unique id generator for label/aria wiring. */
let uidCounter = 0;
export function uid(prefix = 'pw') {
  uidCounter += 1;
  return `${prefix}-${uidCounter}`;
}

/** Pluralise a count: plural(3, 'track') → "3 tracks". */
export function plural(n, word) {
  return `${n} ${word}${n === 1 ? '' : 's'}`;
}
