'use strict';

let nextRequest = 0;
const pending = new Map();
let activeTransfer = false, startingTransfer = false, statusPending = false, initialized = false, refreshFiles = false;
let transfers = [], showHiddenFiles = false, maxBatchItems = 0;
let linkReview = null;
let clearingHistory = false, historyRevision = 0;
let closing = false, dragSource = null;
const fileAccessDenied = 5, fileServiceNotReady = 21, fileNotFound = 1168, fileOperationCancelled = 1223;
const symbolicLinksPresent = 0x10002;
const symbolicLinkDialog = document.getElementById('symbolic-link-dialog');
const showHidden = document.getElementById('show-hidden');
const clearTransfers = document.getElementById('clear-transfers');
const transferHistory = document.getElementById('transfer-history'), transferHistoryButton = document.getElementById('transfer-history-button');
const transferError = document.getElementById('transfer-error');
const filterMenu = document.getElementById('file-filter-menu');
const filterSort = document.getElementById('file-sort'), filterMin = document.getElementById('file-min'), filterMax = document.getElementById('file-max');
let filterPane = null, filterKind = null;

function request(action, data) {
    const requestId = ++nextRequest;
    return new Promise((resolve, reject) => {
        pending.set(requestId, { resolve, reject });
        hostBridge.send(action, Object.assign({ requestId }, data || {}));
    });
}

function size(value) {
    if (value == null) return '';
    const units = ['B', 'KB', 'MB', 'GB', 'TB', 'PB'];
    let i = 0;
    while (value >= 1024 && i < units.length - 1) { value /= 1024; ++i; }
    return (i ? value.toFixed(1) : value) + ' ' + units[i];
}

function join(path, name) {
    const windows = /^[A-Za-z]:[\\/]/.test(path) || path.startsWith('\\\\');
    const separator = windows ? '\\' : '/';
    return path.endsWith(separator) ? path + name : path + separator + name;
}

function parent(path) {
    if (!path || path === '/' || /^[A-Za-z]:[\\/]$/.test(path) || /^\\\\[^\\]+\\[^\\]+\\?$/.test(path)) return null;
    const windows = /^[A-Za-z]:[\\/]/.test(path) || path.startsWith('\\\\');
    const index = windows ? Math.max(path.lastIndexOf('/'), path.lastIndexOf('\\')) : path.lastIndexOf('/');
    if (index < 0) return null;
    if (index === 0 || (index === 2 && path[1] === ':')) return path.slice(0, index + 1);
    return path.slice(0, index);
}

function unquote(value) {
    value = value.trim();
    return value.length >= 2 && (value[0] === '"' || value[0] === "'") && value.endsWith(value[0]) ? value.slice(1, -1) : value;
}

function windowsPath(pane, path) { return /^[A-Za-z]:[\\/]/.test(path) || path.startsWith('\\\\') || /^[A-Za-z]:[\\/]/.test(pane.path || '') || (pane.path || '').startsWith('\\\\'); }

function splitFilePath(pane, path) {
    const index = windowsPath(pane, path) ? Math.max(path.lastIndexOf('/'), path.lastIndexOf('\\')) : path.lastIndexOf('/');
    const name = path.slice(index + 1);
    if (!name || name === '.' || name === '..') return null;
    return { name, directory: index < 0 ? '' : index === 0 || (index === 2 && path[1] === ':') ? path.slice(0, index + 1) : path.slice(0, index) };
}

function dateBound(value, end) {
    if (!value) return null;
    const date = new Date(value + 'T00:00:00');
    if (end) date.setDate(date.getDate() + 1);
    return date.getTime() - (end ? 1 : 0);
}

function filterQuery(pane) {
    const query = {};
    if (pane.sort) query.sort = pane.sort;
    if (pane.sizeMin !== '') query.minSize = String(Math.ceil(Number(pane.sizeMin) * 1048576));
    if (pane.sizeMax !== '') query.maxSize = String(Math.floor(Number(pane.sizeMax) * 1048576));
    if (pane.dateFrom) query.minModified = String(dateBound(pane.dateFrom, false));
    if (pane.dateTo) query.maxModified = String(dateBound(pane.dateTo, true));
    return query;
}

function closeFilter() { filterMenu.hidden = true; filterPane = null; filterKind = null; }

function openFilter(pane, kind, button) {
    if (filterPane === pane && filterKind === kind && !filterMenu.hidden) { closeFilter(); return; }
    filterPane = pane; filterKind = kind;
    const date = kind === 'date';
    filterSort.replaceChildren(new Option(t('No sort'), ''), new Option(date ? t('Oldest first') : t('Smallest first'), kind + 'Asc'), new Option(date ? t('Newest first') : t('Largest first'), kind + 'Desc'));
    filterSort.value = pane.sort.startsWith(kind) ? pane.sort : '';
    filterMin.type = filterMax.type = date ? 'date' : 'number';
    document.getElementById('file-min-label').textContent = date ? t('From') : t('Min (MB)');
    document.getElementById('file-max-label').textContent = date ? t('Through') : t('Max (MB)');
    filterMin.value = date ? pane.dateFrom : pane.sizeMin; filterMax.value = date ? pane.dateTo : pane.sizeMax;
    document.getElementById('filter-error').textContent = '';
    filterMenu.hidden = false;
    const rect = button.getBoundingClientRect();
    filterMenu.style.left = Math.max(4, Math.min(rect.left, innerWidth - filterMenu.offsetWidth - 4)) + 'px';
    filterMenu.style.top = Math.max(4, Math.min(rect.bottom + 3, innerHeight - filterMenu.offsetHeight - 4)) + 'px';
}

