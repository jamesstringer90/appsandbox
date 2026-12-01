'use strict';

let nextRequest = 0;
const pending = new Map();
let activeTransfer = false, startingTransfer = false, statusPending = false, initialized = false, refreshFiles = false;
let transfers = [], showHiddenFiles = false, maxBatchItems = 0;
let clearingHistory = false, historyRevision = 0;
const symbolicLinksPresent = 0x10002;
const symbolicLinkDialog = document.getElementById('symbolic-link-dialog');
const showHidden = document.getElementById('show-hidden');
const clearTransfers = document.getElementById('clear-transfers');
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
    filterSort.replaceChildren(new Option('No sort', ''), new Option(date ? 'Oldest first' : 'Smallest first', kind + 'Asc'), new Option(date ? 'Newest first' : 'Largest first', kind + 'Desc'));
    filterSort.value = pane.sort.startsWith(kind) ? pane.sort : '';
    filterMin.type = filterMax.type = date ? 'date' : 'number';
    document.getElementById('file-min-label').textContent = date ? 'From' : 'Min (MB)';
    document.getElementById('file-max-label').textContent = date ? 'Through' : 'Max (MB)';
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
        document.getElementById('filter-error').textContent = 'Enter a valid range.'; return;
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
    const pane = { side, path: null, selected: new Set(), anchor: -1, entries: [], nextOffset: null, busy: false,
        searchText: '', exactName: '', searchTimer: null, searchPending: false, sort: '', sizeMin: '', sizeMax: '', dateFrom: '', dateTo: '', metadata: false,
        input: root.querySelector('[data-path]'), table: root.querySelector('tbody'), wrap: root.querySelector('.vm-table-wrap'), error: root.querySelector('.field-warn'),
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
    pane.wrap.tabIndex = 0;
    pane.wrap.onkeydown = event => {
        if ((event.ctrlKey || event.metaKey) && event.key.toLowerCase() === 'a') {
            event.preventDefault(); pane.selected = new Set(pane.entries.filter(transferable)); pane.anchor = -1; updateSelection(pane);
        }
    };
    return pane;
}

const host = makePane('host'), guest = makePane('guest');

function controls() {
    const running = activeTransfer || startingTransfer;
    showHidden.disabled = running || host.busy || guest.busy;
    clearTransfers.disabled = clearingHistory || startingTransfer || !transfers.some(t => !pendingTransfer(t));
    for (const pane of [host, guest]) {
        const other = pane === host ? guest : host;
        const blocked = pane.busy || (pane === guest && running);
        pane.up.disabled = blocked || (!pane.exactName && !parent(pane.path));
        pane.go.disabled = blocked;
        pane.input.disabled = blocked;
        pane.search.disabled = !pane.path || (pane === guest && running);
        pane.clearSearch.hidden = !pane.search.value;
        pane.clearSearch.disabled = pane.search.disabled;
        pane.sizeButton.disabled = blocked || !pane.path;
        pane.dateButton.disabled = blocked || !pane.path || !pane.metadata;
        pane.dateButton.title = pane.metadata ? 'Sort or filter by modification date' : 'Modification dates require an updated guest agent';
        for (const [kind, button, label, hasRange] of [['size', pane.sizeButton, 'Size', pane.sizeMin !== '' || pane.sizeMax !== ''], ['date', pane.dateButton, 'Modified', !!(pane.dateFrom || pane.dateTo)]]) {
            button.textContent = label + (pane.sort === kind + 'Asc' ? ' ↑' : pane.sort === kind + 'Desc' ? ' ↓' : ' ▾') + (hasRange ? ' *' : '');
            button.classList.toggle('filtered', hasRange || pane.sort.startsWith(kind));
        }
        pane.more.hidden = pane.nextOffset == null;
        pane.more.disabled = blocked;
        pane.transfer.disabled = running || clearingHistory || pane.busy || other.busy || !pane.path || !other.path ||
            !pane.selected.size;
        pane.transfer.textContent = (pane === host ? 'Send to VM' : 'Save to host') + (pane.selected.size > 1 ? ' (' + pane.selected.size + ')' : '');
    }
}

