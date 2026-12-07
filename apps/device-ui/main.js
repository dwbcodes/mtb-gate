// Device UI single-page app, served by the gate firmware itself (embedded
// via scripts/embed-device-ui.mjs — changes here require re-embed + flash).
// Talks only to the firmware's /api/* routes; keep it dependency-free and
// small, since it ships gzipped inside the firmware image. Non-start gates
// get a reduced nav (see pageRequiresStart/applyRoleUi).

// PAGE NAVIGATION (hash-based)
const PAGES = ['results', 'riders', 'files', 'guide', 'config-network', 'config-gate', 'config-storage', 'config-firmware', 'config-reset', 'docs', 'peer-tools'];
let currentRole = null;
let currentFilePath = '/';
let currentFileEntries = [];
let currentFileListing = 0;
let currentPreviewPath = null;
let currentPreviewRequest = 0;
let deletingFiles = false;
const selectedFiles = new Set();
let renderedResults = '';
// Wall-clock epoch of the device's boot: Date.now() - status.uptimeMs
let deviceBootEpochMs = null;
const primaryNav = document.getElementById('primaryNav');
const menuToggle = document.getElementById('menuToggle');
const wideNavigation = window.matchMedia('(min-width: 760px)');
const nativePopover = typeof primaryNav.showPopover === 'function';

function closeNavigation() {
  if (primaryNav.hasAttribute('popover')) primaryNav.hidePopover();
  primaryNav.removeAttribute('data-open');
  if (!nativePopover) menuToggle.setAttribute('aria-expanded', 'false');
}

function adaptNavigation() {
  closeNavigation();
  if (nativePopover && !wideNavigation.matches) primaryNav.setAttribute('popover', 'auto');
  else primaryNav.removeAttribute('popover');
}

if (!nativePopover) {
  menuToggle.addEventListener('click', () => {
    const open = primaryNav.toggleAttribute('data-open');
    menuToggle.setAttribute('aria-expanded', String(open));
  });
  document.addEventListener('keydown', (event) => {
    if (event.key !== 'Escape' || !primaryNav.hasAttribute('data-open')) return;
    closeNavigation();
    menuToggle.focus();
  });
}
wideNavigation.addEventListener('change', adaptNavigation);
adaptNavigation();

async function apiJson(path, options = {}) {
  const response = await fetch(path, options);
  const data = await response.json().catch(() => ({}));
  if (!response.ok) {
    throw new Error(data.error || `HTTP ${response.status}`);
  }
  return data;
}

function jsonOptions(method, payload) {
  return {
    method,
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(payload)
  };
}

function navigateTo(page) {
  if (!PAGES.includes(page)) page = 'results';
  if (currentRole && !isStartGate() && pageRequiresStart(page)) page = 'results';

  PAGES.forEach(p => {
    const el = document.getElementById('page-' + p);
    if (el) el.classList.toggle('active', p === page);
  });

  document.querySelectorAll('.nav-link').forEach(link => {
    const current = link.dataset.page === page;
    if (current) link.setAttribute('aria-current', 'page');
    else link.removeAttribute('aria-current');
  });
  closeNavigation();

  if (page === 'docs') {
    loadSelectedDoc();
  } else if (page === 'files') {
    loadFiles(currentFilePath);
  } else if (page === 'config-firmware') {
    loadFirmwareStatus();
  } else if (page === 'guide') {
    loadUserGuide();
  }
}

function isStartGate() {
  return currentRole === 'start';
}

function pageRequiresStart(page) {
  const el = document.getElementById('page-' + page);
  return Boolean(el?.hasAttribute('data-start-only'));
}

function applyRoleUi(role) {
  currentRole = String(role || 'unknown').toLowerCase();
  const start = isStartGate();
  document.body.dataset.role = currentRole;

  document.querySelectorAll('[data-start-only]').forEach((el) => {
    if (start) {
      el.removeAttribute('data-role-hidden');
    } else {
      el.setAttribute('data-role-hidden', '');
    }
  });

  const roleNotice = document.getElementById('roleNotice');
  if (roleNotice) roleNotice.hidden = start;

  const activePage = window.location.hash.slice(1);
  if (!start && activePage && pageRequiresStart(activePage)) {
    window.location.hash = 'results';
    navigateTo('results');
  }
}

window.addEventListener('hashchange', () => {
  navigateTo(window.location.hash.slice(1));
  window.scrollTo(0, 0);
});

primaryNav.addEventListener('click', (event) => {
  const link = event.target.closest('.nav-link');
  if (link?.getAttribute('aria-current') === 'page') closeNavigation();
});

function nodeConsoleUrl(address) {
  if (typeof address !== 'string' || address === '0.0.0.0') return '';
  const octets = address.split('.');
  return octets.length === 4 && octets.every(octet => /^(?:0|[1-9]\d{0,2})$/.test(octet) &&
    Number(octet) <= 255) ? 'http://' + address + '/' : '';
}

let gateConsoleListKey = '';

function renderGateConsoles(status) {
  const nav = document.getElementById('gateConsoles');
  const gates = Array.isArray(status.gateConsoles) ? status.gateConsoles : [];
  nav.hidden = gates.length === 0;
  document.getElementById('topConnection').parentElement.hidden = !nav.hidden;
  const key = JSON.stringify([status.gateNumber, gates]);
  if (key === gateConsoleListKey) return;
  gateConsoleListKey = key;

  const items = [...gates].sort((a, b) => a.gate - b.gate).map(({ gate, address }) => {
    const url = nodeConsoleUrl(address);
    const item = document.createElement(url ? 'a' : 'span');
    const label = gate === 1 ? 'Start' : gate === 12 ? 'Finish' : String(gate);
    if (gate === 1) {
      const flag = document.createElement('span');
      flag.textContent = '⚑';
      flag.setAttribute('aria-hidden', 'true');
      item.appendChild(flag);
    }
    item.append(label);
    if (url) {
      item.href = url;
      item.setAttribute('aria-label', gate === 1 || gate === 12 ? `${label} Gate console` : `Gate ${gate} console`);
      if (gate === status.gateNumber) item.setAttribute('aria-current', 'page');
    }
    return item;
  });
  nav.replaceChildren(...items);
}