function applyFilter(clear) {
    const pane = filterPane, kind = filterKind;
    if (!pane) return;
    const min = clear ? '' : filterMin.value, max = clear ? '' : filterMax.value;
    const date = kind === 'date', sort = clear ? '' : filterSort.value;
    const bounds = date ? [dateBound(min, false), dateBound(max, true)] : [min === '' ? null : Math.ceil(Number(min) * 1048576), max === '' ? null : Math.floor(Number(max) * 1048576)];
    if (bounds.some(n => n !== null && (!Number.isSafeInteger(n) || (!date && n < 0))) || (bounds[0] !== null && bounds[1] !== null && bounds[0] > bounds[1])) {
        document.getElementById('filter-error').textContent = t('Enter a valid range.'); return;
    }
    if (date) { pane.dateFrom = min; pane.dateTo = max; } else { pane.sizeMin = min; pane.sizeMax = max; }
    if (sort || pane.sort.startsWith(kind)) pane.sort = sort;
    closeFilter(); browse(pane, pane.path || '');
}

document.getElementById('file-filter-apply').onclick = () => applyFilter(false);
document.getElementById('file-filter-clear').onclick = () => applyFilter(true);
document.addEventListener('pointerdown', event => { if (!filterMenu.hidden && !filterMenu.contains(event.target) && !event.target.closest('[data-filter]')) closeFilter(); });
document.addEventListener('keydown', event => { if (event.key === 'Escape' && !filterMenu.hidden) closeFilter(); });
window.addEventListener('resize', closeFilter);

function makePane(side) {
    const root = document.getElementById(side + '-pane');
    const pane = { side, path: null, selected: new Set(), anchor: -1, entries: [], nextOffset: null, busy: false, refreshing: null, pauseRefreshUntil: 0, refreshError: '',
        searchText: '', exactName: '', searchTimer: null, searchPending: false, sort: '', sizeMin: '', sizeMax: '', dateFrom: '', dateTo: '', lasso: null,
        input: root.querySelector('[data-path]'), table: root.querySelector('[data-files]'), incoming: root.querySelector('[data-incoming]'), wrap: root.querySelector('.vm-table-wrap'), error: root.querySelector('.field-warn'),
        search: root.querySelector('[data-search]'), clearSearch: root.querySelector('[data-clear-search]'), sizeButton: root.querySelector('[data-filter="size"]'), dateButton: root.querySelector('[data-filter="date"]'),
        up: root.querySelector('[data-action="up"]'), go: root.querySelector('[data-action="go"]'),
        more: root.querySelector('[data-action="more"]'), transfer: root.querySelector('[data-action="transfer"]') };
    pane.up.onclick = () => { const path = pane.exactName ? pane.path : parent(pane.path); if (path) browse(pane, path, 0, { navigate: true }); };
    pane.go.onclick = () => browse(pane, unquote(pane.input.value), 0, { navigate: true });
    pane.input.onkeydown = event => { if (event.key === 'Enter') { event.preventDefault(); pane.go.click(); } };
    pane.more.onclick = () => browse(pane, pane.path, pane.nextOffset);
    pane.transfer.onclick = () => startTransfer(pane);
    pane.sizeButton.onclick = () => openFilter(pane, 'size', pane.sizeButton);
    pane.dateButton.onclick = () => openFilter(pane, 'date', pane.dateButton);
    pane.search.oninput = () => { controls(); scheduleSearch(pane); };
    pane.clearSearch.onclick = () => { pane.search.value = ''; pane.search.focus(); controls(); scheduleSearch(pane, 0); };
    pane.search.onkeydown = event => { if (event.key === 'Enter') { event.preventDefault(); scheduleSearch(pane, 0); } };
    pane.search.onpaste = () => scheduleSearch(pane);
    for (const event of ['pointerdown', 'pointerup', 'keydown']) root.addEventListener(event, () => { pane.pauseRefreshUntil = performance.now() + 500; }, true);
    root.ondragover = event => {
        event.preventDefault();
        const allowed = canDrop(pane);
        pane.wrap.classList.toggle('drop-target', allowed);
        event.dataTransfer.dropEffect = allowed ? 'copy' : 'none';
    };
    root.ondragleave = event => { if (!root.contains(event.relatedTarget)) pane.wrap.classList.remove('drop-target'); };
    root.ondrop = event => {
        event.preventDefault();
        const source = canDrop(pane) ? dragSource.pane : null;
        endDrag();
        if (source) startTransfer(source);
    };
    pane.wrap.tabIndex = 0;
    pane.wrap.onpointerdown = event => {
        if (event.button !== 0 || !event.isPrimary || pane.busy || startingTransfer || dragSource || pane.lasso) return;
        const row = event.target.closest('tr');
        if (row && (row.closest('thead') || pane.incoming.contains(row) || pane.entries.length)) return;
        const bounds = pane.wrap.getBoundingClientRect(), top = bounds.top + pane.wrap.clientTop, left = bounds.left + pane.wrap.clientLeft;
        if (event.clientX < left || event.clientX >= left + pane.wrap.clientWidth || event.clientY < top || event.clientY >= top + pane.wrap.clientHeight) return;
        event.preventDefault(); pane.wrap.focus({ preventScroll: true });
        pane.lasso = { pointer: event.pointerId, origin: event.clientY - top + pane.wrap.scrollTop, y: event.clientY,
            initial: new Set(pane.selected), anchor: pane.anchor, toggle: event.ctrlKey || event.metaKey, additive: event.shiftKey };
        pane.wrap.setPointerCapture(event.pointerId);
        updateLasso(pane, event.clientY);
    };
    pane.wrap.onpointermove = event => { if (pane.lasso?.pointer === event.pointerId) updateLasso(pane, event.clientY); };
    pane.wrap.onpointerup = event => {
        if (pane.lasso?.pointer !== event.pointerId) return;
        updateLasso(pane, event.clientY); finishLasso(pane, false);
    };
    pane.wrap.onpointercancel = pane.wrap.onlostpointercapture = event => {
        if (pane.lasso?.pointer === event.pointerId) finishLasso(pane, true);
    };
    pane.wrap.onscroll = () => { if (pane.lasso) updateLasso(pane, pane.lasso.y); };
    pane.wrap.onkeydown = event => {
        if (event.key === 'Escape' && pane.lasso) {
            event.preventDefault(); finishLasso(pane, true);
        } else if ((event.ctrlKey || event.metaKey) && event.key.toLowerCase() === 'a') {
            event.preventDefault(); pane.selected = new Set(pane.entries.filter(transferable)); pane.anchor = -1; updateSelection(pane);
        }
    };
    return pane;
}