function cell(row, value) {
    const td = row.insertCell(); td.textContent = value; return td;
}

function transferable(entry) { return entry.type === 'file' || entry.type === 'directory'; }

function updateSelection(pane) {
    for (let index = 0; index < pane.entries.length; ++index) pane.table.rows[index].classList.toggle('selected', pane.selected.has(pane.entries[index]));
    controls();
}

function drawPane(pane) {
    pane.table.replaceChildren();
    if (!pane.entries.length) {
        const td = pane.table.insertRow().insertCell(); td.colSpan = 4; td.className = 'empty-state'; td.textContent = 'No matching files or directories';
    }
    for (const [index, entry] of pane.entries.entries()) {
        const row = pane.table.insertRow();
        const label = cell(row, entry.name); label.title = entry.name;
        cell(row, entry.type === 'directory' ? 'Directory' : entry.type === 'file' ? 'File' : 'Unsupported');
        cell(row, entry.type === 'file' ? size(entry.size) : '');
        const modified = entry.modifiedMs == null ? null : new Date(entry.modifiedMs);
        const date = cell(row, modified ? modified.toLocaleDateString() : '—');
        if (modified) date.title = modified.toLocaleString();
        if (pane.selected.has(entry)) row.classList.add('selected');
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
        row.ondblclick = event => { if (!event.ctrlKey && !event.metaKey && !event.shiftKey && entry.type === 'directory' && !pane.busy && !(pane === guest && activeTransfer)) browse(pane, join(pane.path, entry.name), 0, { navigate: true }); };
    }
}

function scheduleSearch(pane, delay = 250) {
    clearTimeout(pane.searchTimer);
    pane.searchTimer = setTimeout(() => {
        pane.searchTimer = null;
        if (pane.busy || (pane === guest && (activeTransfer || startingTransfer))) { pane.searchPending = true; return; }
        pane.searchPending = false;
        const value = unquote(pane.search.value);
        if (value.includes('/') || (windowsPath(pane, value) && value.includes('\\'))) {
            const absolute = value.startsWith('/') || /^[A-Za-z]:[\\/]/.test(value) || value.startsWith('\\\\');
            browse(pane, absolute || !pane.path ? value : join(pane.path, value), 0, { navigate: true });
        }
        else browse(pane, pane.path || '', 0, { search: value, exactName: '' });
    }, delay);
}

function listRequest(pane, path, offset, search, exactName, ranges = true) {
    return request('file_list', Object.assign({ side: pane.side, offset, limit: 512,
        hideHidden: !showHiddenFiles, search, exactName, rememberDirectory: true }, path === null ? {} : { path: path || '' }, ranges ? filterQuery(pane) : {}));
}

async function browse(pane, path, offset = 0, options = {}) {
    if (pane.busy || (pane === guest && (activeTransfer || startingTransfer))) return false;
    if (options.navigate) { clearTimeout(pane.searchTimer); pane.searchTimer = null; pane.searchPending = false; }
    if (filterPane === pane) closeFilter();
    pane.busy = true; pane.error.textContent = ''; controls();
    try {
        let search = options.navigate ? '' : options.search ?? pane.searchText, exactName = options.navigate ? '' : options.exactName ?? pane.exactName;
        let data;
        try { data = await listRequest(pane, path, offset, search, exactName); }
        catch (error) {
            const file = options.navigate && path ? splitFilePath(pane, path) : null;
            if (!file) throw error;
            data = await listRequest(pane, file.directory, 0, '', file.name, false);
            if (!data.entries.length) throw error;
            search = ''; exactName = data.entries[0].name;
            pane.sizeMin = pane.sizeMax = pane.dateFrom = pane.dateTo = pane.sort = '';
        }
        pane.path = data.path; pane.input.value = data.path;
        pane.searchText = search; pane.exactName = exactName; pane.metadata = data.modifiedAvailable !== false;
        if (options.navigate) pane.search.value = exactName || '';
        if (!offset) { pane.selected.clear(); pane.anchor = -1; pane.entries = []; }
        pane.entries.push(...data.entries);
        pane.nextOffset = data.nextOffset;
        if (!offset && exactName && pane.entries.length === 1 && transferable(pane.entries[0])) { pane.selected.add(pane.entries[0]); pane.anchor = 0; }
        drawPane(pane);return true;
    } catch (error) {
        pane.error.textContent = error.message;
        if (pane.path) pane.input.value = pane.path;
        return false;
    } finally { pane.busy = false; controls(); if (pane.searchPending) scheduleSearch(pane, 0); }
}

