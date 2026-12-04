/**
 * Form controls: toggle switch, range slider, segmented control, collapsible
 * card, disclosure, labelled field and number input. All are custom-styled but
 * built on native semantics (button[role=switch], input[type=range], radios).
 */
import { h, uid, clamp } from './dom.js';
import { icon } from '../icons.js';

/**
 * Toggle switch (purple track, white knob).
 * @returns {{el: HTMLButtonElement, set: (v:boolean) => void, readonly checked: boolean}}
 */
export function toggle({ checked = false, onChange, label = '', id } = {}) {
  let on = !!checked;
  const el = h('button', {
    type: 'button', role: 'switch', class: 'switch', id,
    'aria-checked': String(on), 'aria-label': label || null,
  }, h('span', { class: 'switch-knob' }));
  const set = (v) => { on = !!v; el.setAttribute('aria-checked', String(on)); };
  el.addEventListener('click', () => { set(!on); onChange?.(on); });
  return { el, set, get checked() { return on; } };
}

/**
 * Range slider with a filled track. `onInput` fires continuously, `onChange` on release.
 * @returns {{el: HTMLInputElement, setValue: Function, setDisabled: Function, setRange: Function}}
 */
export function slider({ min = 0, max = 100, step = 1, value = 0, onInput, onChange, label = '', id, valueText } = {}) {
  const el = h('input', {
    type: 'range', class: 'range', id, min: String(min), max: String(max), step: String(step),
    'aria-label': label || null,
  });
  el.value = String(value);
  const paint = () => {
    const lo = Number(el.min);
    const hi = Number(el.max);
    const pct = hi > lo ? ((Number(el.value) - lo) / (hi - lo)) * 100 : 0;
    el.style.setProperty('--pct', `${clamp(pct, 0, 100)}%`);
    if (valueText) el.setAttribute('aria-valuetext', valueText(Number(el.value)));
  };
  el.addEventListener('input', () => { paint(); onInput?.(Number(el.value)); });
  el.addEventListener('change', () => onChange?.(Number(el.value)));
  paint();
  return {
    el,
    setValue(v) { el.value = String(v); paint(); },
    setDisabled(d) { el.disabled = !!d; },
    setRange(lo, hi) { el.min = String(lo); el.max = String(hi); paint(); },
  };
}

/**
 * Segmented control implemented as a radiogroup with roving tabindex.
 * @param {{options: {value:any,label:string,icon?:string}[], value:any, onChange?:Function, label?:string, className?:string}} cfg
 * @returns {{el: HTMLElement, setValue: Function, readonly value: any}}
 */
export function segmented({ options, value, onChange, label = '', className = '' }) {
  let current = value;
  const el = h('div', { class: `seg ${className}`.trim(), role: 'radiogroup', 'aria-label': label || null });
  const buttons = options.map((opt) => {
    const b = h('button', {
      type: 'button', role: 'radio', class: 'seg-btn',
      onClick: () => select(opt.value, true),
    }, opt.icon ? icon(opt.icon, { size: 14 }) : null, h('span', { text: opt.label }));
    b._value = opt.value;
    el.append(b);
    return b;
  });
  const sync = () => {
    for (const b of buttons) {
      const on = b._value === current;
      b.setAttribute('aria-checked', String(on));
      b.tabIndex = on ? 0 : -1;
    }
    if (!buttons.some((b) => b._value === current) && buttons[0]) buttons[0].tabIndex = 0;
  };
  const select = (v, fire) => {
    const changed = v !== current;
    current = v;
    sync();
    if (fire && changed) onChange?.(v);
  };
  el.addEventListener('keydown', (e) => {
    const dir = { ArrowRight: 1, ArrowDown: 1, ArrowLeft: -1, ArrowUp: -1 }[e.key];
    if (!dir) return;
    e.preventDefault();
    const idx = buttons.findIndex((b) => b._value === current);
    const next = buttons[(idx + dir + buttons.length) % buttons.length];
    select(next._value, true);
    next.focus();
  });
  sync();
  return { el, setValue: (v) => select(v, false), get value() { return current; } };
}

/**
 * Collapsible card with icon, title, optional header extras and a chevron.
 * Header extras (e.g. a Vocals toggle) sit outside the disclosure button so
 * interactive elements are never nested.
 * @returns {{el: HTMLElement, body: HTMLElement, setOpen: (v:boolean) => void}}
 */