const host = makePane('host'), guest = makePane('guest');

document.addEventListener('contextmenu', event => event.preventDefault());

if (hostBridge.isMac) document.addEventListener('keydown', event => {
    if (event.metaKey && event.key.toLowerCase() === 'a' && event.target instanceof HTMLInputElement && event.target.type === 'text') {
        event.preventDefault(); event.target.select();
    }
});

function canTransfer() {
    return initialized && !closing && !activeTransfer && !startingTransfer && !clearingHistory && !host.busy && !guest.busy && !host.lasso && !guest.lasso && !!(host.path && guest.path);
}

function canDrop(pane) {
    return !!(dragSource && dragSource.pane !== pane && dragSource.path === dragSource.pane.path && dragSource.destination === pane.path && canTransfer());
}

function endDrag() {
    dragSource = null;
    for (const pane of [host, guest]) pane.wrap.classList.remove('drop-target');
}

document.addEventListener('dragover', event => {
    if (!event.defaultPrevented) { event.preventDefault(); event.dataTransfer.dropEffect = 'none'; }
});
document.addEventListener('drop', event => { event.preventDefault(); endDrag(); });
document.addEventListener('dragend', endDrag);

function controls() {
    showHidden.disabled = startingTransfer || host.busy || guest.busy;
    clearTransfers.disabled = clearingHistory || startingTransfer || !transfers.some(t => !pendingTransfer(t));
    for (const pane of [host, guest]) {
        const blocked = pane.busy || startingTransfer;
        pane.up.disabled = blocked || (!pane.exactName && !parent(pane.path));
        pane.go.disabled = blocked;
        pane.input.disabled = blocked;
        pane.search.disabled = !pane.path || startingTransfer;
        pane.clearSearch.hidden = !pane.search.value;
        pane.clearSearch.disabled = pane.search.disabled;
        pane.sizeButton.disabled = blocked || !pane.path;
        pane.dateButton.disabled = blocked || !pane.path;
        pane.dateButton.title = t('Sort or filter by modification date');
        for (const [kind, button, label, hasRange] of [['size', pane.sizeButton, t('Size'), pane.sizeMin !== '' || pane.sizeMax !== ''], ['date', pane.dateButton, t('Modified'), !!(pane.dateFrom || pane.dateTo)]]) {
            button.textContent = label + (pane.sort === kind + 'Asc' ? ' ↑' : pane.sort === kind + 'Desc' ? ' ↓' : ' ▾') + (hasRange ? ' *' : '');
            button.classList.toggle('filtered', hasRange || pane.sort.startsWith(kind));
        }
        pane.more.hidden = pane.nextOffset == null;
        pane.more.disabled = blocked;
        pane.transfer.disabled = !canTransfer() || !pane.selected.size;
        pane.transfer.textContent = (pane === host ? t('Send to VM') : t('Save to host')) + (pane.selected.size > 1 ? ' (' + pane.selected.size + ')' : '');
    }
}

