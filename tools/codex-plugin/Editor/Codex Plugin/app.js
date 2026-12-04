/**
 * Codex Plugin companion UI, built on the Phasewear UI kit (./phasewear).
 *
 * Talks to codex_plugin.py over the session-token API: /account, /limits,
 * /models, /settings, /run (NDJSON stream), /stop, /new, /login.
 */
import { h, replaceChildren, spinner } from './phasewear/ui/dom.js';
import { icon } from './phasewear/icons.js';
import { openPopover, closePopover, positionPopover, isOpenFor } from './phasewear/ui/popover.js';
import { slider } from './phasewear/ui/controls.js';
import { toastError } from './phasewear/ui/toast.js';
import { renderMarkdown } from './markdown.js';

const $ = (id) => document.getElementById(id);
const token = location.hash.slice(1);
const headers = { 'X-Modularity-Session': token, 'Content-Type': 'application/json' };

const EFFORT_LABELS = {
  none: 'None', minimal: 'Minimal', low: 'Low', medium: 'Medium', high: 'High', xhigh: 'Extra high', max: 'Max', ultra: 'Ultra',
};
const SUGGESTIONS = [
  'Summarize how this project is organized',
  'Why might my ModuCPP scripts fail to compile?',
  'Find scenes or assets that look unused',
];
/** [in-progress verb, finished verb, icon] per tool action reported by the companion. */
const ACTIONS = {
  read: ['Reading', 'Read', 'fileText'],
  list: ['Listing', 'Listed', 'folder'],
  search: ['Searching for', 'Searched for', 'search'],
  run: ['Running', 'Ran', 'terminal'],
  edit: ['Editing', 'Edited', 'filePen'],
  web: ['Searching the web for', 'Searched the web for', 'globe'],
  open: ['Opening', 'Opened', 'link'],
  find: ['Finding', 'Found', 'search'],
  tool: ['Calling', 'Called', 'plug'],
};
const MONO_ACTIONS = new Set(['read', 'list', 'run', 'edit']);

const state = {
  signedIn: false,
  checking: false,
  accountChecked: false,
  active: false,
  plan: '',
  limits: null,
  limitsError: '',
  catalog: [],
  catalogError: '',
  catalogLoading: false,
  selection: { model: null, effort: null, fast: false },
};

/* ---------------- helpers ---------------- */

/** Fill every `[data-icon]` placeholder in static markup with a Phasewear icon. */
function hydrateIcons(root = document) {
  for (const slot of root.querySelectorAll('[data-icon]:empty')) {
    slot.append(icon(slot.dataset.icon, {
      size: Number(slot.dataset.size) || 16,
      stroke: Number(slot.dataset.stroke) || 1.5,
      filled: slot.hasAttribute('data-filled'),
    }));
  }
}

function ico(name, opts = {}) {
  return h('span', { 'data-icon': name, 'aria-hidden': 'true' }, icon(name, { size: 15, ...opts }));
}

async function api(path, options = {}) {
  const response = await fetch(path, { ...options, headers });
  if (!response.ok) {
    let message = `${response.status} ${response.statusText}`.trim();
    try { message = (await response.json()).error || message; } catch { /* non-JSON error body */ }
    throw new Error(message);
  }
  return response;
}

const prettyModel = (name) => String(name || '').replace(/-(?=[A-Z][a-z])/g, ' ');
const effortLabel = (id) => EFFORT_LABELS[id] || (id ? id[0].toUpperCase() + id.slice(1) : '');

function resolvedModel() {
  const { catalog, selection } = state;
  if (selection.model) return catalog.find((m) => m.id === selection.model) || null;
  return catalog.find((m) => m.isDefault) || catalog[0] || null;
}

function resolvedEffort(model = resolvedModel()) {
  return state.selection.effort || model?.defaultEffort || null;
}

/* ---------------- conversation ---------------- */

const conversation = $('conversation');
const messages = $('messages');
const welcome = $('welcome');

function nearBottom() {
  return conversation.scrollHeight - conversation.scrollTop - conversation.clientHeight < 90;
}

/** Keep the newest content in view, unless the reader scrolled up or a popover is open. */
function follow(wasNearBottom) {
  if (!wasNearBottom) return;
  if (isOpenFor($('modelButton')) || isOpenFor($('accountButton'))) return;
  conversation.scrollTop = conversation.scrollHeight;
}

function addUserMessage(text) {
  welcome.hidden = true;
  messages.append(h('div', { class: 'msg-user', text }));
  conversation.scrollTop = conversation.scrollHeight;
}