export function card({ icon: iconName, title, open = true, onToggle, extra = null, className = '' }) {
  const bodyId = uid('card');
  const chevron = icon('chevronDown', { size: 16, className: 'card-chev' });
  const trigger = h('button', {
    type: 'button', class: 'card-trigger', 'aria-expanded': String(open), 'aria-controls': bodyId,
  }, iconName ? icon(iconName, { size: 16, className: 'card-icon' }) : null, h('span', { class: 'card-title', text: title }));
  const chevBtn = h('button', {
    type: 'button', class: 'icon-btn card-chev-btn', 'aria-label': `Toggle ${title}`,
    'aria-expanded': String(open), 'aria-controls': bodyId, tabIndex: -1,
  }, chevron);
  const body = h('div', { class: 'card-body', id: bodyId, hidden: !open });
  const el = h('section', { class: `card ${open ? 'open' : ''} ${className}`.trim() },
    h('div', { class: 'card-head' }, trigger, extra ? h('div', { class: 'card-extra' }, extra) : null, chevBtn),
    body);
  const setOpen = (v) => {
    el.classList.toggle('open', v);
    body.hidden = !v;
    trigger.setAttribute('aria-expanded', String(v));
    chevBtn.setAttribute('aria-expanded', String(v));
  };
  const flip = () => { const v = body.hidden; setOpen(v); onToggle?.(v); };
  trigger.addEventListener('click', flip);
  chevBtn.addEventListener('click', flip);
  return { el, body, setOpen };
}

/**
 * Inline disclosure ("Advanced") with a chevron button.
 * @returns {{el: HTMLElement, body: HTMLElement}}
 */
export function disclosure({ title, open = false, onToggle, iconName = 'settings' }) {
  const bodyId = uid('disc');
  const btn = h('button', {
    type: 'button', class: 'disc-btn', 'aria-expanded': String(open), 'aria-controls': bodyId,
  }, icon(iconName, { size: 15 }), h('span', { text: title }), icon('chevronDown', { size: 14, className: 'disc-chev' }));
  const body = h('div', { class: 'disc-body', id: bodyId, hidden: !open });
  const el = h('div', { class: `disc ${open ? 'open' : ''}` }, btn, body);
  btn.addEventListener('click', () => {
    const v = body.hidden;
    body.hidden = !v;
    el.classList.toggle('open', v);
    btn.setAttribute('aria-expanded', String(v));
    onToggle?.(v);
  });
  return { el, body };
}

/**
 * Labelled field wrapper. If `control` is a form element without an id, one is assigned
 * and the label is wired with `for`; otherwise the label names the control via aria-labelledby.
 */
export function field(labelText, control, { hint = '', trailing = null, className = '' } = {}) {
  const ctrl = control instanceof HTMLElement ? control : control.el;
  if (!ctrl.id) ctrl.id = uid('f');
  const labelId = uid('lbl');
  const isNative = ['INPUT', 'TEXTAREA', 'SELECT'].includes(ctrl.tagName);
  const lbl = h(isNative ? 'label' : 'span', { class: 'field-label', id: labelId, htmlFor: isNative ? ctrl.id : null }, labelText);
  if (!isNative && !ctrl.getAttribute('aria-label')) ctrl.setAttribute('aria-labelledby', labelId);
  return h('div', { class: `field ${className}`.trim() },
    h('div', { class: 'field-head' }, lbl, trailing),
    ctrl,
    hint ? h('p', { class: 'field-hint', text: hint }) : null);
}

/**
 * Number input that commits on change/blur and clamps into range.
 * Non-numeric input reverts to the previous value.
 */
export function numberInput({ value = 0, min = -Infinity, max = Infinity, step = 1, onChange, placeholder = '', label = '', className = '' } = {}) {
  const el = h('input', {
    type: 'number', class: `input input-num ${className}`.trim(), step: String(step), placeholder,
    inputmode: step < 1 ? 'decimal' : 'numeric', 'aria-label': label || null,
  });
  if (Number.isFinite(min)) el.min = String(min);
  if (Number.isFinite(max)) el.max = String(max);
  el.value = String(value);
  let last = Number(value);
  el.addEventListener('change', () => {
    const n = Number(el.value);
    if (el.value === '' || !Number.isFinite(n)) { el.value = String(last); return; }
    last = clamp(n, min, max);
    el.value = String(last);
    onChange?.(last);
  });
  return { el, setValue(v) { last = Number(v); el.value = String(v); } };
}