function cell(row, value) {
    const td = row.insertCell(); td.textContent = value; return td;
}

function transferable(entry) { return entry.type === 'file' || entry.type === 'directory' || entry.symbolicLink === true; }

function updateSelection(pane) {
    for (let index = 0; index < pane.entries.length; ++index) pane.table.rows[index].classList.toggle('selected', pane.selected.has(pane.entries[index]));
    controls();
}

function updateLasso(pane, y) {
    const lasso = pane.lasso;
    lasso.y = y;
    const bounds = pane.wrap.getBoundingClientRect(), top = bounds.top + pane.wrap.clientTop;
    const header = pane.wrap.querySelector('thead').getBoundingClientRect();
    const current = Math.min(top + pane.wrap.clientHeight, Math.max(header.bottom, top, y)) - top + pane.wrap.scrollTop;
    const low = Math.min(lasso.origin, current), high = Math.max(lasso.origin, current);
    pane.selected = new Set(lasso.toggle || lasso.additive ? lasso.initial : []);
    pane.anchor = lasso.toggle || lasso.additive ? lasso.anchor : -1;
    if (high > low) {
        for (const [index, entry] of pane.entries.entries()) {
            if (!transferable(entry)) continue;
            const row = pane.table.rows[index].getBoundingClientRect();
            const rowTop = row.top - top + pane.wrap.scrollTop, rowBottom = row.bottom - top + pane.wrap.scrollTop;
            if (rowBottom <= low || rowTop >= high) continue;
            if (lasso.toggle && lasso.initial.has(entry)) pane.selected.delete(entry); else pane.selected.add(entry);
            if (current >= lasso.origin || pane.anchor < 0) pane.anchor = index;
        }
    }
    updateSelection(pane);
}

function finishLasso(pane, cancelled) {
    const lasso = pane.lasso; pane.lasso = null;
    if (cancelled) { pane.selected = lasso.initial; pane.anchor = lasso.anchor; }
    if (pane.wrap.hasPointerCapture(lasso.pointer)) pane.wrap.releasePointerCapture(lasso.pointer);
    pane.pauseRefreshUntil = performance.now() + 500; updateSelection(pane);
}

function drawPane(pane) {
    pane.table.replaceChildren();
    if (!pane.entries.length) {
        const td = pane.table.insertRow().insertCell(); td.colSpan = 4; td.className = 'empty-state'; td.textContent = t('No matching files or directories');
    }
    for (const [index, entry] of pane.entries.entries()) {
        const row = pane.table.insertRow();
        const label = cell(row, entry.name); label.title = entry.name;
        cell(row, entry.symbolicLink ? t('Symbolic link') : entry.type === 'directory' ? t('Directory') : entry.type === 'file' ? t('File') : t('Unsupported'));
        cell(row, entry.type === 'file' ? size(entry.size) : '');
        const modified = entry.modifiedMs == null ? null : new Date(entry.modifiedMs);
        const date = cell(row, modified ? modified.toLocaleDateString() : '—');
        if (modified) date.title = modified.toLocaleString();
        if (pane.selected.has(entry)) row.classList.add('selected');
        row.draggable = transferable(entry);
        row.ondragstart = event => {
            if (!transferable(entry) || !canTransfer()) { event.preventDefault(); return; }
            if (!pane.selected.has(entry)) { pane.selected = new Set([entry]); pane.anchor = index; updateSelection(pane); }
            dragSource = { pane, path: pane.path, destination: (pane === host ? guest : host).path };
            event.dataTransfer.effectAllowed = 'copy';
            event.dataTransfer.setData('text/plain', 'AppSandbox');
        };
        row.onclick = event => {
            pane.wrap.focus({ preventScroll: true });
            const additive = event.ctrlKey || event.metaKey;
            if (event.shiftKey && pane.anchor >= 0) {
                if (!additive) pane.selected.clear();
                for (let i = Math.min(pane.anchor, index); i <= Math.max(pane.anchor, index); ++i) {
                    if (transferable(pane.entries[i])) pane.selected.add(pane.entries[i]);
                }
            } else {
                if (!additive) pane.selected.clear();
                if (transferable(entry)) {
                    if (additive && pane.selected.has(entry)) pane.selected.delete(entry); else pane.selected.add(entry);
                }
                pane.anchor = index;
            }
            updateSelection(pane);
        };
        row.ondblclick = event => { if (!event.ctrlKey && !event.metaKey && !event.shiftKey && entry.type === 'directory' && !pane.busy && !startingTransfer) browse(pane, join(pane.path, entry.name), 0, { navigate: true }); };
    }
    if (!pane.entries.length && pane.incoming.rows.length) pane.table.rows[0].hidden = true;
}

function scheduleSearch(pane, delay = 250) {
    clearTimeout(pane.searchTimer);
    pane.searchTimer = setTimeout(() => {
        pane.searchTimer = null;
        if (pane.busy || startingTransfer) { pane.searchPending = true; return; }
        pane.searchPending = false;
        const value = unquote(pane.search.value);
        if (value.includes('/') || (windowsPath(pane, value) && value.includes('\\'))) {
            const absolute = value.startsWith('/') || /^[A-Za-z]:[\\/]/.test(value) || value.startsWith('\\\\');
            browse(pane, absolute || !pane.path ? value : join(pane.path, value), 0, { navigate: true });
        }
        else browse(pane, pane.path || '', 0, { search: value, exactName: '' });
    }, delay);
}