function noticeRow(text, kind = 'info') {
  return h('div', { class: `notice-row ${kind}`, role: kind === 'error' ? 'alert' : 'status' },
    ico(kind === 'error' ? 'alert' : 'info', { size: 14 }), h('span', { text }));
}

/** One Codex reply: interleaved Markdown blocks and tool activity groups. */
function createReply() {
  const el = h('article', { class: 'msg-codex', 'aria-label': 'Codex reply' });
  const thinking = h('div', { class: 'thinking' }, spinner(), h('span', { text: 'Thinking' }));
  el.append(thinking);
  messages.append(el);

  let block = null;
  let text = '';
  let group = null;
  let frame = 0;
  const rows = new Map();

  const settle = () => thinking.remove();
  const paint = () => {
    frame = 0;
    if (!block) return;
    const stick = nearBottom();
    replaceChildren(block, renderMarkdown(text));
    follow(stick);
  };

  return {
    el,
    text(delta) {
      settle();
      if (!block) {
        delta = delta.replace(/^\n+/, '');
        if (!delta) return;
        block = h('div', { class: 'md' });
        text = '';
        el.append(block);
        group = null;
      }
      text += delta;
      if (!frame) frame = requestAnimationFrame(paint);
    },
    tool(value) {
      settle();
      const stick = nearBottom();
      let row = rows.get(value.id);
      if (!row) {
        if (!group) {
          group = h('div', { class: 'tools' });
          el.append(group);
          if (frame) { cancelAnimationFrame(frame); paint(); }
          block = null;
        }
        row = h('div', { class: 'tool-row' });
        row._group = group;
        rows.set(value.id, row);
        group.append(row);
        collapseGroup(group);
      }
      renderToolRow(row, value);
      follow(stick);
    },
    notice(textValue, kind) {
      settle();
      if (frame) { cancelAnimationFrame(frame); paint(); }
      el.append(noticeRow(textValue, kind));
      block = null;
      group = null;
      follow(true);
    },
    finish() {
      settle();
      if (frame) { cancelAnimationFrame(frame); paint(); }
      for (const row of rows.values()) {
        if (row.classList.contains('live')) renderToolRow(row, { ...row._value, status: 'completed' });
      }
    },
  };
}

function renderToolRow(row, value) {
  row._value = value;
  const [doing, done, iconName] = ACTIONS[value.action] || ACTIONS.tool;
  const live = value.status === 'inProgress' || value.status === 'started';
  const failed = value.status === 'failed' || value.status === 'declined' || (value.exitCode != null && value.exitCode !== 0);
  row.classList.toggle('live', live);
  row.classList.toggle('failed', failed);
  const detail = value.detail || value.name || '';
  let status = '';
  if (value.status === 'declined') status = 'declined';
  else if (value.exitCode != null && value.exitCode !== 0) status = `exit ${value.exitCode}`;
  else if (value.status === 'failed') status = 'failed';
  row.title = detail;
  replaceChildren(row,
    live ? spinner() : ico(failed ? 'alert' : iconName, { size: 14 }),
    h('span', { class: 'tool-verb', text: live ? doing : done }),
    detail ? h('span', { class: `tool-detail${MONO_ACTIONS.has(value.action) ? ' mono' : ''}`, text: detail }) : null,
    status ? h('span', { class: 'tool-status', text: status }) : null);
}

/** Long runs of tool rows fold down to the last three with a "Show N earlier" toggle. */
function collapseGroup(group) {
  const count = group.querySelectorAll('.tool-row').length;
  let toggle = group.querySelector('.tools-toggle');
  if (count <= 5) return;
  if (!toggle) {
    toggle = h('button', { type: 'button', class: 'tools-toggle', 'aria-expanded': 'false' });
    toggle.addEventListener('click', () => {
      const open = group.classList.toggle('collapsed') === false;
      toggle.setAttribute('aria-expanded', String(open));
      labelToggle(group, toggle);
    });
    group.prepend(toggle);
    group.classList.add('collapsed');
  }
  labelToggle(group, toggle);
}

function labelToggle(group, toggle) {
  const hidden = group.querySelectorAll('.tool-row').length - 3;
  const collapsed = group.classList.contains('collapsed');
  replaceChildren(toggle, ico('chevronDown', { size: 13 }),
    h('span', { text: collapsed ? `Show ${hidden} earlier action${hidden === 1 ? '' : 's'}` : 'Show fewer actions' }));
}