async function refreshPane(pane) {
    if (pane.path !== null) return browse(pane, pane.path);
    if (!await browse(pane, null)) return browse(pane, '');
}

function transferName(transfer) {
    const path = transfer.direction === 'toGuest' ? transfer.hostPath : transfer.guestPath;
    const windows = /^[A-Za-z]:[\\/]/.test(path) || path.startsWith('\\\\');
    return path.split(windows ? /[\\/]/ : '/').filter(Boolean).pop() || path;
}

function pendingTransfer(transfer) { return ['queued', 'running', 'cancelling'].includes(transfer.state); }

function drawTransfers() {
    const table = document.getElementById('transfers'); table.replaceChildren();
    if (!transfers.length) {
        const td = table.insertRow().insertCell(); td.className = 'empty-state'; td.textContent = 'No transfers';
    }
    const ordered = [...transfers.filter(t => t.state === 'running' || t.state === 'cancelling'),
        ...transfers.filter(t => t.state === 'queued').reverse(), ...transfers.filter(t => !pendingTransfer(t))];
    for (const transfer of ordered) {
        const entry = table.insertRow().insertCell();
        const name = document.createElement('div'); name.className = 'transfer-name';
        name.textContent = transferName(transfer); name.title = transfer.hostPath + '\n' + transfer.guestPath;
        entry.append(name);
        const destination = document.createElement('div'); destination.className = 'transfer-details transfer-destination';
        const destinationPath = transfer.direction === 'toGuest' ? transfer.guestPath : transfer.hostPath;
        destination.textContent = 'To: ' + destinationPath; destination.title = destinationPath; entry.append(destination);
        let progress = size(transfer.bytesTransferred);
        if (transfer.bytesTotal != null) {
            progress += ' / ' + size(transfer.bytesTotal);
            if (transfer.bytesTotal) progress += ' (' + Math.floor(100 * transfer.bytesTransferred / transfer.bytesTotal) + '%)';
        } else if (transfer.mode === 'directory') progress += ' (' + transfer.filesCompleted + ' files)';
        if (transfer.state === 'running') progress += ' · ' + size(transfer.bytesPerSecond) + '/s';
        if (transfer.state === 'completed' && transfer.symbolicLinksSkipped) progress += ' · ' + transfer.symbolicLinksSkipped + ' symbolic link' + (transfer.symbolicLinksSkipped === 1 ? '' : 's') + ' skipped';
        const details = document.createElement('div'); details.className = 'transfer-details'; details.textContent = progress;
        entry.append(details);
        const action = document.createElement('div'); action.className = 'transfer-state'; entry.append(action);
        const state = document.createElement('span'); state.className = 'transfer-details';
        state.textContent = (transfer.direction === 'toGuest' ? 'To VM' : 'To host') + ' · ' + (({ queued: 'Queued', running: 'Transferring', cancelling: 'Cancelling', completed: 'Completed', cancelled: 'Cancelled', failed: 'Failed' })[transfer.state] || transfer.state);
        state.title = transfer.error || state.textContent;
        if (transfer.error && transfer.state === 'failed') state.style.color = 'var(--warning)';
        action.append(state);
        if (pendingTransfer(transfer)) {
            const button = document.createElement('button'); button.textContent = 'Cancel'; button.disabled = transfer.state === 'cancelling';
            button.onclick = async () => {
                button.disabled = true;
                try { await request('file_transfer_cancel', { transferId: transfer.transferId }); }
                catch (error) { document.getElementById('transfer-error').textContent = error.message; }
                await refreshTransfers();
            }; action.append(button);
        } else if (transfer.state === 'failed' || transfer.state === 'cancelled') {
            const button = document.createElement('button'); button.textContent = 'Retry'; button.disabled = activeTransfer || startingTransfer || clearingHistory;
            button.onclick = () => begin({ direction: transfer.direction, mode: transfer.mode, hostPath: transfer.hostPath, guestPath: transfer.guestPath });
            action.append(button);
        }
        if (transfer.error && transfer.state === 'failed') {
            const error = document.createElement('div'); error.className = 'transfer-details'; error.textContent = transfer.error;
            error.style.color = 'var(--warning)'; entry.append(error);
        }
    }
}