async function listRequest(pane, path, offset, search, exactName, ranges = true, background = false) {
    const query = Object.assign({ side: pane.side, offset, limit: 512,
        hideHidden: !showHiddenFiles, search, exactName, rememberDirectory: !background }, path === null ? {} : { path: path || '' }, ranges ? filterQuery(pane) : {});
    const retryDelay = 1000, deadline = performance.now() + 6000;
    for (;;) {
        try { return await request('file_list', query); }
        catch (error) {
            if (background || pane !== guest || error.code !== fileServiceNotReady || closing || performance.now() + retryDelay >= deadline) throw error;
            await new Promise(resolve => setTimeout(resolve, retryDelay));
            if (closing || performance.now() >= deadline) throw error;
        }
    }
}

async function browse(pane, path, offset = 0, options = {}) {
    if (closing || pane.busy || startingTransfer) return false;
    if (options.navigate) { clearTimeout(pane.searchTimer); pane.searchTimer = null; pane.searchPending = false; }
    if (filterPane === pane) closeFilter();
    pane.busy = true; pane.refreshError = ''; pane.error.textContent = ''; controls();
    try {
        await pane.refreshing;
        if (closing || startingTransfer) return false;
        let search = options.navigate ? '' : options.search ?? pane.searchText, exactName = options.navigate ? '' : options.exactName ?? pane.exactName;
        let data;
        try { data = await listRequest(pane, path, offset, search, exactName); }
        catch (error) {
            if (closing || error.code == null || error.code === fileServiceNotReady || error.code === fileOperationCancelled) throw error;
            if (path === null) data = await listRequest(pane, '', offset, search, exactName);
            else {
                const file = options.navigate && path ? splitFilePath(pane, path) : null;
                if (!file) throw error;
                data = await listRequest(pane, file.directory, 0, '', file.name, false);
                if (!data.entries.length) throw error;
                search = ''; exactName = data.entries[0].name;
                pane.sizeMin = pane.sizeMax = pane.dateFrom = pane.dateTo = pane.sort = '';
            }
        }
        pane.path = data.path; pane.input.value = data.path;
        pane.searchText = search; pane.exactName = exactName;
        if (options.navigate) pane.search.value = exactName || '';
        if (!offset) { pane.selected.clear(); pane.anchor = -1; pane.entries = []; }
        pane.entries.push(...data.entries);
        pane.nextOffset = data.nextOffset;
        if (!offset && exactName && pane.entries.length === 1 && transferable(pane.entries[0])) { pane.selected.add(pane.entries[0]); pane.anchor = 0; }
        drawPane(pane);drawIncoming(pane, true);return true;
    } catch (error) {
        pane.error.textContent = error.message;
        if (pane.path) pane.input.value = pane.path;
        return false;
    } finally { pane.busy = false; controls(); if (pane.searchPending) scheduleSearch(pane, 0); }
}

function refreshPane(pane) { return browse(pane, pane.path); }

function canRefresh(pane) {
    return initialized && !closing && !dragSource && !pane.lasso && pane.path !== null && !pane.busy && !startingTransfer &&
        !(pane === guest && activeTransfer) && !pane.searchTimer && !pane.searchPending &&
        filterPane !== pane && !symbolicLinkDialog.open && performance.now() >= pane.pauseRefreshUntil;
}

function sameEntry(a, b) { return a && b && a.name === b.name && a.type === b.type && !!a.symbolicLink === !!b.symbolicLink; }

async function refreshVisible(pane) {
    const path = pane.path, count = Math.max(512, pane.entries.length);
    let entries = [], offset = 0, data;
    try {
        do {
            data = await listRequest(pane, path, offset, pane.searchText, pane.exactName, true, true);
            if (!canRefresh(pane) || data.path !== path) return;
            entries.push(...data.entries);
            if (data.nextOffset !== null && data.nextOffset <= offset) return;
            offset = data.nextOffset;
        } while (offset !== null && entries.length < count);
    } catch (error) {
        if (!canRefresh(pane) || (error.code !== fileNotFound && error.code !== fileAccessDenied)) return;
        if (!pane.error.textContent || pane.error.textContent === pane.refreshError) {
            pane.refreshError = error.message; pane.error.textContent = pane.refreshError;
        }
        if (pane.entries.length) { pane.entries = []; pane.selected.clear(); pane.anchor = -1; pane.nextOffset = null; drawPane(pane); controls(); }
        return;
    }
    if (pane.refreshError && pane.error.textContent === pane.refreshError) pane.error.textContent = '';
    pane.refreshError = '';
    const changed = entries.length !== pane.entries.length || entries.some((entry, index) => {
        const old = pane.entries[index];
        return !sameEntry(entry, old) || entry.size !== old.size || entry.modifiedMs !== old.modifiedMs;
    });
    if (changed) {
        const selected = new Map([...pane.selected].map(entry => [entry.name, entry]));
        const anchor = pane.entries[pane.anchor], scrollTop = pane.wrap.scrollTop, scrollLeft = pane.wrap.scrollLeft;
        pane.entries = entries;
        pane.selected = new Set(entries.filter(entry => sameEntry(entry, selected.get(entry.name))));
        pane.anchor = entries.findIndex(entry => sameEntry(entry, anchor));
        drawPane(pane); pane.wrap.scrollTop = scrollTop; pane.wrap.scrollLeft = scrollLeft;
    }
    if (changed || pane.nextOffset !== offset) {
        pane.nextOffset = offset; controls();
    }
    drawIncoming(pane, true);
}