/* ---------------- account & usage ---------------- */

function renderStatus() {
  $('send').disabled = state.active || !state.signedIn || !$('prompt').value.trim();
  $('send').hidden = state.active;
  $('stop').hidden = !state.active;
  $('new').disabled = state.active;
}

function windowLabel(mins) {
  if (!mins) return 'Usage window';
  if (mins >= 1440 && mins % 1440 === 0) return `${mins / 1440}d window`;
  if (mins >= 60) return `${Math.round((mins / 60) * 10) / 10}h window`;
  return `${mins}m window`;
}

function accountPanel() {
  const account = h('section', { class: 'panel-section' },
    h('div', { class: 'panel-label', text: 'Account' }),
    h('div', { class: 'panel-value', text: !state.accountChecked ? 'Checking account…' : state.signedIn ? `ChatGPT${state.plan ? ` · ${state.plan}` : ''}` : 'Signed out' }));
  if (state.accountChecked && !state.signedIn) {
    if (state.loginUrl) {
      account.append(h('a', { class: 'btn btn-primary', href: state.loginUrl, target: '_blank', rel: 'noopener noreferrer' },
        icon('externalLink', { size: 15 }), 'Open ChatGPT sign-in'));
    } else {
      account.append(h('button', { type: 'button', class: 'btn btn-primary', onClick: login },
        icon('user', { size: 15 }), 'Sign in with ChatGPT'));
    }
  }

  const usage = h('section', { class: 'panel-section' }, h('div', { class: 'panel-label', text: 'Subscription usage' }));
  if (!state.signedIn) usage.append(h('div', { class: 'muted', text: 'Sign in to see available limits.' }));
  else if (state.limitsError) usage.append(h('div', { class: 'muted', text: 'Limits are currently unavailable.' }));
  else if (!state.limits) usage.append(h('div', { class: 'muted', text: 'Checking subscription limits…' }));
  else if (!state.limits.length) usage.append(h('div', { class: 'muted', text: 'No limit windows reported.' }));
  else {
    for (const win of state.limits) {
      const used = Math.max(0, Math.min(100, Number(win.usedPercent || 0)));
      const label = windowLabel(Number(win.windowDurationMins || 0));
      usage.append(h('div', { class: 'usage-row' },
        h('div', { class: 'usage-head' }, h('span', { text: label }), h('span', { text: `${Math.round(used)}% used` })),
        h('div', {
          class: `meter${used >= 100 ? ' full' : used >= 80 ? ' warn' : ''}`,
          role: 'meter', 'aria-label': label, 'aria-valuemin': '0', 'aria-valuemax': '100', 'aria-valuenow': String(Math.round(used)),
        }, h('span', { style: { width: `${used}%` } })),
        win.resetsAt ? h('div', { class: 'usage-reset', text: `Resets ${new Date(win.resetsAt * 1000).toLocaleString()}` }) : null));
    }
  }
  return [account, usage];
}

let accountPop = null;
function openAccount() {
  const anchor = $('accountButton');
  accountPop = h('div', { class: 'panel-pop', role: 'dialog', 'aria-label': 'Account and usage' }, accountPanel());
  openPopover(accountPop, anchor, { align: 'end', onClose: () => { accountPop = null; } });
}

function refreshAccountPop() {
  if (!accountPop || !accountPop.isConnected) return;
  replaceChildren(accountPop, accountPanel());
  positionPopover(accountPop, $('accountButton'), 'end');
}

async function login() {
  try {
    const { url } = await (await api('/login', { method: 'POST' })).json();
    const link = new URL(url);
    if (link.protocol !== 'https:' || !['auth.openai.com', 'chatgpt.com'].includes(link.hostname)) throw new Error('Unexpected sign-in address.');
    state.loginUrl = link.href;
    refreshAccountPop();
  } catch (failure) { toastError(failure); }
}

async function refresh() {
  if (!token || state.checking) return;
  state.checking = true;
  try {
    const info = await (await api('/account')).json();
    state.signedIn = info.signedIn;
    state.plan = info.plan || '';
    if (state.signedIn) state.loginUrl = '';
    const firstCheck = !state.accountChecked;
    state.accountChecked = true;
    $('project').textContent = info.project;
    $('permissions').textContent = state.signedIn ? `Codex · ChatGPT${state.plan ? ` ${state.plan}` : ''}` : 'Codex · Signed out';
    renderAccess(info);
    renderStatus();
    if (firstCheck && !state.signedIn && !isOpenFor($('accountButton'))) openAccount();
    if (state.signedIn) {
      try {
        state.limits = Object.values(await (await api('/limits')).json());
        state.limitsError = '';
      } catch (failure) {
        state.limitsError = failure.message;
      }
      if (!state.catalog.length && !state.catalogLoading) loadModels();
    }
    refreshAccountPop();
  } catch (failure) {
    toastError(failure);
  } finally {
    state.checking = false;
  }
}