async function loadStatus(loadResults = true) {
  try {
    const status = await apiJson('/api/status', { cache: 'no-store' });
    // Anchor device uptime to wall-clock time so run timestamps can be displayed
    if (status.uptimeMs != null) deviceBootEpochMs = Date.now() - status.uptimeMs;
    applyRoleUi(status.role);

    document.getElementById('deviceLabel').textContent = status.deviceLabel || 'Gate Control';

    document.getElementById('statusDeviceId').textContent = status.deviceId;
    document.getElementById('statusMac').textContent = status.mac;
    document.getElementById('statusApSsid').textContent = status.apSsid;
    document.getElementById('statusApIp').textContent = status.apIp;
    document.getElementById('statusStaSsid').textContent = status.staSsid || 'Not configured';
    document.getElementById('statusStaIp').textContent = status.staIp;

    const espNow = status.espNow || {};
    document.getElementById('statusPeerMac').textContent = espNow.peerMac || 'Not configured';
    const reachable = espNow.reachable;
    const configured = espNow.configured;
    const connLabel = reachable ? '✓ Connected' : (configured ? '✗ Not reachable' : '— Not configured');
    document.getElementById('statusConnected').textContent = connLabel;
    const topConnection = document.getElementById('topConnection');
    topConnection.dataset.state = reachable ? 'connected' : (configured ? 'unreachable' : 'unconfigured');
    topConnection.textContent = reachable
      ? 'Peer connected'
      : (configured ? 'Peer NOT reachable' : 'No peer configured');
    renderGateConsoles(status);
    document.getElementById('resultRtt').textContent = reachable && espNow.lastRttMs != null
      ? espNow.lastRttMs + ' ms' : '—';
    document.getElementById('resultChannel').textContent = espNow.wifiChannel ?? '—';
    const peerToolMac = document.getElementById('peerToolMac');
    const peerToolStatus = document.getElementById('peerToolStatus');
    if (peerToolMac) peerToolMac.textContent = espNow.peerMac || 'Not configured';
    if (peerToolStatus) peerToolStatus.textContent = reachable
      ? 'Connected (RTT ' + espNow.lastRttMs + 'ms, ch' + espNow.wifiChannel + ')'
      : (configured ? 'Not reachable' : 'Not configured');

    // On non-start gates, the peer is the auto-discovered Start Gate.
    const gate1MacEl = document.getElementById('gate1Mac');
    if (gate1MacEl) gate1MacEl.value = status.role === 'start'
      ? (status.mac || '—')
      : (espNow.peerMac || 'Not yet discovered');

    const navId = document.getElementById('navDeviceId');
    if (navId) navId.textContent = status.deviceId || '';

    const isStart = status.role === 'start';
    document.getElementById('sectionConnectedGates').style.display = isStart ? 'none' : '';
    if (!isStart) {
      document.getElementById('connectedStartMac').textContent = espNow.peerMac || 'Not yet discovered';
    }

    if (!loadResults) return;

    // Fetch merged results (live queue + persisted); keep existing display on failure
    try {
      const results = await apiJson('/api/results?limit=20');
      renderResults(results);
    } catch (_) { /* ignore — keep existing content on transient errors */ }
  } catch (err) {
    console.error('Failed to load status:', err);
  }
}

function renderResults(results) {
  const snapshot = JSON.stringify([currentRole, results]);
  if (snapshot === renderedResults) return;
  renderedResults = snapshot;

  const container = document.getElementById('attempts');
  container.replaceChildren();

  if (results.length === 0) {
    const empty = document.createElement('div');
    empty.className = 'results-empty';
    const title = document.createElement('h3');
    title.textContent = 'No attempts yet';
    empty.appendChild(title);
    if (isStartGate()) {
      const link = document.createElement('a');
      link.href = '#riders';
      link.textContent = 'Register a rider';
      empty.appendChild(link);
    }
    container.appendChild(empty);
    return;
  }

  for (const run of results) {
    const name = run.riderName || run.riderId || '—';
    const swipeTime = formatSwipeTime(run.queuedAtMs);
    const displayName = swipeTime ? `${name} - ${swipeTime}` : name;
    const status = run.status || (run.falseStart ? 'False Start' : 'Finished');
    const reactionMs = run.reactionMs ?? (run.metrics?.reactionMs ?? null);
    const courseMs = run.courseMs ?? (run.metrics?.courseMs ?? null);
    const falseStart = run.falseStart || false;

    container.appendChild(renderAttemptCard(
      displayName, status, reactionMs, courseMs, falseStart, run.runId, run.live
    ));
  }
}

function formatSwipeTime(queuedAtMs) {
  if (queuedAtMs == null || deviceBootEpochMs == null) return null;
  const wallMs = deviceBootEpochMs + queuedAtMs;
  const d = new Date(wallMs);
  const hh = String(d.getHours()).padStart(2, '0');
  const mm = String(d.getMinutes()).padStart(2, '0');
  const ss = String(d.getSeconds()).padStart(2, '0');
  return `${hh}:${mm}:${ss}`;
}

function renderAttemptCard(name, status, reactionMs, courseMs, falseStart, runId, live) {
  const article = document.createElement('article');
  article.className = 'attempt';

  const info = document.createElement('div');
  const h3 = document.createElement('h3');
  h3.textContent = name;
  const statusP = document.createElement('p');
  statusP.textContent = falseStart ? 'False start' : status.replace(/([a-z])([A-Z])/g, '$1 $2');
  statusP.className = 'attempt-status';
  if (falseStart) statusP.className += ' attempt-status-penalty';
  info.appendChild(h3);
  info.appendChild(statusP);

  const falseStartPenaltyMs = 5000;
  const gateLabel = falseStart ? 'Penalty' : 'Gate Time';
  const gateDisplay = falseStart ? `+${formatMs(falseStartPenaltyMs)}` : formatMs(reactionMs);
  const goToFinishMs = reactionMs != null && courseMs != null ? reactionMs + courseMs : null;
  const totalMs = falseStart && courseMs != null ? courseMs + falseStartPenaltyMs : goToFinishMs;
  const potentialMs = falseStart ? goToFinishMs : courseMs;

  const metricsDiv = document.createElement('div');
  metricsDiv.className = 'metrics';
  for (const [label, display] of [
    [gateLabel, gateDisplay],
    ['Course', formatMs(courseMs)],
    ['Total', formatMs(totalMs)],
    ['Potential', formatMs(potentialMs)]
  ]) {
    const cell = document.createElement('div');
    if (label === 'Total') cell.className = 'metric-total';
    if (falseStart && label === 'Penalty') cell.className = 'metric-penalty';
    const span = document.createElement('span');
    span.textContent = label;
    const strong = document.createElement('strong');
    strong.textContent = display;
    cell.appendChild(span);
    cell.appendChild(strong);
    metricsDiv.appendChild(cell);
  }

  // Action buttons
  if (runId && isStartGate()) {
    const actions = document.createElement('div');
    actions.className = 'attempt-actions';
    if (live && status !== 'Finished' && status !== 'Cancelled') {
      const stopBtn = document.createElement('button');
      stopBtn.className = 'btn-danger btn-small';
      stopBtn.textContent = 'Stop';
      stopBtn.addEventListener('click', () => stopRun());
      actions.appendChild(stopBtn);
    }
    if (live) {
      const removeBtn = document.createElement('button');
      removeBtn.className = 'btn-danger btn-small';
      removeBtn.textContent = 'Remove';
      removeBtn.addEventListener('click', () => removeRun(runId));
      actions.appendChild(removeBtn);
    } else {
      const delBtn = document.createElement('button');
      delBtn.className = 'btn-secondary btn-small';
      delBtn.textContent = 'Delete';
      delBtn.addEventListener('click', () => deleteRun(runId));
      actions.appendChild(delBtn);
    }
    info.appendChild(actions);
  }

  article.appendChild(info);
  article.appendChild(metricsDiv);
  return article;
}

function formatMs(value) {
  if (value == null) return 'Pending';
  return (value / 1000).toFixed(3) + 's';
}