function refreshDirectory(pane) {
    if (pane.refreshing || !canRefresh(pane)) return;
    pane.refreshing = refreshVisible(pane).finally(() => { pane.refreshing = null; });
}

function pathName(path) {
    const windows = /^[A-Za-z]:[\\/]/.test(path) || path.startsWith('\\\\');
    return path.split(windows ? /[\\/]/ : '/').filter(Boolean).pop() || path;
}

function transferName(transfer) { return pathName(transfer.direction === 'toGuest' ? transfer.hostPath : transfer.guestPath); }
function transferDestination(transfer) { return transfer.direction === 'toGuest' ? transfer.guestPath : transfer.hostPath; }
function transferState(transfer) { return ({ queued: t('Queued'), running: t('Transferring'), cancelling: t('Cancelling'), completed: t('Completed'), cancelled: t('Cancelled'), failed: t('Failed') })[transfer.state] || transfer.state; }
function pendingTransfer(transfer) { return ['queued', 'running', 'cancelling'].includes(transfer.state); }
function transferErrorText(transfer) { return transfer.errorCode === symbolicLinksPresent ? t('Symbolic links were found. Skip them on retry, or cancel the transfer.') : transfer.error; }

function transferPercent(transfer) {
    return transfer.state === 'completed' ? 100 : transfer.state === 'queued' ? 0 : transfer.bytesTotal > 0 ? Math.min(100, Math.floor(100 * transfer.bytesTransferred / transfer.bytesTotal)) : null;
}

function transferProgress(transfer) {
    let progress = size(transfer.bytesTransferred);
    if (transfer.bytesTotal != null) {
        progress += ' / ' + size(transfer.bytesTotal);
        if (transfer.bytesTotal) progress += ' (' + transferPercent(transfer) + '%)';
    } else if (transfer.mode === 'directory') progress += ' (' + transfer.filesCompleted + t(' files)');
    if (transfer.state === 'running') progress += ' · ' + size(transfer.bytesPerSecond) + '/s';
    if (transfer.state === 'completed' && transfer.symbolicLinksSkipped) progress += ' · ' + transfer.symbolicLinksSkipped + t(' symbolic link') + (transfer.symbolicLinksSkipped === 1 ? '' : 's') + t(' skipped');
    return progress;
}

function orderedTransfers() {
    return [...transfers.filter(t => t.state === 'running' || t.state === 'cancelling'),
        ...transfers.filter(t => t.state === 'queued').reverse(), ...transfers.filter(t => !pendingTransfer(t))];
}

function incomingHere(pane, transfer) {
    if ((transfer.direction === 'toGuest') !== (pane === guest)) return false;
    if (pane.path === null) return false;
    const directory = parent(transferDestination(transfer));
    if (!directory) return false;
    if (!windowsPath(pane, directory)) return pane.path === directory;
    const normalize = path => path.replace(/\\/g, '/').replace(/\/+$/, '').toLowerCase();
    return normalize(pane.path) === normalize(directory);
}

function drawIncoming(pane, listed = false) {
    const existing = new Map(Array.from(pane.incoming.rows, row => [row.dataset.transferId, row]));
    let index = 0;
    for (const transfer of orderedTransfers()) {
        if (!incomingHere(pane, transfer) || (!pendingTransfer(transfer) && (listed || transfer.state !== 'completed' || !existing.has(transfer.transferId)))) continue;
        const destination = transferDestination(transfer), name = pathName(destination);
        let row = existing.get(transfer.transferId);
        existing.delete(transfer.transferId);
        if (!row) {
            row = pane.incoming.insertRow(); row.className = 'incoming-transfer'; row.dataset.transferId = transfer.transferId;
            const label = cell(row, '');
            const filename = document.createElement('div'); filename.className = 'transfer-name'; filename.textContent = name; filename.title = destination;
            const progress = document.createElement('div'); progress.className = 'prereq-progress'; progress.setAttribute('role', 'progressbar'); progress.setAttribute('aria-label', name);
            const bar = document.createElement('div'); bar.className = 'prereq-progress-bar'; progress.append(bar); label.append(filename, progress);
            cell(row, transfer.mode === 'directory' ? t('Directory') : t('File')); cell(row, ''); cell(row, '');
        }
        const percent = transferPercent(transfer), progress = row.querySelector('.prereq-progress');
        progress.classList.toggle('indeterminate', percent === null);
        progress.firstElementChild.style.width = percent === null ? '' : percent + '%';
        if (percent === null) progress.removeAttribute('aria-valuenow'); else progress.setAttribute('aria-valuenow', percent);
        row.cells[2].textContent = size(transfer.bytesTotal ?? transfer.bytesTransferred);
        row.cells[3].textContent = transferState(transfer);
        row.title = destination + '\n' + transferProgress(transfer);
        if (pane.incoming.rows[index] !== row) pane.incoming.insertBefore(row, pane.incoming.rows[index] || null);
        ++index;
    }
    for (const row of existing.values()) row.remove();
    if (!pane.entries.length && pane.table.rows.length) pane.table.rows[0].hidden = index > 0;
}