function renderAccess(info) {
  const access = $('access');
  access.className = `access${info.edits ? ' edits' : ''}${info.network ? ' network' : ''}`;
  replaceChildren(access, ico(info.edits ? 'filePen' : 'eye', { size: 14 }),
    h('span', { class: 'access-text', text: info.edits ? 'Project edits' : 'Read only' }));
  access.title = info.edits ? 'Codex can edit files in this project' : 'Codex can read this project but not change it';
}

/* ---------------- model & effort ---------------- */

async function loadModels() {
  state.catalogLoading = true;
  try {
    const data = await (await api('/models')).json();
    state.catalog = data.models || [];
    state.selection = { model: null, effort: null, fast: false, ...data.selection };
    state.catalogError = '';
  } catch (failure) {
    state.catalogError = failure.message;
  } finally {
    state.catalogLoading = false;
    renderModelPill();
  }
}

function renderModelPill() {
  const model = resolvedModel();
  const pill = $('modelButton');
  const fast = !!(state.selection.fast && model?.fast);
  $('modelName').textContent = model ? prettyModel(model.name) : 'Default model';
  $('effortName').textContent = model ? effortLabel(resolvedEffort(model)) : '';
  pill.classList.toggle('fast', fast);
  const slot = pill.querySelector('.model-pill-icon');
  replaceChildren(slot, icon('zap', { size: 14, filled: fast }));
  pill.title = model
    ? `${prettyModel(model.name)} · ${effortLabel(resolvedEffort(model))} effort${fast ? ' · Fast' : ''}`
    : 'Model and reasoning effort';
}

let saveSeq = 0;
let confirmedSelection = null;
async function saveSelection(next) {
  const seq = ++saveSeq;
  if (!confirmedSelection) confirmedSelection = state.selection;
  state.selection = next;
  renderModelPill();
  try {
    const saved = await (await api('/settings', { method: 'POST', body: JSON.stringify(next) })).json();
    if (seq === saveSeq) { state.selection = saved; confirmedSelection = null; }
    else confirmedSelection = saved;
  } catch (failure) {
    if (seq === saveSeq) { state.selection = confirmedSelection; confirmedSelection = null; }
    toastError(failure, 'Model settings');
  }
  if (seq !== saveSeq) return; // A newer change is in flight; it owns the final render.
  renderModelPill();
  if (modelPop?.isConnected && modelPop.dataset.view === 'effort') showEffortView();
}

let modelPop = null;

function openModelPicker() {
  const anchor = $('modelButton');
  if (isOpenFor(anchor)) { closePopover(); return; }
  if (!state.catalog.length) {
    if (!state.signedIn) { toastError('Sign in with ChatGPT to choose a model.'); return; }
    loadModels().then(() => {
      if (state.catalog.length) openModelPicker();
      else toastError(state.catalogError || 'No models reported.', 'Model list');
    });
    return;
  }
  modelPop = h('div', { role: 'dialog', 'aria-label': 'Model and reasoning effort' });
  openPopover(modelPop, anchor, { align: 'end', onClose: () => { modelPop = null; } });
  showEffortView();
}