function updateTransfers(data) {
    const wasActive = activeTransfer;
    transfers = data.transfers;
    activeTransfer = transfers.some(pendingTransfer);
    drawTransfers(); controls();
    if ((wasActive || refreshFiles) && !activeTransfer && !startingTransfer) {
        refreshFiles = false;
        refreshPane(host); refreshPane(guest);
    }
}

async function refreshTransfers() {
    if (statusPending || clearingHistory) return;
    statusPending = true;
    const revision = historyRevision;
    try {
        const data = await request('file_transfer_list', { hideCleared: true });
        if (revision === historyRevision) updateTransfers(data);
    } catch (error) { if (revision === historyRevision) document.getElementById('transfer-error').textContent = error.message; }
    finally { statusPending = false; }
}

clearTransfers.onclick = async () => {
    if (clearingHistory || startingTransfer) return;
    clearingHistory = true; ++historyRevision; controls();
    try { updateTransfers(await request('file_transfer_clear')); }
    catch (error) { document.getElementById('transfer-error').textContent = error.message; }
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

async function begin(data, operation = 'file_transfer_start') {
    if (activeTransfer || startingTransfer || clearingHistory) return;
    startingTransfer = true; document.getElementById('transfer-error').textContent = ''; controls();
    try {
        let response;
        try { response = await request(operation, data); }
        catch (error) {
            if (error.code !== symbolicLinksPresent) throw error;
            if (!await confirmSkipLinks()) return;
            response = await request(operation, Object.assign({}, data, { skipSymbolicLinks: true }));
        }
        const added = response.transfers || [response];
        refreshFiles = true;
        const existing = new Set(transfers.map(t => t.transferId));
        transfers = added.filter(t => !existing.has(t.transferId)).reverse().concat(transfers);
        activeTransfer = transfers.some(pendingTransfer); drawTransfers();
    } catch (error) { document.getElementById('transfer-error').textContent = error.message; }
    finally { startingTransfer = false; controls(); }
    await refreshTransfers();
}

function startTransfer(pane) {
    const selected = pane.entries.filter(entry => pane.selected.has(entry));
    if (!selected.length) return;
    if (selected.length > maxBatchItems) { pane.error.textContent = 'Select up to ' + maxBatchItems + ' files and folders at a time.'; return; }
    const direction = pane === host ? 'toGuest' : 'fromGuest';
    begin({ direction, hostPath: host.path, guestPath: guest.path,
        items: selected.map(entry => ({ name: entry.name, mode: entry.type })) }, 'file_transfer_batch');
}

document.getElementById('close').onclick = () => hostBridge.send('close');
showHidden.onclick = () => {
    showHiddenFiles = !showHiddenFiles;
    showHidden.textContent = showHiddenFiles ? 'Hide hidden and dot files' : 'Show hidden and dot files';
    refreshPane(host); refreshPane(guest);
};
window.onHostMessage = async message => {
    if (message.type === 'ready' && !initialized) {
        initialized = true; maxBatchItems = message.maxBatchItems;
        await refreshTransfers(); refreshPane(host); if (!activeTransfer) refreshPane(guest);
        setInterval(refreshTransfers, 1000);
    } else if (message.type === 'result') {
        const item = pending.get(message.requestId); if (!item) return;
        pending.delete(message.requestId);
        if (message.error) item.reject(Object.assign(new Error(message.error), { code: message.errorCode })); else item.resolve(message.result);
    }
};
if (hostBridge.isWebView2) window.chrome.webview.addEventListener('message', event => window.onHostMessage(event.data));
controls(); hostBridge.send('uiReady');