function drawTransfers() {
    for (const pane of [host, guest]) drawIncoming(pane);
    const count = transfers.filter(pendingTransfer).length;
    transferHistoryButton.title = count ? t('Transfer history (') + count + t(' active)') : t('Transfer history');
    transferHistoryButton.setAttribute('aria-label', transferHistoryButton.title);
    if (transferHistory.hidden) return;
    const table = document.getElementById('transfers'); table.replaceChildren();
    if (!transfers.length) {
        const td = table.insertRow().insertCell(); td.className = 'empty-state'; td.textContent = t('No transfers');
    }
    for (const transfer of orderedTransfers()) {
        const entry = table.insertRow().insertCell();
        const name = document.createElement('div'); name.className = 'transfer-name';
        name.textContent = transferName(transfer); name.title = transfer.hostPath + '\n' + transfer.guestPath;
        entry.append(name);
        const destination = document.createElement('div'); destination.className = 'transfer-details transfer-destination';
        const destinationPath = transferDestination(transfer);
        destination.textContent = t('To: ') + destinationPath; destination.title = destinationPath; entry.append(destination);
        const details = document.createElement('div'); details.className = 'transfer-details'; details.textContent = transferProgress(transfer);
        entry.append(details);
        const action = document.createElement('div'); action.className = 'transfer-state'; entry.append(action);
        const state = document.createElement('span'); state.className = 'transfer-details';
        state.textContent = (transfer.direction === 'toGuest' ? t('To VM') : t('To host')) + ' · ' + transferState(transfer);
        state.title = transferErrorText(transfer) || state.textContent;
        if (transfer.error && transfer.state === 'failed') state.style.color = 'var(--warning)';
        action.append(state);
        if (pendingTransfer(transfer)) {
            const button = document.createElement('button'); button.textContent = t('Cancel'); button.disabled = transfer.state === 'cancelling';
            button.onclick = async () => {
                button.disabled = true;
                try { await request('file_transfer_cancel', { transferId: transfer.transferId }); }
                catch (error) { setTransferError(error.message); }
                await refreshTransfers();
            }; action.append(button);
        } else if (transfer.state === 'failed' || transfer.state === 'cancelled') {
            const button = document.createElement('button'); button.textContent = t('Retry'); button.disabled = activeTransfer || startingTransfer || clearingHistory;
            button.onclick = () => begin({ direction: transfer.direction, mode: transfer.mode, hostPath: transfer.hostPath, guestPath: transfer.guestPath },
                'file_transfer_start', transfer.errorCode === symbolicLinksPresent ? new Set() : null);
            action.append(button);
        }
        if (transfer.error && transfer.state === 'failed') {
            const error = document.createElement('div'); error.className = 'transfer-details'; error.textContent = transferErrorText(transfer);
            error.style.color = 'var(--warning)'; entry.append(error);
        }
    }
}

function setTransferError(message) { transferError.textContent = message; transferError.title = message; }

function toggleTransferHistory(open) {
    transferHistory.hidden = !open;
    transferHistoryButton.setAttribute('aria-expanded', String(open));
    if (open) { drawTransfers(); refreshTransfers(); }
}

transferHistoryButton.onclick = () => toggleTransferHistory(transferHistory.hidden);
document.addEventListener('pointerdown', event => {
    if (!transferHistory.hidden && !transferHistory.contains(event.target) && !transferHistoryButton.contains(event.target)) toggleTransferHistory(false);
});
document.addEventListener('keydown', event => {
    if (event.key === 'Escape' && !transferHistory.hidden) { toggleTransferHistory(false); transferHistoryButton.focus(); }
});

function updateTransfers(data) {
    const wasActive = activeTransfer;
    const failed = data.transfers.find(transfer => transfer.state === 'failed' && transfers.some(previous => previous.transferId === transfer.transferId && pendingTransfer(previous)));
    if (failed) setTransferError(transferName(failed) + ': ' + transferErrorText(failed));
    if (linkReview) {
        for (const transfer of data.transfers) {
            if (linkReview.ids.has(transfer.transferId) && transfer.state === 'failed' && transfer.errorCode === symbolicLinksPresent)
                linkReview.failed.add(transferName(transfer));
        }
    }
    transfers = data.transfers;
    activeTransfer = transfers.some(pendingTransfer);
    drawTransfers(); controls();
    if ((wasActive || refreshFiles) && !activeTransfer && !startingTransfer) {
        refreshFiles = false;
        for (const pane of [host, guest]) { if (pane.path === null) refreshPane(pane); else refreshDirectory(pane); }
    }
    if (linkReview && !activeTransfer && !startingTransfer && !clearingHistory && !closing) {
        const review = linkReview; linkReview = null;
        if (review.failed.size) {
            const retry = review.data.items ? Object.assign({}, review.data, { items: review.data.items.filter(item => review.failed.has(item.name)) }) : review.data;
            begin(retry, review.operation, new Set());
        }
    }
}