function showEffortView() {
  const anchor = $('modelButton');
  const model = resolvedModel();
  if (!modelPop || !model) return;
  const efforts = model.efforts.length ? model.efforts : [{ id: model.defaultEffort, description: '' }];
  const current = resolvedEffort(model);
  const index = Math.max(0, efforts.findIndex((e) => e.id === current));
  const fastOn = !!(state.selection.fast && model.fast);

  const label = h('div', { class: 'effort-label', text: effortLabel(efforts[index].id) });
  const hint = h('div', { class: 'effort-hint', text: efforts[index].description || '' });
  const track = h('div', { class: 'effort-track' });
  const dots = h('div', { class: 'effort-dots', 'aria-hidden': 'true' });
  efforts.forEach((_, i) => {
    const frac = efforts.length > 1 ? i / (efforts.length - 1) : 0;
    dots.append(h('span', { style: { left: `calc(15px + (100% - 30px) * ${frac})` } }));
  });
  const setFrac = (i) => track.style.setProperty('--frac', String(efforts.length > 1 ? i / (efforts.length - 1) : 0));
  const range = slider({
    min: 0, max: Math.max(0, efforts.length - 1), step: 1, value: index, label: 'Reasoning effort',
    valueText: (i) => effortLabel(efforts[i]?.id),
    onInput: (i) => {
      setFrac(i);
      label.textContent = effortLabel(efforts[i].id);
      hint.textContent = efforts[i].description || '';
    },
    onChange: (i) => {
      const id = efforts[i].id;
      if (id !== resolvedEffort(model)) saveSelection({ ...state.selection, effort: id });
    },
  });
  setFrac(index);
  range.el.disabled = efforts.length < 2;
  track.append(dots, range.el);

  const fast = h('button', {
    type: 'button', class: 'icon-btn fast-toggle', 'aria-pressed': String(fastOn), disabled: !model.fast,
    'aria-label': model.fast ? `${model.fast.name}: ${model.fast.description}` : 'Fast mode unavailable',
    title: model.fast ? `${model.fast.name} — ${model.fast.description}` : '',
    onClick: () => saveSelection({ ...state.selection, fast: !fastOn }),
  }, icon('zap', { size: 17, filled: fastOn }));
  const reset = h('button', {
    type: 'button', class: 'icon-btn', 'aria-label': 'Reset to the model\'s default effort', title: 'Reset to default effort',
    disabled: !state.selection.effort && !state.selection.fast,
    onClick: () => saveSelection({ ...state.selection, effort: null, fast: false }),
  }, icon('reuse', { size: 16 }));
  const modelLink = h('button', {
    type: 'button', class: 'model-link', 'aria-label': `Model: ${prettyModel(model.name)}. Change model`,
    onClick: showModelView,
  }, h('span', { text: prettyModel(model.name) }), icon('chevronRight', { size: 14 }));

  modelPop.className = 'popover effort-pop';
  modelPop.dataset.view = 'effort';
  replaceChildren(modelPop,
    h('div', { class: 'effort-head' }, fast, h('div', { class: 'effort-center' }, label, modelLink), reset),
    track, hint);
  positionPopover(modelPop, anchor, 'end');
  range.el.focus({ preventScroll: true });
}

function showModelView() {
  const anchor = $('modelButton');
  if (!modelPop) return;
  const choose = (id) => {
    const target = id ? state.catalog.find((m) => m.id === id) : state.catalog.find((m) => m.isDefault) || state.catalog[0];
    const keepEffort = state.selection.effort && target?.efforts.some((e) => e.id === state.selection.effort);
    const keepFast = state.selection.fast && !!target?.fast;
    saveSelection({ model: id, effort: keepEffort ? state.selection.effort : null, fast: keepFast }).then(showEffortView);
  };
  const option = (id, title, sub, desc) => {
    const checked = state.selection.model === id;
    return h('button', {
      type: 'button', class: 'menu-item model-option', role: 'menuitemradio', 'aria-checked': String(checked),
      title: desc || null, onClick: () => choose(id),
    }, h('span', { class: 'model-option-text' }, h('span', { text: title }), sub ? h('small', { text: sub }) : null),
    checked ? icon('check', { size: 14, className: 'menu-check' }) : h('span', { class: 'menu-icon-spacer' }));
  };
  const list = h('div', { class: 'menu', role: 'menu', 'aria-label': 'Select model' },
    option(null, 'Default', 'Recommended set of models', ''),
    state.catalog.map((m) => option(m.id, prettyModel(m.name), '', m.description)));

  modelPop.className = 'popover model-pop';
  modelPop.dataset.view = 'models';
  replaceChildren(modelPop,
    h('div', { class: 'model-pop-head' },
      h('button', { type: 'button', class: 'icon-btn icon-btn-xs', 'aria-label': 'Back to effort', onClick: showEffortView }, icon('chevronLeft', { size: 15 })),
      h('strong', { text: 'Select model' })),
    list);
  positionPopover(modelPop, anchor, 'end');
  const items = [...list.querySelectorAll('.model-option')];
  (items.find((b) => b.getAttribute('aria-checked') === 'true') || items[0])?.focus({ preventScroll: true });
  list.addEventListener('keydown', (e) => {
    const delta = { ArrowDown: 1, ArrowUp: -1 }[e.key];
    if (!delta) return;
    e.preventDefault();
    const at = items.indexOf(document.activeElement);
    items[(at + delta + items.length) % items.length].focus();
  });
}

