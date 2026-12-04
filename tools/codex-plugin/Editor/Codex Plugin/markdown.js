/**
 * Minimal, safe Markdown renderer for Codex replies.
 *
 * Builds DOM nodes directly (never innerHTML), so model output cannot inject
 * markup. Supports fenced code, headings, lists, quotes, rules, GFM tables,
 * and inline code / bold / italic / strikethrough / http(s) links. Unclosed
 * fences render as code so streaming text looks right mid-reply.
 */
import { h } from './phasewear/ui/dom.js';

const FENCE = /^\s*(```+|~~~+)\s*([\w+#.-]*)\s*$/;
const HEADING = /^\s{0,3}(#{1,6})\s+(.*)$/;
const BULLET = /^(\s*)[-*+]\s+(.*)$/;
const ORDERED = /^(\s*)(\d{1,9})[.)]\s+(.*)$/;
const QUOTE = /^\s{0,3}>\s?(.*)$/;
const RULE = /^\s{0,3}([-*_])(\s*\1){2,}\s*$/;
const TABLE_SEP = /^\s*\|?\s*:?-{2,}:?\s*(\|\s*:?-{2,}:?\s*)*\|?\s*$/;

const INLINE = [
  { re: /`([^`\n]+)`/, make: (m) => h('code', { text: m[1] }) },
  { re: /\[([^\]\n]+)\]\((https?:\/\/[^\s)]+)\)/, make: (m) => link(m[2], inline(m[1])) },
  { re: /<(https?:\/\/[^\s>]+)>/, make: (m) => link(m[1], m[1]) },
  { re: /\*\*(?=\S)([^\n]*?\S)\*\*/, make: (m) => h('strong', {}, inline(m[1])) },
  { re: /__(?=\S)([^\n]*?\S)__/, make: (m) => h('strong', {}, inline(m[1])) },
  { re: /~~(?=\S)([^\n]*?\S)~~/, make: (m) => h('del', {}, inline(m[1])) },
  { re: /(^|[^\w*])\*(?=\S)([^*\n]*?\S)\*(?![\w*])/, lead: 1, make: (m) => h('em', {}, inline(m[2])) },
  { re: /(^|[^\w])_(?=\S)([^_\n]*?\S)_(?!\w)/, lead: 1, make: (m) => h('em', {}, inline(m[2])) },
  { re: /(^|[\s(])(https?:\/\/[^\s<>()]+[^\s<>().,;:!?'"])/, lead: 1, make: (m) => link(m[2], m[2]) },
];

function link(href, children) {
  return h('a', { href, target: '_blank', rel: 'noopener noreferrer', title: href }, children);
}

/** Render inline Markdown into an array of nodes/strings. */
export function inline(text) {
  const out = [];
  let rest = text;
  while (rest) {
    let best = null;
    for (const rule of INLINE) {
      const m = rule.re.exec(rest);
      if (!m) continue;
      const start = m.index + (rule.lead ? m[rule.lead].length : 0);
      if (!best || start < best.start) best = { rule, m, start };
    }
    if (!best) { out.push(rest); break; }
    if (best.start > 0) out.push(rest.slice(0, best.start));
    out.push(best.rule.make(best.m));
    rest = rest.slice(best.m.index + best.m[0].length);
  }
  return out;
}

function splitRow(line) {
  let row = line.trim();
  if (row.startsWith('|')) row = row.slice(1);
  if (row.endsWith('|') && !row.endsWith('\\|')) row = row.slice(0, -1);
  return row.split(/(?<!\\)\|/).map((cell) => cell.trim().replace(/\\\|/g, '|'));
}

function isBlockStart(line, next) {
  return FENCE.test(line) || HEADING.test(line) || BULLET.test(line) || ORDERED.test(line)
    || QUOTE.test(line) || RULE.test(line) || (line.includes('|') && next !== undefined && TABLE_SEP.test(next));
}

/**
 * Render a Markdown document.
 * @param {string} source
 * @returns {DocumentFragment}
 */
export function renderMarkdown(source) {
  const lines = source.replace(/\r\n?/g, '\n').split('\n');
  const frag = document.createDocumentFragment();
  let i = 0;
  while (i < lines.length) {
    const line = lines[i];
    if (!line.trim()) { i += 1; continue; }

    const fence = FENCE.exec(line);
    if (fence) {
      const body = [];
      const indent = line.match(/^\s*/)[0].length;
      i += 1;
      while (i < lines.length && !lines[i].trim().startsWith(fence[1])) {
        const raw = lines[i++];
        body.push(raw.slice(Math.min(indent, raw.match(/^\s*/)[0].length)));
      }
      i += 1;
      const code = h('code', { text: body.join('\n') });
      if (fence[2]) code.dataset.lang = fence[2];
      frag.append(h('pre', { class: 'md-code' }, code));
      continue;
    }

    const heading = HEADING.exec(line);
    if (heading) {
      const level = Math.min(6, heading[1].length + 2);
      frag.append(h(`h${level}`, { class: 'md-h' }, inline(heading[2].replace(/(^|\s)#+\s*$/, '').trim())));
      i += 1;
      continue;
    }

    if (RULE.test(line)) { frag.append(h('hr')); i += 1; continue; }

    if (line.includes('|') && i + 1 < lines.length && TABLE_SEP.test(lines[i + 1])) {
      const head = splitRow(line);
      i += 2;
      const rows = [];
      while (i < lines.length && lines[i].includes('|') && lines[i].trim()) rows.push(splitRow(lines[i++]));
      frag.append(h('div', { class: 'md-table' }, h('table', {},
        h('thead', {}, h('tr', {}, head.map((cell) => h('th', {}, inline(cell))))),
        h('tbody', {}, rows.map((row) => h('tr', {}, head.map((_, c) => h('td', {}, inline(row[c] || '')))))))));
      continue;
    }

    if (QUOTE.test(line)) {
      const body = [];
      while (i < lines.length && QUOTE.test(lines[i])) body.push(QUOTE.exec(lines[i++])[1]);
      frag.append(h('blockquote', {}, renderMarkdown(body.join('\n'))));
      continue;
    }

    const bullet = BULLET.exec(line);
    const ordered = ORDERED.exec(line);
    if (bullet || ordered) {
      const pattern = bullet ? BULLET : ORDERED;
      const list = h(bullet ? 'ul' : 'ol', {});
      if (ordered && ordered[2] !== '1') list.setAttribute('start', ordered[2]);
      let item = null;
      while (i < lines.length) {
        const m = pattern.exec(lines[i]);
        if (m) {
          const indent = m[1].replace(/\t/g, '  ').length;
          item = h('li', { class: indent >= 2 ? 'md-nested' : null }, inline(bullet ? m[2] : m[3]));
          list.append(item);
          i += 1;
        } else if (item && lines[i].trim() && /^\s{2,}/.test(lines[i]) && !isBlockStart(lines[i].trim())) {
          item.append(' ', ...inline(lines[i].trim()));
          i += 1;
        } else {
          break;
        }
      }
      frag.append(list);
      continue;
    }

    const para = [];
    while (i < lines.length && lines[i].trim() && (para.length === 0 || !isBlockStart(lines[i], lines[i + 1]))) {
      para.push(lines[i].trim());
      i += 1;
    }
    frag.append(h('p', {}, inline(para.join('\n'))));
  }
  return frag;
}