async function refreshTransfers() {
    if (closing || statusPending || clearingHistory) return;
    statusPending = true;
    const revision = historyRevision;
    try {
        const data = await request('file_transfer_list', { hideCleared: true });
        if (revision === historyRevision) updateTransfers(data);
    } catch (error) { if (revision === historyRevision) setTransferError(error.message); }
    finally { statusPending = false; }
}

clearTransfers.onclick = async () => {
    if (clearingHistory || startingTransfer) return;
    clearingHistory = true; ++historyRevision; controls();
    try { updateTransfers(await request('file_transfer_clear')); setTransferError(''); }
    catch (error) { setTransferError(error.message); }
    finally { clearingHistory = false; controls(); }
    await refreshTransfers();
};

function confirmSkipLinks() {
    symbolicLinkDialog.returnValue = 'cancel';
    return new Promise(resolve => {
        symbolicLinkDialog.addEventListener('close', () => resolve(symbolicLinkDialog.returnValue === 'skip'), { once: true });
        symbolicLinkDialog.showModal();
    });
}

async function begin(data, operation = 'file_transfer_start', knownLinks = null) {
    if (activeTransfer || startingTransfer || clearingHistory) return;
    startingTransfer = true; setTransferError(''); controls();
    try {
        if (knownLinks) {
            if (!await confirmSkipLinks()) return;
            if (data.items) {
                const items = data.items.filter(item => !knownLinks.has(item.name));
                if (!items.length) return;
                data = Object.assign({}, data, { items });
            }
            data = Object.assign({}, data, { skipSymbolicLinks: true });
        }
        await Promise.all([host.refreshing, guest.refreshing]);
        if (closing || activeTransfer) return;
        let response;
        try { response = await request(operation, data); }
        catch (error) {
            if (error.code !== symbolicLinksPresent || data.skipSymbolicLinks) throw error;
            if (!await confirmSkipLinks()) return;
            data = Object.assign({}, data, { skipSymbolicLinks: true });
            response = await request(operation, data);
        }
        const added = response.transfers || [response];
        if (!data.skipSymbolicLinks) linkReview = { data, operation, ids: new Set(added.map(t => t.transferId)), failed: new Set() };
        refreshFiles = true;
        const existing = new Set(transfers.map(t => t.transferId));
        transfers = added.filter(t => !existing.has(t.transferId)).reverse().concat(transfers);
        activeTransfer = transfers.some(pendingTransfer); drawTransfers();
    } catch (error) { setTransferError(error.message); }
    finally { startingTransfer = false; controls(); }
    await refreshTransfers();
}

function startTransfer(pane) {
    if (!canTransfer()) return;
    const selected = pane.entries.filter(entry => pane.selected.has(entry));
    if (!selected.length) return;
    if (selected.length > maxBatchItems) { pane.error.textContent = t('Select up to ') + maxBatchItems + t(' files and folders at a time.'); return; }
    const direction = pane === host ? 'toGuest' : 'fromGuest';
    const links = new Set(selected.filter(entry => entry.symbolicLink).map(entry => entry.name));
    begin({ direction, hostPath: host.path, guestPath: guest.path,
        items: selected.map(entry => ({ name: entry.name, mode: entry.type === 'directory' ? 'directory' : 'file' })) },
        'file_transfer_batch', links.size ? links : null);
}

document.getElementById('close').onclick = () => { closing = true; hostBridge.send('close'); };
window.addEventListener('pagehide', () => { closing = true; });
showHidden.onclick = () => {
    showHiddenFiles = !showHiddenFiles;
    showHidden.textContent = showHiddenFiles ? t('Hide hidden and dot files') : t('Show hidden and dot files');
    refreshPane(host); refreshPane(guest);
};
window.onHostMessage = async message => {
    if (message.type === 'ready' && !initialized) {
        initialized = true; maxBatchItems = message.maxBatchItems;
        await refreshTransfers(); refreshPane(host); refreshPane(guest);
        setInterval(refreshTransfers, 1000);
        setInterval(() => { refreshDirectory(host); refreshDirectory(guest); }, 333);
    } else if (message.type === 'result') {
        const item = pending.get(message.requestId); if (!item) return;
        pending.delete(message.requestId);
        if (message.error) item.reject(Object.assign(new Error(message.error), { code: message.errorCode })); else item.resolve(message.result);
    }
};
if (hostBridge.isWebView2) window.chrome.webview.addEventListener('message', event => window.onHostMessage(event.data));
controls(); hostBridge.send('uiReady');