/* ---------------- composer & turns ---------------- */

const prompt = $('prompt');

function autosize() {
  prompt.style.height = 'auto';
  prompt.style.height = `${Math.min(prompt.scrollHeight, window.innerHeight * 0.4)}px`;
}

async function send() {
  const text = prompt.value.trim();
  if (state.active || !state.signedIn || !text) return;
  state.active = true;
  closePopover();
  renderStatus();
  addUserMessage(text);
  prompt.value = '';
  autosize();
  const reply = createReply();
  const choice = { ...state.selection };
  let ended = false;
  try {
    let response;
    try {
      response = await api('/run', { method: 'POST', body: JSON.stringify({ prompt: text, ...choice }) });
    } catch (failure) {
      // Rejected before streaming (busy, model gone, catalog error): give the prompt back.
      if (!prompt.value) { prompt.value = text; autosize(); }
      throw failure;
    }
    const reader = response.body.pipeThrough(new TextDecoderStream()).getReader();
    let buffer = '';
    const handle = (line) => {
      if (!line.trim()) return;
      const { kind, value } = JSON.parse(line);
      if (kind === 'text') reply.text(value);
      else if (kind === 'tool') reply.tool(value);
      else if (kind === 'error') { ended = true; reply.notice(value, 'error'); }
      else if (kind === 'usage' && Number.isFinite(value.totalTokens)) $('turnUsage').textContent = `${value.totalTokens.toLocaleString()} tokens in latest update`;
      else if (kind === 'done') {
        ended = true;
        if (value === 'interrupted') { reply.notice('Turn stopped'); $('turnUsage').textContent = 'Turn stopped'; }
      }
    };
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      buffer += value;
      let newline;
      while ((newline = buffer.indexOf('\n')) >= 0) {
        handle(buffer.slice(0, newline));
        buffer = buffer.slice(newline + 1);
      }
    }
    handle(buffer);
    if (!ended) reply.notice('The connection to Codex closed before the turn finished.', 'error');
  } catch (failure) {
    reply.notice(failure.message, 'error');
  } finally {
    reply.finish();
    state.active = false;
    renderStatus();
    refresh();
  }
}

$('composer').addEventListener('submit', (e) => { e.preventDefault(); send(); });
prompt.addEventListener('keydown', (e) => {
  if (e.key === 'Enter' && !e.shiftKey && !e.isComposing) { e.preventDefault(); send(); }
});
prompt.addEventListener('input', () => { autosize(); renderStatus(); });

$('stop').addEventListener('click', async () => {
  try { await api('/stop', { method: 'POST' }); } catch (failure) { toastError(failure); }
});

$('new').addEventListener('click', async () => {
  try {
    await api('/new', { method: 'POST' });
    replaceChildren(messages, welcome);
    welcome.hidden = false;
    $('turnUsage').textContent = 'Saved project files';
    prompt.focus();
  } catch (failure) { toastError(failure); }
});

$('accountButton').addEventListener('click', () => {
  if (isOpenFor($('accountButton'))) closePopover();
  else openAccount();
});
$('modelButton').addEventListener('click', openModelPicker);

// Phasewear popovers close on Tab; for these dialog-style popovers, cycle focus inside instead.
// Window capture runs before the popover's document-capture handler.
window.addEventListener('keydown', (e) => {
  if (e.key !== 'Tab') return;
  const pop = [modelPop, accountPop].find((p) => p?.isConnected && p.contains(document.activeElement));
  if (!pop) return;
  const items = [...pop.querySelectorAll('button:not(:disabled), a[href], input:not(:disabled)')]
    .filter((el) => el.getClientRects().length && getComputedStyle(el).visibility !== 'hidden');
  if (!items.length) return;
  e.preventDefault();
  e.stopPropagation();
  const at = items.indexOf(document.activeElement);
  items[(at + (e.shiftKey ? -1 : 1) + items.length) % items.length].focus();
}, true);

for (const text of SUGGESTIONS) {
  $('suggestions').append(h('button', {
    type: 'button', class: 'chip', text,
    onClick: () => { prompt.value = text; autosize(); renderStatus(); prompt.focus(); },
  }));
}

hydrateIcons();
renderModelPill();
renderStatus();
if (!token) welcome.append(noticeRow('Open the session URL printed by the plugin.', 'error'));
refresh();
setInterval(refresh, 30000);
