/**
 * Shared floating-popover plumbing used by menus and dropdowns.
 *
 * Popovers are rendered into <body> with `position: fixed` so they are never
 * clipped by scrolling containers, positioned against an anchor element and
 * flipped/clamped to stay inside the viewport. Only one popover is open at a
 * time; outside clicks, Escape, scroll of an ancestor and resize close it.
 */

let current = null;

/** Close the currently open popover (if any). */
export function closePopover({ restoreFocus = false } = {}) {
  if (!current) return;
  const { el, anchor, onClose, cleanup } = current;
  current = null;
  cleanup();
  el.remove();
  anchor.setAttribute('aria-expanded', 'false');
  if (restoreFocus && anchor.isConnected) anchor.focus({ preventScroll: true });
  if (onClose) onClose();
}

/** Position `el` below (or above) `anchor`, aligned start or end. */
export function positionPopover(el, anchor, align = 'start', minWidth = 0) {
  const r = anchor.getBoundingClientRect();
  const vw = window.innerWidth;
  const vh = window.innerHeight;
  el.style.minWidth = `${Math.max(minWidth, 0)}px`;
  el.style.maxHeight = '';
  const pw = el.offsetWidth;
  const ph = el.offsetHeight;
  let left = align === 'end' ? r.right - pw : r.left;
  left = Math.min(Math.max(8, left), vw - pw - 8);
  let top = r.bottom + 6;
  const spaceBelow = vh - r.bottom - 12;
  const spaceAbove = r.top - 12;
  if (ph > spaceBelow && spaceAbove > spaceBelow) {
    const height = Math.min(ph, spaceAbove);
    top = r.top - 6 - height;
    el.style.maxHeight = `${height}px`;
  } else if (ph > spaceBelow) {
    el.style.maxHeight = `${Math.max(120, spaceBelow)}px`;
  }
  el.style.left = `${Math.round(left)}px`;
  el.style.top = `${Math.round(Math.max(8, top))}px`;
}

/**
 * Open a popover element anchored to `anchor`.
 * @param {HTMLElement} el      Popover root (will get the `.popover` class).
 * @param {HTMLElement} anchor  Trigger element (receives aria-expanded).
 * @param {object} [opts]
 * @param {'start'|'end'} [opts.align]
 * @param {boolean} [opts.matchWidth] Make the popover at least as wide as the anchor.
 * @param {() => void} [opts.onClose]
 * @param {(e: KeyboardEvent) => void} [opts.onKeyDown]
 */
export function openPopover(el, anchor, { align = 'start', matchWidth = false, onClose, onKeyDown } = {}) {
  const sameAnchor = current && current.anchor === anchor;
  closePopover();
  if (sameAnchor) return false;
  el.classList.add('popover');
  document.body.append(el);
  anchor.setAttribute('aria-expanded', 'true');
  positionPopover(el, anchor, align, matchWidth ? anchor.offsetWidth : 0);

  const onDocPointer = (e) => {
    if (!el.contains(e.target) && !anchor.contains(e.target)) closePopover();
  };
  const onDocKey = (e) => {
    if (e.key === 'Escape') {
      e.preventDefault();
      e.stopPropagation();
      closePopover({ restoreFocus: true });
    } else if (e.key === 'Tab') {
      closePopover();
    } else if (onKeyDown) {
      onKeyDown(e);
    }
  };
  const onScroll = (e) => {
    if (!el.contains(e.target)) closePopover();
  };
  const onResize = () => closePopover();
  document.addEventListener('pointerdown', onDocPointer, true);
  document.addEventListener('keydown', onDocKey, true);
  window.addEventListener('scroll', onScroll, true);
  window.addEventListener('resize', onResize);
  current = {
    el,
    anchor,
    onClose,
    cleanup() {
      document.removeEventListener('pointerdown', onDocPointer, true);
      document.removeEventListener('keydown', onDocKey, true);
      window.removeEventListener('scroll', onScroll, true);
      window.removeEventListener('resize', onResize);
    },
  };
  return true;
}

/** True when a popover is currently anchored to `anchor`. */
export function isOpenFor(anchor) {
  return !!current && current.anchor === anchor;
}