async function stopRun() {
  try {
    await apiJson('/api/results/stop', { method: 'POST' });
    loadStatus();
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

async function removeRun(runId) {
  try {
    await apiJson('/api/results', jsonOptions('DELETE', { runId }));
    loadStatus();
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

async function deleteRun(runId) {
  if (!confirm('Delete this result?')) return;
  try {
    await apiJson('/api/results', jsonOptions('DELETE', { runId }));
    loadStatus();
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

async function deleteAllResults() {
  if (!confirm('Delete ALL results? This cannot be undone.')) return;
  try {
    await apiJson('/api/results', jsonOptions('DELETE', { all: true }));
    loadStatus();
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

// Refresh the header on every page and fetch results only when visible.
setInterval(() => {
  if (document.hidden) return;
  loadStatus(document.getElementById('page-results').classList.contains('active'));
}, 2000);

// RIDERS PAGE
async function loadRiders() {
  try {
    const riders = await apiJson('/api/riders');
    renderRidersList(riders);
  } catch (err) {
    console.error('Failed to load riders:', err);
  }
}

function renderRidersList(riders) {
  const list = document.getElementById('rosterList');
  list.replaceChildren();

  if (riders.length === 0) {
    const p = document.createElement('p');
    p.style.color = 'var(--muted)';
    p.textContent = 'No riders registered yet';
    list.appendChild(p);
    return;
  }

  for (const rider of [...riders].reverse()) {
    const item = document.createElement('div');
    item.className = 'roster-item';

    const inner = document.createElement('div');
    inner.style.flex = '1';

    const name = document.createElement('strong');
    name.textContent = rider.displayName;

    const id = document.createElement('span');
    id.textContent = 'ID: ' + rider.tagId;

    inner.appendChild(name);
    inner.appendChild(document.createElement('br'));
    inner.appendChild(id);

    const del = document.createElement('button');
    del.className = 'btn-danger';
    del.style.cssText = 'padding: 4px 10px; font-size: 0.8em;';
    del.textContent = 'Delete';
    del.addEventListener('click', () => deleteRider(rider.tagId, rider.displayName));

    item.appendChild(inner);
    item.appendChild(del);
    list.appendChild(item);
  }
}

async function startNfcListen() {
  const btn = document.getElementById('tapNfc');
  const statusEl = document.getElementById('nfcStatus');

  btn.disabled = true;
  btn.textContent = 'Listening for 15s...';
  statusEl.textContent = 'Hold card near device...';

  try {
    await apiJson('/api/nfc/listen', { method: 'POST' });

    let tagId = null;
    const pollInterval = setInterval(async () => {
      try {
        const data = await apiJson('/api/nfc/tag');
        if (data.ok && data.tagId) {
          tagId = data.tagId;
          clearInterval(pollInterval);
          btn.disabled = false;
          btn.textContent = 'Tap NFC';
          statusEl.textContent = 'Card detected!';

          const displayName = prompt('Enter rider name for this card:');
          if (displayName && displayName.trim()) {
            registerRider(displayName.trim(), tagId);
            statusEl.textContent = '✓ Rider registered';
          } else {
            statusEl.textContent = 'Cancelled';
          }
        }
      } catch (err) {
        console.error('Error checking for NFC tag:', err);
      }
    }, 500);

    setTimeout(() => {
      clearInterval(pollInterval);
      btn.disabled = false;
      btn.textContent = 'Tap NFC';
      if (!tagId) {
        statusEl.textContent = 'No card detected';
      }
    }, 15000);
  } catch (err) {
    console.error('Failed to start NFC listen:', err);
    btn.disabled = false;
    btn.textContent = 'Tap NFC';
    statusEl.textContent = 'Error: ' + err.message;
  }
}

async function registerRider(displayName, tagId) {
  try {
    await apiJson('/api/riders', jsonOptions('POST', { tagId, displayName }));
    document.getElementById('nfcStatus').textContent = '✓ Registered: ' + displayName;
    loadRiders();
  } catch (err) {
    console.error('Failed to register rider:', err);
    document.getElementById('nfcStatus').textContent = 'Error: ' + err.message;
  }
}

async function deleteRider(tagId, displayName) {
  if (!confirm('Delete rider "' + displayName + '"?')) return;
  try {
    await apiJson('/api/riders', jsonOptions('DELETE', { tagId }));
    loadRiders();
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

// FILES PAGE
function normalizeUiPath(path) {
  let value = String(path || '/').trim();
  if (!value.startsWith('/')) value = '/' + value;
  value = value.replace(/\/+/g, '/');
  if (value.length > 1 && value.endsWith('/')) value = value.slice(0, -1);
  return value || '/';
}

function basename(path) {
  const normalized = normalizeUiPath(path);
  if (normalized === '/') return '/';
  return normalized.slice(normalized.lastIndexOf('/') + 1);
}

function setFilesMessage(message, error = false) {
  const el = document.getElementById('filesMessage');
  if (!el) return;
  el.textContent = message || '';
  el.style.color = error ? 'var(--danger)' : 'var(--muted)';
}

function renderFileBreadcrumbs(path) {
  const container = document.getElementById('fileBreadcrumbs');
  container.replaceChildren();

  const rootButton = document.createElement('button');
  rootButton.className = 'file-crumb';
  rootButton.textContent = '/';
  rootButton.addEventListener('click', () => loadFiles('/'));
  container.appendChild(rootButton);

  const parts = normalizeUiPath(path).split('/').filter(Boolean);
  let built = '';
  for (const part of parts) {
    built += '/' + part;
    const crumbPath = built;
    const button = document.createElement('button');
    button.className = 'file-crumb';
    button.textContent = part;
    button.addEventListener('click', () => loadFiles(crumbPath));
    container.appendChild(button);
  }
}

function updateFileSelection() {
  const checkboxes = [...document.querySelectorAll('#fileList input[type="checkbox"]')];
  const selected = checkboxes.filter((checkbox) => checkbox.checked).length;
  const all = document.getElementById('selectAllFiles');
  all.disabled = deletingFiles || checkboxes.length === 0;
  all.checked = selected > 0 && selected === checkboxes.length;
  all.indeterminate = selected > 0 && selected < checkboxes.length;
  const remove = document.getElementById('deleteSelectedFiles');
  remove.disabled = deletingFiles || selected === 0;
  remove.textContent = selected > 0 ? `Delete selected (${selected})` : 'Delete selected';
}

function renderFileList() {
  const list = document.getElementById('fileList');
  list.replaceChildren();
  const filter = document.getElementById('fileFilter').value.trim().toLowerCase();
  const order = document.getElementById('fileSort').value;
  const entries = currentFileEntries.filter((entry) => entry.name.toLowerCase().includes(filter));
  entries.sort((first, second) => {
    if (first.type !== second.type) return first.type === 'dir' ? -1 : 1;
    if (order === 'date') {
      const dateDifference = (second.modifiedAt || 0) - (first.modifiedAt || 0);
      if (dateDifference) return dateDifference;
      if (first.type === 'dir' && currentFilePath === '/events')
        return second.name.localeCompare(first.name, undefined, { numeric: true });
    }
    if (order === 'size' && first.size !== second.size) return second.size - first.size;
    return first.name.localeCompare(second.name, undefined, { numeric: true });
  });

  if (entries.length === 0) {
    const cell = list.insertRow().insertCell();
    cell.colSpan = 5;
    cell.textContent = filter ? 'No matching items.' : 'This folder is empty.';
  }
  entries.forEach((entry) => renderFileRow(list, entry));
  updateFileSelection();
}

function renderFileRow(list, entry) {
  const row = list.insertRow();
  const selection = row.insertCell();
  if (entry.deletable) {
    const checkbox = document.createElement('input');
    checkbox.type = 'checkbox';
    checkbox.value = entry.path;
    checkbox.checked = selectedFiles.has(entry.path);
    checkbox.disabled = deletingFiles;
    checkbox.setAttribute('aria-label', 'Select ' + entry.name);
    checkbox.addEventListener('change', () => {
      if (checkbox.checked) selectedFiles.add(entry.path);
      else selectedFiles.delete(entry.path);
      updateFileSelection();
    });
    selection.appendChild(checkbox);
  }

  const isFolder = entry.type === 'dir';
  const open = document.createElement('button');
  open.type = 'button';
  open.className = 'file-name';
  open.textContent = entry.name;
  open.addEventListener('click', () => isFolder ? loadFiles(entry.path) : viewFile(entry.path));
  row.insertCell().appendChild(open);
  row.insertCell().textContent = entry.modifiedAt ? new Date(entry.modifiedAt * 1000).toLocaleDateString() : '—';
  row.insertCell().textContent = isFolder ? 'Folder' : formatBytes(entry.size);

  const actions = row.insertCell();
  if (!isFolder) {
    const download = document.createElement('a');
    download.href = '/api/files/download?path=' + encodeURIComponent(entry.path);
    download.textContent = 'Download';
    download.setAttribute('aria-label', 'Download ' + entry.name);
    actions.appendChild(download);
  }
}

function formatBytes(bytes) {
  const value = Number(bytes || 0);
  if (value < 1024) return value + ' B';
  if (value < 1024 * 1024) return (value / 1024).toFixed(1) + ' KB';
  return (value / (1024 * 1024)).toFixed(1) + ' MB';
}

async function loadFiles(path = currentFilePath) {
  const loadingId = ++currentFileListing;
  const nextPath = normalizeUiPath(path);
  if (nextPath !== currentFilePath) document.getElementById('fileFilter').value = '';
  currentFilePath = nextPath;
  selectedFiles.clear();
  currentFileEntries = [];
  document.getElementById('fileList').replaceChildren();
  document.getElementById('filePath').value = nextPath;
  updateFileSelection();
  renderFileBreadcrumbs(nextPath);
  setFilesMessage('Loading…');

  try {
    const data = await apiJson('/api/files?path=' + encodeURIComponent(nextPath));
    if (loadingId !== currentFileListing) return;
    currentFilePath = normalizeUiPath(data.path || nextPath);
    document.getElementById('filePath').value = currentFilePath;
    renderFileBreadcrumbs(currentFilePath);
    currentFileEntries = data.entries || [];
    renderFileList();
    setFilesMessage(`${currentFileEntries.length} items · ${formatBytes(data.usedBytes)} of ${formatBytes(data.totalBytes)} used`);
  } catch (err) {
    if (loadingId === currentFileListing) setFilesMessage(err.message, true);
  }
}

async function viewFile(path) {
  const request = ++currentPreviewRequest;
  currentPreviewPath = path;
  const viewer = document.getElementById('fileViewer');
  const meta = document.getElementById('fileViewerMeta');
  viewer.textContent = 'Loading…';
  meta.textContent = path;

  try {
    const response = await fetch('/api/files/view?path=' + encodeURIComponent(path));
    const text = await response.text();
    if (request !== currentPreviewRequest) return;
    if (!response.ok) {
      let message = text;
      try {
        message = JSON.parse(text).error || message;
      } catch (_) { /* keep raw text */ }
      throw new Error(message || 'HTTP ' + response.status);
    }
    viewer.textContent = text || '(empty file)';
    const size = response.headers.get('X-File-Size');
    const truncated = response.headers.get('X-File-Truncated') === 'true';
    meta.textContent = path + (size ? ' · ' + formatBytes(size) : '') + (truncated ? ' · preview truncated' : '');
  } catch (err) {
    if (request === currentPreviewRequest) viewer.textContent = err.message;
  }
}

async function deleteSelectedFiles() {
  if (deletingFiles || selectedFiles.size === 0) return;
  const targets = [...selectedFiles];
  const label = targets.length === 1 ? basename(targets[0]) : `${targets.length} selected items`;
  if (!confirm(`Permanently delete ${label}? Selected folders include all their files.`)) return;

  const folder = currentFilePath;
  deletingFiles = true;
  renderFileList();
  const failures = [];
  for (const path of targets) {
    try {
      await apiJson('/api/files?path=' + encodeURIComponent(path), { method: 'DELETE' });
      if (currentPreviewPath === path || currentPreviewPath?.startsWith(path + '/')) {
        currentPreviewPath = null;
        ++currentPreviewRequest;
        document.getElementById('fileViewerMeta').textContent = 'No file selected';
        document.getElementById('fileViewer').textContent = 'Select a file to view its contents.';
      }
    } catch (err) {
      failures.push(`${basename(path)} (${err.message})`);
    }
  }

  deletingFiles = false;
  if (folder === currentFilePath) {
    await loadFiles(folder);
    if (folder === currentFilePath) {
      const deleted = targets.length - failures.length;
      setFilesMessage(failures.length ? `Deleted ${deleted}. Could not delete ${failures.join(', ')}.`
        : `Deleted ${deleted === 1 ? '1 item' : deleted + ' items'}.`, failures.length > 0);
    }
  } else {
    renderFileList();
  }
}

let savedRetentionDays = 0;

function renderStorageConfig(config) {
  savedRetentionDays = config.retentionDays;
  const input = document.getElementById('retentionDays');
  input.value = savedRetentionDays;
  input.disabled = false;
  input.readOnly = Boolean(config.managedByStart);
  document.getElementById('saveStorageConfig').disabled = input.readOnly;
  document.getElementById('retentionSource').textContent = input.readOnly
    ? (config.retentionSynced ? 'Managed by the Start Gate.' : 'Waiting for the Start Gate to send the retention setting.')
    : 'This setting applies to all gates.';
  renderStorageClockStatus(config.clockReady);
}

function renderStorageClockStatus(ready) {
  document.getElementById('storageClockStatus').textContent = ready
    ? 'Gate clock is set.'
    : 'Age-based cleanup will start when the gate clock is set.';
}

async function loadStorageConfig() {
  const message = document.getElementById('storageMessage');
  try {
    const config = await apiJson('/api/config/storage');
    renderStorageConfig(config);
    message.textContent = '';
    if (!config.clockReady) {
      const synced = await apiJson('/api/storage/clock', jsonOptions('PUT', { unixTime: Math.floor(Date.now() / 1000) }));
      renderStorageClockStatus(synced.clockReady);
    }
  } catch (err) {
    message.textContent = err.message;
  }
}

async function saveStorageConfig(event) {
  event.preventDefault();
  const input = document.getElementById('retentionDays');
  if (input.readOnly) return;
  const days = input.valueAsNumber;
  if (days > 0 && (savedRetentionDays === 0 || days < savedRetentionDays) &&
      !confirm(`Delete dated archived sessions older than ${days} days on all gates? Archives already past this age may be deleted when the setting reaches each gate.`)) return;
  const message = document.getElementById('storageMessage');
  const button = document.getElementById('saveStorageConfig');
  button.disabled = true;
  try {
    const config = await apiJson('/api/config/storage', jsonOptions('PUT', { retentionDays: days }));
    renderStorageConfig(config);
    message.textContent = days ? 'Retention policy saved for all gates.' : 'Age-based cleanup is off for all gates.';
  } catch (err) {
    message.textContent = err.message;
  } finally {
    button.disabled = false;
  }
}

// NETWORK CONFIG PAGE
let savedStationSsid;

async function loadNetworkConfig() {
  try {
    const config = await apiJson('/api/config');

    document.getElementById('apSsid').value = config.deviceId || '';
    savedStationSsid = config.staSsid || '';
    document.getElementById('staSsid').value = savedStationSsid;
    document.getElementById('wifiChannel').value = config.wifiChannel || 1;
    document.getElementById('peerMac').value = config.peerMac || '';
    document.getElementById('gateNumber').value = String(config.gateNumber ?? 1);
    document.getElementById('countdownSeconds').value = config.countdownSeconds ?? 10;
  } catch (err) {
    console.error('Failed to load config:', err);
  }
}

async function saveJsonConfig(endpoint, payload, messageElementId, successText, afterSuccess) {
  const messageEl = document.getElementById(messageElementId);
  try {
    await apiJson(endpoint, jsonOptions('PUT', payload));
    messageEl.textContent = successText;
    if (afterSuccess) afterSuccess();
  } catch (err) {
    messageEl.textContent = '✗ Error: ' + err.message;
  }
}

async function saveWifiConfig() {
  const apPassword = document.getElementById('apPassword');
  const staPassword = document.getElementById('staPassword');
  const openAccessPoint = document.getElementById('openAccessPoint');
  const clearStationPassword = document.getElementById('clearStationPassword');
  const config = {
    staSsid: document.getElementById('staSsid').value,
    wifiChannel: parseInt(document.getElementById('wifiChannel').value)
  };
  if (openAccessPoint.checked) config.apPassword = '';
  else if (apPassword.value) config.apPassword = apPassword.value;
  if (clearStationPassword.checked) config.staPassword = '';
  else if (staPassword.value) config.staPassword = staPassword.value;
  else if (savedStationSsid !== undefined && config.staSsid !== savedStationSsid) config.staPassword = '';

  await saveJsonConfig(
    '/api/config/wifi',
    config,
    'wifiMessage',
    '✓ Saved! Device restarting Wi-Fi...',
    () => {
      savedStationSsid = config.staSsid;
      apPassword.value = '';
      staPassword.value = '';
      openAccessPoint.checked = false;
      clearStationPassword.checked = false;
    }
  );
}

async function savePeerConfig() {
  const config = {
    gateNumber: parseInt(document.getElementById('gateNumber').value, 10),
    peerMac: document.getElementById('peerMac').value
  };
  // Save countdown via /api/config/time (no reboot needed for this field)
  const countdown = parseInt(document.getElementById('countdownSeconds').value, 10);
  if (countdown >= 3 && countdown <= 30) {
    await apiJson('/api/config/time', jsonOptions('PUT', { countdownSeconds: countdown }));
  }

  await saveJsonConfig('/api/config/mac', config, 'peerMessage', '✓ Saved!');
}

// FIRMWARE
let firmwareUploading = false;
let firmwareFleetStarting = false;
let firmwareStatusRequest = false;
let firmwareDeploymentGate = '';
let firmwareRowsKey = '';

function setFirmwareRowActions(canUpload, canDeploy) {
  document.querySelectorAll('#firmwareGates .firmware-row-action').forEach(button => {
    const allowed = button.dataset.firmwareAction === 'upload' ? canUpload : canDeploy;
    button.disabled = !allowed;
    button.closest('tr').classList.toggle('firmware-row-clickable', allowed);
  });
}

function showFirmwareActionProgress(action, active, value, pending = 'Updating…') {
  const progress = document.getElementById('firmware' + action + 'Progress');
  const meter = progress.parentElement;
  const body = document.getElementById('firmwareGates');
  const storage = document.getElementById('firmwareProgressStorage');
  const row = action === 'Upload'
    ? body.querySelector('[data-firmware-gate="1"]')
    : body.querySelector(`[data-firmware-gate="${firmwareDeploymentGate}"]`) ||
      body.querySelector('[data-firmware-stage]') || body.querySelector('[data-firmware-gate]:not([data-firmware-gate="1"])');
  meter.hidden = !active;
  const parent = active && row ? row.lastElementChild : storage;
  if (meter.parentElement !== parent) parent.appendChild(meter);
  const label = meter.querySelector('span');
  if (Number.isFinite(value)) {
    progress.value = Math.min(100, Math.max(0, Math.floor(value)));
    label.textContent = `${progress.value}%`;
  } else {
    progress.removeAttribute('value');
    label.textContent = pending;
  }
  const updating = document.querySelector('.firmware-action-progress:not([hidden])') !== null;
  document.getElementById('firmwareMessage').classList.toggle('firmware-message-progress', updating);
}

function renderFirmwareVersions(data) {
  const gates = [
    {
      name: data.controller ? 'Start Gate' : 'This gate',
      gate: 1,
      version: data.version,
      proposedVersion: data.proposedVersion,
      state: data.installing ? 'Installing' : 'Online',
      online: true
    },
    ...(data.gates || []).map(gate => ({
      ...gate,
      name: gate.gate === 12 ? 'Finish Gate' : `Gate ${gate.gate}`
    }))
  ];
  const key = JSON.stringify([data.controller, gates]);
  if (firmwareRowsKey === key) return;
  firmwareRowsKey = key;
  const body = document.getElementById('firmwareGates');
  const focusedGate = body.contains(document.activeElement) && document.activeElement.matches('.firmware-row-action')
    ? document.activeElement.closest('tr').dataset.firmwareGate : '';
  const storage = document.getElementById('firmwareProgressStorage');
  body.querySelectorAll('.firmware-action-progress').forEach(meter => storage.appendChild(meter));
  const rows = gates.map(gate => {
    const row = document.createElement('tr');
    row.dataset.firmwareGate = gate.gate;
    if (gate.state === 'Transferring' || gate.state === 'Rebooting') row.dataset.firmwareStage = '';
    const name = document.createElement('th');
    name.scope = 'row';
    if (data.controller) {
      const button = document.createElement('button');
      button.type = 'button';
      button.className = 'firmware-row-action';
      button.dataset.firmwareAction = gate.gate === 1 ? 'upload' : 'deploy';
      button.textContent = gate.name;
      button.setAttribute('aria-label', gate.gate === 1
        ? 'Start Gate, choose firmware to upload' : `${gate.name}, update all gates`);
      name.appendChild(button);
    } else {
      name.textContent = gate.name;
    }
    const consoleUrl = nodeConsoleUrl(gate.wifiIp);
    if (consoleUrl) {
      const address = document.createElement('small');
      const link = document.createElement('a');
      link.href = consoleUrl;
      link.textContent = gate.wifiIp;
      link.setAttribute('aria-label', `Open ${gate.name} at ${gate.wifiIp}`);
      address.appendChild(link);
      name.appendChild(address);
    } else if (gate.wifiPaired && gate.online) {
      const state = document.createElement('small');
      state.textContent = 'Paired Wi-Fi offline';
      name.appendChild(state);
    }
    row.appendChild(name);

    for (const [value, empty] of [[gate.version, 'Unknown'], [gate.proposedVersion, '—']]) {
      const cell = row.insertCell();
      if (!value) {
        cell.textContent = empty;
        continue;
      }
      const build = document.createElement('code');
      build.append(value.slice(0, 8), document.createElement('wbr'), value.slice(8));
      cell.appendChild(build);
    }
    if (gate.version && !gate.online) {
      const note = document.createElement('small');
      note.textContent = 'Last reported';
      row.cells[1].appendChild(note);
    }
    row.insertCell().textContent = gate.state;
    return row;
  });
  body.replaceChildren(...rows);
  if (focusedGate) body.querySelector(`[data-firmware-gate="${focusedGate}"] button`)?.focus();
}

async function loadFirmwareStatus() {
  if (firmwareUploading || firmwareStatusRequest) return;
  firmwareStatusRequest = true;
  const status = document.getElementById('firmwareMessage');
  try {
    const data = await apiJson('/api/firmware/status');
    if (firmwareUploading) return;
    renderFirmwareVersions(data);
    setFirmwareRowActions(data.controller && data.supported && data.trusted && !data.timingActive && !data.active && !firmwareFleetStarting,
      data.canDeploySaved && !firmwareFleetStarting);
    showFirmwareActionProgress('Upload', data.installing === true, undefined, 'Restarting…');
    showFirmwareActionProgress('Deploy', firmwareFleetStarting || data.canPause === true, data.fleetProgress);
    document.getElementById('firmwareRetry').hidden = !data.canRetry;
    document.getElementById('firmwarePause').hidden = !data.canPause;

    const message = data.message || (
      !data.supported ? 'This gate needs the USB migration to the dual-slot flash layout.' :
      !data.trusted ? 'Provision a firmware signing public key over USB.' :
      !data.controller ? 'Updates are managed by the Start Gate.' :
      data.timingActive ? 'An active run must finish before updating.' :
      data.waitingForFinish ? 'Waiting for the configured Finish Gate to register.' :
      !data.gates?.length ? 'No other gates have registered yet.' : 'Ready for an update.'
    );
    if (status.textContent !== message) status.textContent = message;
  } catch (err) {
    setFirmwareRowActions(false, false);
    status.textContent = `Waiting for the gate to respond. ${err.message}`;
  } finally {
    firmwareStatusRequest = false;
  }
}

function uploadFirmware(event) {
  const picker = event.currentTarget;
  const file = picker.files[0];
  picker.value = '';
  if (firmwareUploading || firmwareFleetStarting ||
      !document.querySelector('#firmwareGates [data-firmware-action="upload"]:enabled')) return;
  if (!file || !confirm('Install this package on the Start Gate? Timing pauses during the update.')) return;

  firmwareUploading = true;
  setFirmwareRowActions(false, false);
  showFirmwareActionProgress('Upload', true, 0);
  const status = document.getElementById('firmwareMessage');
  status.textContent = 'Uploading package…';

  const request = new XMLHttpRequest();
  const form = new FormData();
  form.append('package', file);
  request.open('POST', '/api/firmware/update');
  request.upload.addEventListener('progress', (transfer) => {
    const value = transfer.lengthComputable ? transfer.loaded * 100 / transfer.total : undefined;
    showFirmwareActionProgress('Upload', true, value, 'Uploading…');
  });
  request.addEventListener('loadend', () => {
    firmwareUploading = false;
    if (request.status >= 200 && request.status < 300) {
      showFirmwareActionProgress('Upload', true, undefined, request.status === 202 ? 'Restarting…' : 'Verifying…');
      loadFirmwareStatus();
    } else {
      showFirmwareActionProgress('Upload', false);
      let data;
      try { data = JSON.parse(request.responseText); } catch (_) { /* no JSON from a disconnected gate */ }
      status.textContent = data?.error || 'The upload did not complete. Refresh the gate status before retrying.';
    }
  });
  request.send(form);
}

async function firmwareAction(action) {
  const button = document.getElementById('firmware' + action[0].toUpperCase() + action.slice(1));
  const starting = action === 'deploy' || action === 'retry';
  if (button) button.disabled = true;
  if (starting) {
    firmwareFleetStarting = true;
    setFirmwareRowActions(false, false);
    showFirmwareActionProgress('Deploy', true);
  }
  try {
    await apiJson('/api/firmware/' + action, { method: 'POST' });
    firmwareFleetStarting = false;
    await loadFirmwareStatus();
  } catch (err) {
    firmwareFleetStarting = false;
    if (starting) showFirmwareActionProgress('Deploy', false);
    document.getElementById('firmwareMessage').textContent = err.message;
  } finally {
    if (button) button.disabled = false;
  }
}

setInterval(() => {
  if (!document.hidden && document.getElementById('page-config-firmware').classList.contains('active'))
    loadFirmwareStatus();
}, 2500);

// RESET PAGE
async function rebootDevice() {
  if (!confirm('Reboot the device? Settings will be preserved.')) return;
  try {
    const response = await fetch('/api/reboot', { method: 'POST' });
    if (!response.ok) throw new Error('HTTP ' + response.status);
    alert('Device is rebooting...');
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

async function factoryReset() {
  if (!confirm('Factory reset will erase ALL settings and riders. This cannot be undone. Continue?')) return;
  if (!confirm('Really? This will erase everything.')) return;
  try {
    const response = await fetch('/api/factory-reset', { method: 'POST' });
    if (!response.ok) throw new Error('HTTP ' + response.status);
    alert('Device is factory resetting...');
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

async function clearAllRiders() {
  if (!confirm('Delete all riders? Settings will be preserved.')) return;
  try {
    await apiJson('/api/riders', jsonOptions('DELETE', { all: true }));
    loadRiders();
    alert('All riders cleared!');
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

async function downloadConfig() {
  try {
    const response = await fetch('/api/config');
    const config = await response.json();
    const json = JSON.stringify(config, null, 2);
    const blob = new Blob([json], { type: 'application/json' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = 'mtb-gate-config-' + new Date().toISOString().slice(0, 10) + '.json';
    a.click();
  } catch (err) {
    alert('Error: ' + err.message);
  }
}

async function restoreConfig(file) {
  const msgEl = document.getElementById('restoreMessage');
  try {
    const text = await file.text();
    const config = JSON.parse(text);

    if (!confirm('Restore configuration from backup? The device will reboot after applying settings.')) return;

    msgEl.textContent = 'Restoring...';

    // Apply wifi config
    const wifiPayload = {};
    if (config.staSsid !== undefined) wifiPayload.staSsid = config.staSsid;
    if (config.wifiChannel !== undefined) wifiPayload.wifiChannel = config.wifiChannel;
    if (typeof config.apPassword === 'string' && config.apPassword !== '***') wifiPayload.apPassword = config.apPassword;
    if (typeof config.staPassword === 'string' && config.staPassword !== '***') wifiPayload.staPassword = config.staPassword;

    if (Object.keys(wifiPayload).length > 0) {
      await apiJson('/api/config/wifi', jsonOptions('PUT', wifiPayload));
    }

    // Restore the countdown and the legacy pressure sensor setting.
    const timePayload = {};
    if (config.triggerDelta !== undefined) timePayload.triggerDelta = config.triggerDelta;
    if (config.countdownSeconds !== undefined) timePayload.countdownSeconds = config.countdownSeconds;

    if (Object.keys(timePayload).length > 0) {
      await apiJson('/api/config/time', jsonOptions('PUT', timePayload));
    }

    if (config.retentionDays !== undefined) {
      const currentStorage = await apiJson('/api/config/storage');
      if (!currentStorage.managedByStart) {
        const storage = await apiJson('/api/config/storage', jsonOptions('PUT', { retentionDays: config.retentionDays }));
        renderStorageConfig(storage);
      }
    }

    // Apply gate/mac config (triggers reboot)
    const macPayload = {};
    if (config.gateNumber !== undefined) macPayload.gateNumber = config.gateNumber;
    if (config.peerMac !== undefined) macPayload.peerMac = config.peerMac;

    if (Object.keys(macPayload).length > 0) {
      await apiJson('/api/config/mac', jsonOptions('PUT', macPayload));
      msgEl.textContent = 'Config restored. Device is rebooting...';
    } else {
      msgEl.textContent = 'Config restored.';
    }
  } catch (err) {
    msgEl.textContent = 'Error: ' + err.message;
  }
}

// USER GUIDE PAGE
let userGuideLoaded = false;

async function loadUserGuide() {
  if (userGuideLoaded) return;

  const statusEl = document.getElementById('guideStatus');
  const contentEl = document.getElementById('guideContent');
  statusEl.textContent = 'Loading...';

  try {
    const response = await fetch(contentEl.dataset.docUrl);
    if (!response.ok) {
      throw new Error('HTTP ' + response.status + ' ' + response.statusText);
    }
    contentEl.innerHTML = renderMarkdown(await response.text());
    statusEl.textContent = '';
    userGuideLoaded = true;
  } catch (err) {
    statusEl.textContent = 'Error';
    contentEl.textContent = 'Failed to load the user guide: ' + err.message;
  }
}

// API DOCS PAGE
let loadedDocUrl = null;

function escapeHtml(value) {
  return String(value)
    .replaceAll('&', '&amp;')
    .replaceAll('<', '&lt;')
    .replaceAll('>', '&gt;')
    .replaceAll('"', '&quot;')
    .replaceAll("'", '&#39;');
}

function renderInlineMarkdown(value) {
  return escapeHtml(value)
    .replace(/`([^`]+)`/g, '<code>$1</code>')
    .replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>')
    .replace(/\[([^\]]+)\]\(([^)]+)\)/g, '<span>$1</span>');
}

function renderMarkdownTable(lines) {
  const rows = lines
    .filter((line, index) => index !== 1)
    .map((line) => line.trim().replace(/^\||\|$/g, '').split('|').map((cell) => renderInlineMarkdown(cell.trim())));
  if (rows.length === 0) return '';

  const [headers, ...bodyRows] = rows;
  const head = '<thead><tr>' + headers.map((cell) => '<th>' + cell + '</th>').join('') + '</tr></thead>';
  const body = '<tbody>' + bodyRows.map((row) => '<tr>' + row.map((cell) => '<td>' + cell + '</td>').join('') + '</tr>').join('') + '</tbody>';
  return '<div class="doc-table-wrap"><table>' + head + body + '</table></div>';
}

function renderMarkdown(text) {
  const lines = text.replace(/\r\n/g, '\n').split('\n');
  const html = [];
  let paragraph = [];
  let list = [];
  let code = [];
  let inCode = false;

  function flushParagraph() {
    if (paragraph.length === 0) return;
    html.push('<p>' + renderInlineMarkdown(paragraph.join(' ')) + '</p>');
    paragraph = [];
  }

  function flushList() {
    if (list.length === 0) return;
    html.push('<ul>' + list.map((item) => '<li>' + renderInlineMarkdown(item) + '</li>').join('') + '</ul>');
    list = [];
  }

  for (let index = 0; index < lines.length; index += 1) {
    const line = lines[index];

    if (line.startsWith('```')) {
      if (inCode) {
        html.push('<pre><code>' + escapeHtml(code.join('\n')) + '</code></pre>');
        code = [];
        inCode = false;
      } else {
        flushParagraph();
        flushList();
        inCode = true;
      }
      continue;
    }

    if (inCode) {
      code.push(line);
      continue;
    }

    if (/^\|.+\|$/.test(line) && /^\|[-:\s|]+\|$/.test(lines[index + 1] || '')) {
      flushParagraph();
      flushList();
      const tableLines = [line, lines[index + 1]];
      index += 2;
      while (index < lines.length && /^\|.+\|$/.test(lines[index])) {
        tableLines.push(lines[index]);
        index += 1;
      }
      index -= 1;
      html.push(renderMarkdownTable(tableLines));
      continue;
    }

    if (!line.trim()) {
      flushParagraph();
      flushList();
      continue;
    }

    const heading = /^(#{1,3})\s+(.+)$/.exec(line);
    if (heading) {
      flushParagraph();
      flushList();
      const level = heading[1].length + 1;
      html.push('<h' + level + '>' + renderInlineMarkdown(heading[2]) + '</h' + level + '>');
      continue;
    }

    const bullet = /^-\s+(.+)$/.exec(line);
    if (bullet) {
      flushParagraph();
      list.push(bullet[1]);
      continue;
    }

    paragraph.push(line.trim());
  }

  flushParagraph();
  flushList();
  if (inCode && code.length > 0) {
    html.push('<pre><code>' + escapeHtml(code.join('\n')) + '</code></pre>');
  }

  return html.join('');
}

async function loadDoc(button) {
  const targetButton = button || document.querySelector('.doc-tab.active') || document.querySelector('.doc-tab');
  if (!targetButton) return;
  if (loadedDocUrl === targetButton.dataset.docUrl) return;

  const titleEl = document.getElementById('docTitle');
  const statusEl = document.getElementById('docStatus');
  const contentEl = document.getElementById('docContent');

  loadedDocUrl = targetButton.dataset.docUrl;
  document.querySelectorAll('.doc-tab').forEach((tab) => tab.classList.toggle('active', tab === targetButton));
  titleEl.textContent = targetButton.dataset.docTitle || targetButton.textContent;
  statusEl.textContent = 'Loading...';
  contentEl.textContent = '';

  try {
    const response = await fetch(targetButton.dataset.docUrl);
    if (!response.ok) {
      throw new Error('HTTP ' + response.status + ' ' + response.statusText);
    }

    const text = await response.text();
    if (targetButton.dataset.docType === 'json') {
      const formatted = JSON.stringify(JSON.parse(text), null, 2);
      contentEl.innerHTML = '<pre><code>' + escapeHtml(formatted) + '</code></pre>';
    } else {
      contentEl.innerHTML = renderMarkdown(text);
    }
    statusEl.textContent = targetButton.dataset.docUrl;
  } catch (err) {
    loadedDocUrl = null;
    statusEl.textContent = 'Error';
    contentEl.textContent = 'Failed to load documentation: ' + err.message;
  }
}

function loadSelectedDoc() {
  loadDoc();
}

async function testApiEndpoint(endpoint) {
  const resultEl = document.getElementById('apiTestResult');
  resultEl.style.display = 'block';
  resultEl.textContent = 'Testing...';

  try {
    const options = endpoint === 'ping' ? { method: 'POST' } : {};
    const response = await fetch('/api/' + endpoint, options);
    if (!response.ok) {
      resultEl.textContent = 'Error: ' + response.status + ' ' + response.statusText;
      return;
    }
    const data = await response.json();
    resultEl.textContent = JSON.stringify(data, null, 2);
  } catch (err) {
    resultEl.textContent = 'Error: ' + err.message;
  }
}

// PEER COMMANDS PAGE
async function refreshPeerStatus() {
  await loadStatus(false);

  try {
    const clock = await apiJson('/api/peer/clock');
    const rttEl = document.getElementById('peerRtt');
    const offsetEl = document.getElementById('peerClockOffset');
    if (rttEl) rttEl.textContent = clock.lastRttMs > 0 ? clock.lastRttMs + 'ms' : 'Not measured';
    if (offsetEl) {
      if (clock.peerClockSynced) {
        offsetEl.textContent = clock.peerClockOffset + 'ms';
      } else {
        offsetEl.textContent = 'Not synced';
      }
    }
  } catch (_) { /* ignore */ }
}

async function sendPeerCommand(endpoint, button) {
  const resultEl = document.getElementById('peerResult');

  resultEl.style.display = 'block';
  resultEl.textContent = 'Loading…';

  if (button) button.disabled = true;

  try {
    const method = button?.dataset.peerMethod || 'POST';
    const response = await fetch(endpoint, { method, cache: 'no-store' });
    const data = await response.json().catch(() => ({}));
    resultEl.textContent = 'HTTP ' + response.status + ' ' + response.statusText + '\n\n' + JSON.stringify(data, null, 2);
    await refreshPeerStatus();
  } catch (err) {
    resultEl.textContent = 'Error: ' + err.message;
  } finally {
    if (button) button.disabled = false;
  }
}

// EVENT LISTENERS
document.getElementById('tapNfc').addEventListener('click', startNfcListen);
document.getElementById('refreshRiders').addEventListener('click', loadRiders);
document.getElementById('deleteAllRidersBtn').addEventListener('click', clearAllRiders);
document.getElementById('deleteAllResultsBtn').addEventListener('click', deleteAllResults);
document.getElementById('refreshFiles').addEventListener('click', () => loadFiles(currentFilePath));
document.getElementById('browseFilePath').addEventListener('click', () => loadFiles(document.getElementById('filePath').value));
document.getElementById('filePath').addEventListener('keydown', (event) => {
  if (event.key === 'Enter') loadFiles(event.target.value);
});

document.getElementById('fileFilter').addEventListener('input', () => {
  selectedFiles.clear();
  renderFileList();
});
document.getElementById('fileSort').addEventListener('change', renderFileList);
document.getElementById('selectAllFiles').addEventListener('change', (event) => {
  selectedFiles.clear();
  if (event.target.checked) {
    const rows = document.getElementById('fileList').rows;
    for (const row of rows) {
      const checkbox = row.querySelector('input[type="checkbox"]');
      if (checkbox) selectedFiles.add(checkbox.value);
    }
  }
  renderFileList();
});
document.getElementById('deleteSelectedFiles').addEventListener('click', deleteSelectedFiles);
document.getElementById('storageForm').addEventListener('submit', saveStorageConfig);

document.getElementById('firmwareRefresh').addEventListener('click', loadFirmwareStatus);
document.getElementById('firmwarePackage').addEventListener('change', uploadFirmware);
document.getElementById('firmwareRetry').addEventListener('click', () => firmwareAction('retry'));
document.getElementById('firmwarePause').addEventListener('click', () => firmwareAction('pause'));
document.getElementById('firmwareGates').addEventListener('click', (event) => {
  if (event.target.closest('a')) return;
  const row = event.target.closest('tr');
  const action = row?.querySelector('.firmware-row-action:enabled')?.dataset.firmwareAction;
  if (action === 'upload') {
    document.getElementById('firmwarePackage').click();
  } else if (action === 'deploy' && confirm('Install the Start Gate’s running firmware on all registered gates? Timing pauses during the update.')) {
    firmwareDeploymentGate = row.dataset.firmwareGate;
    firmwareAction('deploy');
  }
});

document.getElementById('saveWifiConfig').addEventListener('click', saveWifiConfig);
document.getElementById('savePeerConfig').addEventListener('click', savePeerConfig);

document.getElementById('testStatus').addEventListener('click', () => testApiEndpoint('status'));
document.getElementById('testRiders').addEventListener('click', () => testApiEndpoint('riders'));
document.getElementById('testPing').addEventListener('click', () => testApiEndpoint('ping'));
document.querySelectorAll('.doc-tab').forEach((button) => {
  button.addEventListener('click', () => loadDoc(button));
});

document.getElementById('rebootBtn').addEventListener('click', rebootDevice);
document.getElementById('factoryResetBtn').addEventListener('click', factoryReset);
document.getElementById('clearRidersBtn').addEventListener('click', clearAllRiders);
document.getElementById('downloadConfig').addEventListener('click', downloadConfig);
document.getElementById('restoreConfigFile').addEventListener('change', (e) => {
  if (e.target.files.length > 0) restoreConfig(e.target.files[0]);
  e.target.value = '';  // allow re-selecting same file
});
document.querySelectorAll('[data-peer-command]').forEach((button) => {
  button.addEventListener('click', () => sendPeerCommand(button.dataset.peerCommand, button));
});

// Initialize
const initialPage = window.location.hash.slice(1);
if (initialPage && PAGES.includes(initialPage)) {
  navigateTo(initialPage);
}

loadStatus(document.getElementById('page-results').classList.contains('active'));
loadRiders();
loadNetworkConfig();
loadStorageConfig();

Object.assign(globalThis, {
  loadStatus,
  loadRiders,
  loadFiles,
  loadNetworkConfig,
  sendPeerCommand
});
