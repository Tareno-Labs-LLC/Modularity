/**
 * Toast notifications (bottom-right stack, auto-dismiss, max 4 visible).
 */
import { h } from './dom.js';
import { icon } from '../icons.js';

const MAX_TOASTS = 4;
const TYPE_ICON = { error: 'alert', success: 'check', info: 'info' };

function container() {
  let el = document.getElementById('toasts');
  if (!el) {
    el = h('div', { id: 'toasts', class: 'toasts' });
    document.body.append(el);
  }
  return el;
}

/**
 * Show a toast.
 * @param {string} message
 * @param {object} [opts]
 * @param {'info'|'success'|'error'} [opts.type='info']
 * @param {number} [opts.timeout] ms before auto-dismiss (0 = sticky). Errors default to 7s.
 * @param {{label:string, onClick:Function}} [opts.action] Optional inline action button.
 * @returns {() => void} dismiss function
 */
export function toast(message, { type = 'info', timeout, action } = {}) {
  const root = container();
  const ms = timeout ?? (type === 'error' ? 7000 : 4000);
  const el = h('div', {
    class: `toast toast-${type}`,
    role: type === 'error' ? 'alert' : 'status',
  },
  h('span', { class: 'toast-icon' }, icon(TYPE_ICON[type] || 'info', { size: 16 })),
  h('span', { class: 'toast-msg', text: message }));

  let timer = null;
  const dismiss = () => {
    clearTimeout(timer);
    if (!el.isConnected) return;
    el.classList.add('leaving');
    setTimeout(() => el.remove(), 180);
  };

  if (action) {
    el.append(h('button', {
      class: 'toast-action',
      type: 'button',
      onClick: () => { action.onClick(); dismiss(); },
    }, action.label));
  }
  el.append(h('button', {
    class: 'toast-close', type: 'button', 'aria-label': 'Dismiss notification', onClick: dismiss,
  }, icon('x', { size: 14 })));

  root.append(el);
  while (root.children.length > MAX_TOASTS) root.firstElementChild.remove();
  if (ms > 0) {
    timer = setTimeout(dismiss, ms);
    el.addEventListener('mouseenter', () => clearTimeout(timer));
    el.addEventListener('mouseleave', () => { timer = setTimeout(dismiss, 2500); });
  }
  return dismiss;
}

/** Show an error toast from an Error/ApiError/string, with an optional prefix. */
export function toastError(err, prefix = '') {
  const msg = (err && err.message) || String(err || 'Something went wrong');
  return toast(prefix ? `${prefix}: ${msg}` : msg, { type: 'error' });
}

/** Shorthand for a success toast. */
export function toastSuccess(message, opts = {}) {
  return toast(message, { ...opts, type: 'success' });
}
