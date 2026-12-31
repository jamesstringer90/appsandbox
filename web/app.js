/* App Sandbox - WebView2 Frontend */
'use strict';

/* ---- State ---- */
let vms = [];
let selectedVm = null;
let selectedSnap = new Map();
let editVmState = null;
let vmEditRequestId = 0;
let pendingVmEdit = null;
let snapshotModal = null;
let pendingConfirm = null; /* {resolve} */
let minSizeReported = false;
let lastRowsHeight = 0;
let lastMaxRowsHeight = 0;
let lastHostInfo = null;
let diskSpaceInfo = null;
let cachedImages = {};
let diskSpaceRequestId = 0;
let diskSpaceTimer = null;
let diskSpacePending = false;
let diskDirectoryBeforeEdit = null;
let rowCache = {};
let vmContextTarget = null;

const netNames = ['None', 'NAT', 'External', 'Internal'];
const metalGpuId = 'appsandbox-metal';
let createGpuAutomatic = true;

/* ---- Message bridge ----
 *
 * Two host environments are supported:
 *   - WebView2 on Windows  (window.chrome.webview)
 *   - WKWebView on macOS   (window.webkit.messageHandlers.host)
 *
 * Native code on both platforms calls window.onHostMessage(obj) with a
 * parsed message object; the JS side only sees one uniform surface. On
 * Windows we keep using the native chrome.webview event path because it
 * is the existing, tested route — onHostMessage is simply wired into the
 * same listener.
 */

function sendCmd(action, data) {
    if (data && data.vmId && vmIndexById(data.vmId) < 0) return;
    if (data && data.vmId) {
        var target = vms[vmIndexById(data.vmId)];
        if (target.isTemplate) {
            data = Object.assign({}, data, { templateId: target.id });
            delete data.vmId;
        }
    }
    if (data && data.templateId &&
        !currentTemplates.some(function(t) { return t.id === data.templateId; }) &&
        !vms.some(function(v) { return v.isTemplate && v.id === data.templateId; })) return;
    hostBridge.send(action, data);
}

if (hostBridge.isMac) {
    var hide = document.querySelectorAll('.win-only, .windows-host-only');
    for (var i = 0; i < hide.length; i++) hide[i].style.display = 'none';
}

if (!hostBridge.isMac) {
    var macOsOption = document.querySelector('#os-type input[value="macos27"]');
    if (macOsOption) macOsOption.closest('label').remove();
}

function selectedOsType() {
    return document.querySelector('#os-type input:checked').value;
}

function isLinuxGuest(osType) {
    return osType === 'ubuntu2604lts' || osType === 'omarchy';
}

var installMedia = {
    omarchy: { name: 'Omarchy 4.6.x', extensions: /\.iso$/i },
    windows11: { name: 'Windows 11 Home from Microsoft', extensions: /\.(iso|esd)$/i },
    ubuntu2604lts: { name: 'Ubuntu 26.04 LTS from Canonical', extensions: /\.iso$/i },
    macos27: { name: 'macOS 27 from Apple' }
};

function installSource() {
    return document.querySelector('#install-source input:checked').value;
}

function updateDownloadChoice() {
    var osType = selectedOsType();
    var cached = cachedImages[osType];
    document.getElementById('download-choice').textContent = cached ? 'Use cached image' : 'Download automatically';
    let info = (cached ? '' : 'Downloads ') + installMedia[osType].name;
    if (cached && cachedImages.directory) {
        info += ' · Downloaded ' + new Date(cached * 1000).toLocaleDateString() + '\n' + cachedImages.directory;
    }
    document.getElementById('download-info').textContent = info;
}

function applyInstallSource() {
    var source = installSource();
    var fromTemplate = source === 'template';
    var available = document.getElementById('template-dropdown-list').childElementCount > 0;
    document.getElementById('download-info').hidden = source !== 'auto';
    document.querySelector('.image-row').hidden = source !== 'file';
    document.getElementById('template-dropdown').hidden = !fromTemplate || !available;
    document.getElementById('no-templates').hidden = !fromTemplate || available;
    document.getElementById('btn-create-template').hidden = fromTemplate || isLinuxGuest(selectedOsType());
    if (!fromTemplate) selectedTemplate = null;
    document.getElementById('template-dropdown-selected').textContent = selectedTemplate
        ? templateLabel(selectedTemplate) : 'Choose a template';
    closeTemplateDropdown();
    updateDiskMinimum();
    updateMacCreateGpu();
    updateCreateButtons();
}

function applyOsTypeUI() {
    var modal = document.getElementById('create-vm-overlay');
    var osType = selectedOsType();
    var isWindows = osType === 'windows11';
    var isLinux = isLinuxGuest(osType);
    document.getElementById('image-path').value = '';
    updateDownloadChoice();
    const sources = document.getElementById('install-source');
    for (const option of sources.querySelectorAll('input')) {
        option.disabled = (option.value === 'file' && !installMedia[osType].extensions) ||
            (option.value === 'template' && isLinux);
        option.parentElement.hidden = option.disabled;
        if (option.disabled && option.checked) sources.querySelector('input[value="auto"]').checked = true;
    }
    populateTemplates(currentTemplates);
    var winOnly = modal.querySelectorAll('.win-only');
    var needsWindows = modal.querySelectorAll('.needs-windows');
    /* .win-only = template/snapshot features that exist only on a Windows *host*;
       never shown on a Mac host, even for a Windows guest. */
    for (var i = 0; i < winOnly.length; i++)
        winOnly[i].style.display = (!hostBridge.isMac && isWindows) ? '' : 'none';
    /* .needs-windows = Windows-*guest* options (Test Mode); shown for a Windows
       guest on EITHER host (a Windows-on-Mac VM uses it too), hidden otherwise. */
    for (var w = 0; w < needsWindows.length; w++) needsWindows[w].style.display = isWindows ? '' : 'none';
    /* Swap the default VM name between OS conventions, but only when the
       field still holds the *other* OS's untouched default — never clobber a
       name the user typed. Linux hostnames must be lowercase. */
    var nameEl = document.getElementById('vm-name');
    if (isLinux && nameEl.value === 'MyAppSandbox') nameEl.value = 'myappsandbox';
    else if (!isLinux && nameEl.value === 'myappsandbox') nameEl.value = 'MyAppSandbox';
    revalidateVmName();
    revalidateUsername();
    revalidatePassword();
}

/* Unified dispatch. Native code on either platform calls
 * window.onHostMessage(obj) with an already-parsed object. WebView2 also
 * delivers messages through chrome.webview.addEventListener('message'),
 * which we route into the same handler so both paths end up in one place. */
window.onHostMessage = function(msg) {
    if (!msg || typeof msg !== 'object') return;
    switch (msg.type) {
        case 'fullState':     onFullState(msg); break;
        case 'vmListChanged': updateVmList(msg.vms); renderMachines(); updateHostInfo(msg.hostInfo); revalidateVmName(); break;
        case 'vmStateChanged': onVmStateChanged(msg); break;
        case 'snapListChanged': break;
        case 'log':           appendLog(msg.message); break;
        case 'gridOverlay':
            if (gridMode && hostBridge.isMac) {
                gridOverlay = msg.right > msg.left ? msg : null;
                scheduleLayout();
            }
            break;
        case 'gridWindowState': {
            scheduleLayout();
            const button = document.getElementById('grid-fullscreen');
            button.hidden = hostBridge.isMac && msg.fullscreen;
            button.title = msg.fullscreen ? 'Exit fullscreen' : 'Enter fullscreen';
            button.setAttribute('aria-label', button.title);
            button.querySelector('use').setAttribute('href', msg.fullscreen ? '#i-shrink' : '#i-expand');
            break;
        }
        case 'gridMonitors': showGridMonitors(msg.monitors); break;
        case 'gridOptions': {
            const entry = rowCache[msg.vmId];
            if (!entry || !gridMode) break;
            entry.gridOptions = msg;
            updateViewerControls(entry, entry.gridOptions);
            break;
        }
        case 'gridOpen':
            if (msg.vmId && !gridMode) break;
            if (msg.expandedVmId) expandedVm = msg.expandedVmId === 'all' ? null : msg.expandedVmId;
            else if (msg.vmId !== expandedVm) expandedVm = null;
            if (!gridMode) setGrid(true);
            else {
                lastLayout = '';
                renderMachines();
            }
            break;
        case 'gridConfigure':
            if (gridMode) configureGrid(msg.settings);
            break;
        case 'gridClose': setGrid(false); break;
        case 'gridClosed':    setGrid(false, false); break;
        case 'hostInfo':      updateHostInfo(msg); break;
        case 'browseResult':  onBrowseResult(msg.path); break;
        case 'browseUnattendResult': onBrowseUnattendResult(msg.path); break;
        case 'setups':        onSetups(msg); break;
        case 'setupFolderResult': document.getElementById('setup-new-path').value = msg.path || ''; break;
        case 'diskDirectoryBrowseResult': onDiskDirectoryBrowseResult(msg.path); break;
        case 'diskSpace':     onDiskSpace(msg); break;
        case 'vmEditResult':
            if (pendingVmEdit && pendingVmEdit.requestId === msg.requestId) {
                pendingVmEdit.resolve(msg.error || true);
                pendingVmEdit = null;
            } else if (msg.error) {
                if (pendingConfirm) appendLog(msg.error);
                else showModal('Error', msg.error, 'OK');
            }
            break;
        case 'confirmResult': if (pendingConfirm) pendingConfirm.resolve(msg.confirmed); break;
        case 'stopCheck': onStopCheck(msg); break;
        case 'vmContextAction': invokeVmContextAction(msg.vmId, msg.menuAction); break;
        case 'adapters':      populateAdapters(msg); break;
        case 'templates':
            if (JSON.stringify(msg.templates) !== JSON.stringify(currentTemplates)) populateTemplates(msg.templates);
            break;
        case 'alert':
            if (pendingConfirm) appendLog(msg.message);
            else showModal('Error', msg.message, 'OK');
            break;
        case 'prereqRequired': onPrereqRequired(); break;
        case 'prereqReboot':   onPrereqReboot(); break;
        case 'prereqProgress': onPrereqProgress(msg); break;
        case 'prereqResult':   onPrereqResult(msg); break;
    }
};

/* WebView2 delivers events as DOM CustomEvents; forward them into
 * window.onHostMessage so both transports converge on the same handler. */
if (hostBridge.isWebView2) {
    window.chrome.webview.addEventListener('message', function(event) {
        window.onHostMessage(event.data);
    });
}

/* ---- Initial state ---- */

/* ---- Setups (Windows host): named data folders ---- */

let currentSetups = [];

function requestSetups() {
    if (!hostBridge.isMac) sendCmd('getSetups');
}

function describeSetup(s) {
    if (!s.vmCount && !s.templateCount) return 'Empty \u2014 no VMs yet';
    var text = s.vmCount + (s.vmCount === 1 ? ' VM' : ' VMs');
    if (s.vmNames) text += ': ' + s.vmNames;
    if (s.templateCount) text += ' \u00b7 ' + s.templateCount + (s.templateCount === 1 ? ' template' : ' templates');
    return text;
}

function onSetups(msg) {
    currentSetups = msg.items || [];
    var active = currentSetups.find(function(s) { return s.active; });
    document.getElementById('setup-name').textContent = active ? active.name : '?';
    document.getElementById('setups-error').textContent = msg.error || '';

    var list = document.getElementById('setups-list');
    list.textContent = '';
    currentSetups.forEach(function(s) {
        var item = document.createElement('div');
        item.className = 'setup-item' + (s.active ? ' active' : '');
        var info = document.createElement('div');
        info.className = 'setup-info';
        var title = document.createElement('div');
        title.className = 'setup-title';
        title.textContent = s.name;
        if (s.active) {
            var badge = document.createElement('span');
            badge.className = 'setup-badge';
            badge.textContent = 'In use';
            title.appendChild(badge);
        }
        var path = document.createElement('div');
        path.className = 'setup-path';
        path.textContent = s.path;
        var contents = document.createElement('div');
        contents.className = 'setup-contents' + (s.exists ? '' : ' setup-missing');
        contents.textContent = s.exists ? describeSetup(s) : 'Folder not found (drive disconnected?)';
        info.appendChild(title); info.appendChild(path); info.appendChild(contents);
        item.appendChild(info);
        if (!s.active) {
            var sw = document.createElement('button');
            sw.className = 'primary';
            sw.textContent = 'Switch';
            sw.onclick = function() { confirmSwitchSetup(s); };
            var rm = document.createElement('button');
            rm.textContent = 'Remove';
            rm.title = 'Take it off this list (no files are deleted)';
            rm.onclick = function() { sendCmd('removeSetup', { name: s.name }); };
            item.appendChild(sw); item.appendChild(rm);
        }
        list.appendChild(item);
    });
}

function confirmSwitchSetup(s) {
    var running = vms.some(function(v) { return v.running || v.starting; });
    if (running) {
        document.getElementById('setups-error').textContent = 'Stop all VMs before switching setups.';
        return;
    }
    showModal('Switch Setup',
        'Switch to "' + s.name + '" (' + describeSetup(s) + ')? App Sandbox will restart.',
        'Switch', { confirmClass: 'primary' }).then(function(confirmed) {
        if (confirmed) sendCmd('switchSetup', { name: s.name });
    });
}

function addSetup(switchNow) {
    var name = document.getElementById('setup-new-name').value.trim();
    var path = document.getElementById('setup-new-path').value.trim();
    var err = document.getElementById('setups-error');
    if (!name) { err.textContent = 'Give the setup a name.'; return; }
    if (!path) { err.textContent = 'Choose a folder for the setup.'; return; }
    if (switchNow && vms.some(function(v) { return v.running || v.starting; })) {
        err.textContent = 'Stop all VMs before switching setups (or use Add).';
        return;
    }
    err.textContent = '';
    sendCmd('addSetup', { name: name, path: path, switchNow: !!switchNow });
    document.getElementById('setup-new-name').value = '';
    document.getElementById('setup-new-path').value = '';
}

function openSetupsModal() {
    document.getElementById('setups-error').textContent = '';
    document.getElementById('setups-overlay').classList.add('active');
    requestSetups();
}

function closeSetupsModal() {
    document.getElementById('setups-overlay').classList.remove('active');
}

function onFullState(msg) {
    requestSetups();
    updateVmList(msg.vms || []);
    renderMachines();
    revalidateVmName();
    if (msg.hostInfo) updateHostInfo(msg.hostInfo);
    if (msg.adapters) populateAdapters(msg);
    if (msg.templates) populateTemplates(msg.templates);
    if (!minSizeReported) {
        minSizeReported = true;
        setTimeout(reportMinSize, 50);
    }
}

/* Hyper-V/HCS requires VM memory aligned to 2 MB, so RAM (MB) must be even;
   round an odd value down by 1 (an odd value is rejected and the VM won't boot). */
function alignRamMb(mb) { return mb - (mb % 2); }

function applySmartDefaults(info) {
    var ram = Math.min(Math.floor(info.hostRamMb / 2), 12288);
    var cores = Math.min(Math.floor(info.hostCores / 2), 8);
    if (ram < 4096) ram = 4096;
    if (cores < 1) cores = 1;
    document.getElementById('ram-size').value = alignRamMb(ram);
    document.getElementById('cpu-cores').value = cores;
}

function onVmStateChanged(msg) {
    var index = vmIndexById(msg.id);
    if (index >= 0) {
        Object.assign(vms[index], msg);
    }
    renderMachines();
    if (msg.hostInfo) updateHostInfo(msg.hostInfo);
}

/* ---- Host info ---- */

function renderMcpGuide() {
    var client = document.getElementById('mcp-client').value;
    var url = document.getElementById('mcp-url').value;
    var path = document.getElementById('mcp-file').value;
    var steps = document.getElementById('mcp-steps');
    var shell = hostBridge.isMac ? 'Terminal' : 'PowerShell';
    var terminal = client === 'codex' || client === 'claude' || client === 'copilot';
    steps.replaceChildren();
    document.getElementById('mcp-copy-status').textContent = '';

    function step(text, snippet, label = 'command') {
        var item = document.createElement('li');
        item.textContent = text;
        if (snippet) {
            var line = document.createElement('div');
            line.className = 'mcp-field';
            var field = document.createElement('textarea');
            field.readOnly = true;
            field.tabIndex = 0;
            field.id = 'mcp-step-' + steps.children.length;
            field.value = snippet;
            field.rows = Math.min(8, snippet.split('\n').reduce((n, line) => n + Math.max(1, Math.ceil(line.length / 52)), 0));
            field.setAttribute('aria-label', label);
            field.onclick = () => field.select();
            var button = document.createElement('button');
            button.textContent = 'Copy ' + label;
            button.onclick = () => copyMcpField(field.id, button);
            line.append(field, button);
            item.appendChild(line);
        }
        steps.appendChild(item);
    }

    if (client === 'desktop') {
        step('In ChatGPT desktop, go to Settings → MCP servers → Add server. Choose Streamable HTTP, name the server appsandbox and paste the URL above.');
        step('Add an HTTP header named Authorization. Enter Bearer followed by a space and the token value from the connection file below. If your app lacks custom headers, use the Codex CLI guide instead.');
        step('Save and select Restart. Type /mcp in the composer to check the connection. ChatGPT web cannot connect directly to this local address.');
    } else if (client === 'codex') {
        step('In ' + shell + ', register the server once for your Codex user account.',
            'codex mcp add appsandbox --url ' + url + ' --bearer-token-env-var APPSANDBOX_TOKEN');
    } else if (client === 'claude') {
        step('In ' + shell + ', open your project folder and run this once. Keep the single quotes so Claude Code reads the token when it starts.',
            'claude mcp add --transport http appsandbox ' + url + " --header 'Authorization: Bearer ${APPSANDBOX_TOKEN}'");
    } else if (client === 'copilot') {
        step('Open ~/.copilot/mcp-config.json in VS Code, or create it in your home folder. If you set COPILOT_HOME, use that folder instead. Merge the appsandbox entry into any existing mcpServers section.',
            JSON.stringify({mcpServers: {appsandbox: {
                type: 'http', url, headers: {Authorization: 'Bearer ${APPSANDBOX_TOKEN}'}, tools: ['*']
            }}}, null, 2), 'config');
    } else {
        step('Add an MCP server called appsandbox. Choose Streamable HTTP and paste the server URL above.');
        step('Open the connection file below. Set the Authorization header to Bearer followed by a space and the token value without quotes.');
        step('Save the server and enable its tools in a new chat. Cloud connectors, including ChatGPT web and Claude remote connectors, cannot reach this local address directly.');
    }

    if (terminal) {
        var launch = client === 'codex' ? 'codex' : client === 'claude' ? 'claude' : 'code .';
        var command = hostBridge.isMac
            ? 'APPSANDBOX_TOKEN="$(/usr/bin/plutil -extract token raw -o - \'' + path.replaceAll("'", "'\\''") + '\')" ' + launch
            : "$env:APPSANDBOX_TOKEN = (Get-Content -Raw -LiteralPath '" + path.replaceAll("'", "''") + "' | ConvertFrom-Json).token\n" + launch;
        step((client === 'copilot' ? 'Quit VS Code completely. In ' + shell + ', open your project folder and run this' : 'Run this in ' + shell) +
            ' to load the current token and launch the client.', command);
        step(client === 'copilot' ? 'Open a local Copilot session. Run Chat: Open Customizations and enable appsandbox under MCP Servers.'
            : 'Type /mcp in the client and check that appsandbox is connected.');
    }
    document.getElementById('mcp-renew').textContent = 'App Sandbox generates a new token each time it starts. ' +
        (terminal ? 'Rerun the launch command to refresh it.' : 'Update the header after each restart.') +
        ' If the port changes, update the server URL too.';
    steps.closest('.modal-form-body').scrollTop = 0;
}

function openMcpDetails() {
    var overlay = document.getElementById('mcp-overlay');
    overlay.classList.add('active');
    renderMcpGuide();
    document.getElementById('mcp-client').focus();
}

function closeMcpDetails() {
    document.getElementById('mcp-overlay').classList.remove('active');
    document.getElementById('mcp-status').focus();
}

async function copyMcpField(id, button) {
    var field = document.getElementById(id);
    var result = document.getElementById('mcp-copy-status');
    result.textContent = '';
    try {
        await navigator.clipboard.writeText(field.value);
        if (button.closest('.active')) result.textContent = 'Copied to clipboard';
    } catch {
        if (!button.closest('.active')) return;
        field.focus();
        field.select();
        result.textContent = hostBridge.isMac ? 'Press ⌘C to copy' : 'Press Ctrl+C to copy';
    }
}

function updateHostInfo(info) {
    if (!info) return;
    if (typeof info.mcpOnline === 'boolean') {
        var mcp = document.getElementById('mcp-status');
        var url = info.mcpOnline ? info.mcpEndpoint || '' : '';
        var address = document.getElementById('mcp-url');
        if (mcp.hidden || address.value !== url) {
            mcp.querySelector('.mcp-label').textContent = url ? 'MCP online' : 'MCP offline';
            mcp.querySelector('.mcp-address').textContent = url ? new URL(url).host : '';
            mcp.classList.toggle('online', !!url);
            mcp.disabled = !url;
            mcp.title = url ? 'Connection details for ' + url : 'The local MCP server is unavailable';
            mcp.hidden = false;
            address.value = url;
            document.getElementById('mcp-file').value = info.mcpDiscoveryPath || '';
            if (document.getElementById('mcp-overlay').classList.contains('active')) {
                if (url) renderMcpGuide();
                else closeMcpDetails();
            }
        }
    }
    var previousDefault = lastHostInfo && lastHostInfo.defaultDiskDirectory;
    if (Array.isArray(info.gpus) &&
        JSON.stringify(info.gpus) !== JSON.stringify(lastHostInfo && lastHostInfo.gpus))
        populateGpus(info.gpus);
    lastHostInfo = info;
    updateMacCreateGpu();
    var diskDirectory = document.getElementById('disk-directory');
    if (diskDirectoryBeforeEdit === null && info.defaultDiskDirectory &&
        (!diskDirectory.value || diskDirectory.value === previousDefault))
        diskDirectory.value = info.defaultDiskDirectory;
    var el;
    el = document.getElementById('host-cpu');
    if (el) el.textContent = 'Host: ' + info.hostCores + ' cores | VMs using: ' + info.vmCores;
    el = document.getElementById('host-ram');
    if (el) el.textContent = 'Host: ' + info.hostRamMb + ' MB | VMs using: ' + info.vmRamMb + ' MB';
    document.getElementById('edit-host-cpu').textContent = document.getElementById('host-cpu').textContent;
    document.getElementById('edit-host-ram').textContent = document.getElementById('host-ram').textContent;
    if (previousDefault !== info.defaultDiskDirectory) refreshDiskSpaceInfo();
    else {
        updateDiskSpaceInfo();
        if (document.getElementById('create-vm-overlay').classList.contains('active') && !diskSpacePending)
            refreshDiskSpaceInfo(true);
    }
}

function gpuSelectionValue(selection) {
    return selection.gpuMode === 1 && selection.gpuId ? 'gpu:' + selection.gpuId : String(selection.gpuMode);
}

function selectedGpu(id) {
    var value = document.getElementById(id).value;
    return value.indexOf('gpu:') === 0 ?
        { gpuMode: 1, gpuId: value.slice(4) } : { gpuMode: Number(value), gpuId: '' };
}

function updateGpuTitle(select) {
    var option = select.options[select.selectedIndex];
    select.title = option ? (option.title || option.textContent) : '';
}

function setGpuSelection(id, selection) {
    var select = document.getElementById(id);
    select.value = gpuSelectionValue(selection);
    if (select.selectedIndex < 0) select.value = '1';
    updateGpuTitle(select);
}

function populateGpus(gpus) {
    ['gpu-mode', 'edit-gpu-mode'].forEach(function(id) {
        var select = document.getElementById(id);
        var selection = selectedGpu(id);
        while (select.options.length > 2) select.remove(2);
        gpus.forEach(function(gpu) {
            if (!gpu.id) return;
            var option = document.createElement('option');
            option.value = 'gpu:' + gpu.id;
            option.textContent = gpu.name;
            option.title = gpu.location ? gpu.name + '\n' + gpu.location : gpu.name;
            select.appendChild(option);
        });
        setGpuSelection(id, selection);
    });
}

['gpu-mode', 'edit-gpu-mode'].forEach(function(id) {
    document.getElementById(id).addEventListener('change', function() { updateGpuTitle(this); });
});

function setMetalMemoryVisibility(prefix, visible) {
    var choice = lastHostInfo && (lastHostInfo.gpus || []).find(function(gpu) { return gpu.id === metalGpuId; });
    document.getElementById(prefix + 'gpu-memory-row').style.display = visible ? '' : 'none';
    document.getElementById(prefix + 'gpu-memory-label').style.display = visible ? '' : 'none';
    var input = document.getElementById(prefix + 'gpu-memory-size');
    input.disabled = !visible;
    if (choice) {
        input.min = choice.minMemoryMb;
        input.max = choice.maxMemoryMb;
        input.placeholder = String(choice.defaultMemoryMb);
        if (visible && input.value === '') input.value = choice.defaultMemoryMb;
        var defaultGb = choice.defaultMemoryMb / 1024;
        var minimumGb = choice.minMemoryMb / 1024;
        document.getElementById(prefix + 'gpu-memory-hint').textContent = defaultGb === minimumGb
            ? 'Default and minimum: ' + defaultGb + ' GB'
            : 'Default: ' + defaultGb + ' GB | Minimum: ' + minimumGb + ' GB';
    } else {
        input.removeAttribute('max');
        input.removeAttribute('placeholder');
        document.getElementById(prefix + 'gpu-memory-hint').textContent = '';
    }
}

function updateMacCreateGpu() {
    if (!hostBridge.isMac) return;
    var osType = selectedOsType();
    var isWindows = osType === 'windows11';
    var isLinux = isLinuxGuest(osType);
    var select = document.getElementById('gpu-mode');
    document.getElementById('template-gpu-hint').hidden = !isWindows || installSource() === 'template';
    select.options[0].hidden = isWindows;
    select.options[0].disabled = isWindows;
    select.options[1].textContent = isWindows ? 'Software (WARP)' : isLinux ? 'Software' : 'Default GPU';
    var metal = select.querySelector('option[value="gpu:' + metalGpuId + '"]');
    if (metal) metal.disabled = metal.hidden = !(isWindows || isLinux);
    if (createGpuAutomatic) {
        const gpu = lastHostInfo?.gpus?.find(choice => choice.defaultFor?.includes(osType));
        select.value = gpu ? 'gpu:' + gpu.id : '1';
    } else if ((isWindows && select.value === '0') || (metal && metal.disabled && select.value === metal.value)) {
        select.value = '1';
    }
    updateGpuTitle(select);
    setMetalMemoryVisibility('', selectedGpu('gpu-mode').gpuId === metalGpuId);
}

function metalMemoryValue(prefix) {
    var input = document.getElementById(prefix + 'gpu-memory-size');
    return input.valueAsNumber;
}

function metalMemoryError(prefix) {
    var input = document.getElementById(prefix + 'gpu-memory-size');
    if (input.validity.rangeUnderflow)
        return 'Dedicated GPU memory must be at least ' + (Number(input.min) / 1024) + ' GB.';
    return input.value && input.validity.valid ? null : 'Choose a whole number of MiB within the supported limit.';
}

document.getElementById('gpu-mode').addEventListener('change', function() {
    createGpuAutomatic = false;
    updateMacCreateGpu();
});

function selectedDiskDirectory() {
    return document.getElementById('disk-directory').value.trim() ||
        (lastHostInfo && lastHostInfo.defaultDiskDirectory) || '';
}

function updateDiskSpaceInfo() {
    if (!lastHostInfo) return;
    var path = selectedDiskDirectory();
    var free = 'Checking...';
    if (!path || validateDiskDirectory(path)) free = 'Unavailable';
    else if (diskSpaceInfo && diskSpaceInfo.path === path)
        free = diskSpaceInfo.freeGb >= 0 ? diskSpaceInfo.freeGb + ' GB' : 'Unavailable';
    document.getElementById('host-hdd').textContent =
        'Free: ' + free + ' | VMs allocated: ' + lastHostInfo.vmHddGb + ' GB';
    document.getElementById('disk-location-space').textContent = 'Free: ' + free;
    document.getElementById('btn-disk-location').title = 'HDD Location: ' + path;
}

function refreshDiskSpaceInfo(keepPrevious) {
    clearTimeout(diskSpaceTimer);
    diskSpaceTimer = null;
    var path = selectedDiskDirectory();
    var requestId = ++diskSpaceRequestId;
    if (!keepPrevious) diskSpaceInfo = null;
    diskSpacePending = !!path && !validateDiskDirectory(path);
    updateDiskSpaceInfo();
    updateCreateButtons();
    if (!diskSpacePending) return;
    diskSpaceTimer = setTimeout(function() {
        diskSpaceTimer = null;
        sendCmd('getDiskSpace', { path: path, requestId: requestId });
    }, 200);
}

function onDiskSpace(msg) {
    if (msg.requestId !== diskSpaceRequestId || msg.path !== selectedDiskDirectory()) return;
    diskSpacePending = false;
    cachedImages = msg.cachedImages || {};
    updateDownloadChoice();
    diskSpaceInfo = {
        path: msg.path,
        freeGb: typeof msg.freeGb === 'number' && Number.isFinite(msg.freeGb) ? msg.freeGb : -1
    };
    updateDiskSpaceInfo();
    updateCreateButtons();
}

/* ---- Adapters ---- */

function populateAdapters(msg) {
    var sel = document.getElementById('net-adapter');
    var selected = sel.value;
    var hadOptions = sel.options.length > 0;
    var options = [new Option('(Auto)', '')];
    (msg.adapters || []).forEach(function(name) {
        options.push(new Option(name, name));
    });
    var defaultIndex = options[msg.defaultAdapter] ? msg.defaultAdapter : 0;
    (msg.externalSwitches || []).forEach(function(sw) {
        options.push(new Option(sw.name, sw.netAdapter));
    });
    sel.replaceChildren(...options);
    sel.selectedIndex = defaultIndex;
    if (hadOptions && options.some(function(opt) { return opt.value === selected; })) sel.value = selected;
    if (editVmState) setEditAdapter(editVmState.netAdapter);
}

function setEditAdapter(target) {
    var sel = document.getElementById('edit-net-adapter');
    var options = Array.from(document.getElementById('net-adapter').options, function(opt) {
        return opt.cloneNode(true);
    });
    sel.replaceChildren(...options);
    sel.value = target || '';
    if (sel.selectedIndex < 0) sel.value = '';
}

/* ---- Templates ---- */

var currentTemplates = [];
var selectedTemplate = null;

function templateLabel(template) {
    return template.name + ' [' + (template.osName || template.osType) + ']';
}

function populateTemplates(templates) {
    currentTemplates = templates || [];
    var osType = selectedOsType();
    var list = document.getElementById('template-dropdown-list');
    list.innerHTML = '';
    var selected = null;
    currentTemplates.forEach(function(t) {
        if (t.osType !== osType) return;
        if (selectedTemplate && (selectedTemplate.id ? t.id === selectedTemplate.id : t.name === selectedTemplate.name))
            selected = t;
        var item = document.createElement('div');
        item.className = 'template-dropdown-item';

        var nameSpan = document.createElement('button');
        nameSpan.className = 'tpl-name';
        nameSpan.textContent = templateLabel(t);
        item.appendChild(nameSpan);

        var delBtn = document.createElement('button');
        delBtn.className = 'tpl-delete';
        delBtn.appendChild(vmIcon('delete'));
        delBtn.title = 'Delete template';
        delBtn.setAttribute('aria-label', 'Delete template ' + t.name);
        delBtn.addEventListener('click', function(e) {
            e.stopPropagation();
            closeTemplateDropdown();
            onDeleteTemplate(t.name, t.id);
        });
        item.appendChild(delBtn);

        item.addEventListener('click', function() {
            selectedTemplate = t;
            applyInstallSource();
        });
        list.appendChild(item);
    });

    selectedTemplate = selected;
    applyInstallSource();
    revalidateVmName();
}

function updateDiskMinimum() {
    var minimum = isLinuxGuest(selectedOsType()) ? 40 : 64;
    var template = selectedTemplate;
    if (template && template.hddGb) minimum = Math.max(minimum, template.hddGb);
    var disk = document.getElementById('hdd-size');
    if (Number(disk.value) === Number(disk.min)) disk.value = minimum;
    disk.min = minimum;
    if (template) disk.value = Math.max(Number(disk.value), minimum);
}

function closeTemplateDropdown() {
    document.getElementById('template-dropdown').classList.remove('open');
    document.getElementById('template-dropdown-selected').setAttribute('aria-expanded', 'false');
}

document.getElementById('template-dropdown-selected').addEventListener('click', function() {
    this.setAttribute('aria-expanded', String(document.getElementById('template-dropdown').classList.toggle('open')));
});

/* Close dropdown when clicking outside */
document.addEventListener('click', function(e) {
    if (!e.target.closest('#template-dropdown')) {
        closeTemplateDropdown();
    }
});

function onDeleteTemplate(name, id) {
    showModal(
        'Confirm Delete',
        'Are you sure you want to delete template "' + name + '"?\n\nThis will permanently delete the template disk image.',
        'Delete'
    ).then(function(confirmed) {
        if (confirmed) {
            sendCmd('deleteTemplate', { name: name, templateId: id });
        }
    });
}

/* ---- Browse result ---- */

function onBrowseResult(path) {
    if (path && installSource() === 'file') {
        document.getElementById('image-path').value = path;
        updateCreateButtons();
    }
}

function onBrowseUnattendResult(path) {
    if (path) {
        document.getElementById('unattend-path').value = path;
        updateCreateButtons();
    }
}

function clearUnattendPath() {
    document.getElementById('unattend-path').value = '';
    updateCreateButtons();
}

/* Custom answer file applies only to a Windows guest on a Windows host. */
function selectedUnattendPath() {
    if (hostBridge.isMac || document.getElementById('os-type').value !== 'windows11') return '';
    return document.getElementById('unattend-path').value.trim();
}

function onDiskDirectoryBrowseResult(path) {
    if (!path || diskDirectoryBeforeEdit === null) return;
    document.getElementById('disk-directory').value = path;
    revalidateDiskDirectory();
}

function validateDiskDirectory(path) {
    if (!path) return null;  /* Empty uses the host's default. */
    if (/[\x00-\x1f\x7f]/.test(path)) return 'Disk folder cannot contain control characters.';
    if (hostBridge.isMac) {
        if (path[0] !== '/') return 'Disk folder must be an absolute path.';
    } else {
        if (!/^(?:[a-zA-Z]:[\\/]|\\\\[^\\/]+[\\/][^\\/]+)/.test(path))
            return 'Disk folder must be an absolute path.';
        if (/["<>|?*]/.test(path) || /:/.test(path.slice(2)))
            return 'Disk folder contains invalid characters.';
    }
    return null;
}

function revalidateDiskDirectory() {
    var path = document.getElementById('disk-directory').value.trim();
    var error = validateDiskDirectory(path);
    document.getElementById('disk-directory-warn').textContent = error || '';
    document.getElementById('btn-save-disk-location').disabled = !!error;
    refreshDiskSpaceInfo();
}
document.getElementById('disk-directory').addEventListener('input', revalidateDiskDirectory);

function openDiskLocationModal() {
    var createOverlay = document.getElementById('create-vm-overlay');
    if (!createOverlay.classList.contains('active') || diskDirectoryBeforeEdit !== null) return;
    diskDirectoryBeforeEdit = document.getElementById('disk-directory').value;
    document.getElementById('disk-location-overlay').classList.add('active');
    createOverlay.inert = true;
    revalidateDiskDirectory();
    document.getElementById('disk-directory').focus();
    document.getElementById('disk-directory').select();
}

function closeDiskLocationModal(save) {
    if (diskDirectoryBeforeEdit === null) return;
    var input = document.getElementById('disk-directory');
    if (save && validateDiskDirectory(input.value.trim())) {
        revalidateDiskDirectory();
        input.focus();
        return;
    }
    var previousPath = selectedDiskDirectory();
    input.value = save ? input.value.trim() : diskDirectoryBeforeEdit;
    diskDirectoryBeforeEdit = null;
    document.getElementById('disk-location-overlay').classList.remove('active');
    document.getElementById('create-vm-overlay').inert = false;
    if (selectedDiskDirectory() !== previousPath) revalidateDiskDirectory();
    document.getElementById('btn-disk-location').focus();
}

let diskLocationBackdropPress = false;
document.getElementById('disk-location-overlay').addEventListener('mousedown', function(e) {
    diskLocationBackdropPress = (e.target === this);
});
document.getElementById('disk-location-overlay').addEventListener('click', function(e) {
    if (e.target === this && diskLocationBackdropPress) closeDiskLocationModal(false);
    diskLocationBackdropPress = false;
});

/* ---- Create buttons state ---- */

function createGpu(isTemplate) {
    if (isTemplate && hostBridge.isMac && selectedOsType() === 'windows11') return {gpuMode: 1, gpuId: ''};
    return selectedGpu('gpu-mode');
}

function imagePathError() {
    if (installSource() !== 'file') return null;
    var media = installMedia[selectedOsType()];
    var path = document.getElementById('image-path').value.trim();
    return media.extensions?.test(path) ? null : 'Choose an ISO file.';
}

function createValidationError(isTemplate) {
    var osType = selectedOsType();
    if (hostBridge.isMac && createGpu(isTemplate).gpuId === metalGpuId) {
        var memoryError = metalMemoryError('');
        if (memoryError) return memoryError;
    }
    if (isTemplate && osType !== 'windows11' && osType !== 'macos27')
        return 'Templates require a Windows or macOS guest.';
    if (installSource() === 'template' && (isTemplate || !selectedTemplate))
        return 'Choose a template.';
    var unattend = selectedUnattendPath();
    if (unattend && isTemplate)
        return 'A custom answer file cannot be used to build a template.';
    if (unattend && document.getElementById('image-path').value.trim() === '')
        return 'A custom answer file needs a Windows ISO.';
    /* With a custom answer file the account comes from that file, so the
       username/password fields are optional (used only for SSH login). */
    var error = imagePathError() || validateVmName(document.getElementById('vm-name').value.trim()) ||
        validateDiskDirectory(document.getElementById('disk-directory').value.trim()) ||
        (unattend ? null : validateUsername(document.getElementById('admin-user').value.trim(), isTemplate)) ||
        (unattend ? null : validatePassword(document.getElementById('admin-pass').value));
    if (error) return error;
    if (document.getElementById('admin-pass').value !== document.getElementById('admin-confirm').value)
        return 'Passwords do not match.';

    var numericFields = [
        ['hdd-size', 'Disk size must be a whole number of at least ' + document.getElementById('hdd-size').min + ' GB.'],
        ['ram-size', 'RAM must be an even number of at least 4096 MB.'],
        ['cpu-cores', 'CPU cores must be a whole number of at least 1.']
    ];
    for (var i = 0; i < numericFields.length; i++) {
        var input = document.getElementById(numericFields[i][0]);
        if (input.value === '' || !input.validity.valid) return numericFields[i][1];
    }

    var path = selectedDiskDirectory();
    var diskKnown = diskSpaceInfo && diskSpaceInfo.path === path;
    if (diskKnown && diskSpaceInfo.freeGb < 0) return 'Disk folder is unavailable.';
    if (diskSpacePending && !diskKnown) return 'Checking disk folder...';

    return null;
}

function updateCreateButtons() {
    document.getElementById('image-warn').textContent = document.getElementById('image-path').value.trim()
        ? imagePathError() || '' : '';
    document.getElementById('btn-create').disabled = !!createValidationError(false);
    document.getElementById('btn-create-template').disabled = !!createValidationError(true);
}

/* Wire up change events */
document.getElementById('create-vm-overlay').addEventListener('input', updateCreateButtons);
document.getElementById('create-vm-overlay').addEventListener('change', updateCreateButtons);

/* RAM must be 2 MB-aligned: snap an odd entry down by 1 when the field is committed. */
document.getElementById('ram-size').addEventListener('change', function() {
    var mb = this.valueAsNumber;
    if (!isNaN(mb)) this.value = alignRamMb(mb);
});

function revalidateVmName() {
    var name = document.getElementById('vm-name').value.trim();
    document.getElementById('vm-name-warn').textContent = validateVmName(name) || '';
    updateCreateButtons();
}
document.getElementById('vm-name').addEventListener('input', function() {
    revalidateVmName();
    revalidateUsername();
});

function revalidateUsername() {
    var u = document.getElementById('admin-user').value.trim();
    document.getElementById('admin-user-warn').textContent = validateUsername(u) || '';
}
function revalidatePassword() {
    var p = document.getElementById('admin-pass').value;
    document.getElementById('admin-pass-warn').textContent = validatePassword(p) || '';
}
document.getElementById('admin-user').addEventListener('input', revalidateUsername);

function checkPasswordMatch() {
    var pass = document.getElementById('admin-pass').value;
    var confirm = document.getElementById('admin-confirm');
    if (confirm.value === '' && pass === '') {
        confirm.classList.remove('pass-mismatch', 'pass-match');
        return;
    }
    if (confirm.value === pass) {
        confirm.classList.remove('pass-mismatch');
        confirm.classList.add('pass-match');
    } else {
        confirm.classList.remove('pass-match');
        confirm.classList.add('pass-mismatch');
    }
}
document.getElementById('admin-pass').addEventListener('input', function() {
    checkPasswordMatch();
    revalidatePassword();
});
document.getElementById('admin-confirm').addEventListener('input', checkPasswordMatch);
checkPasswordMatch();

function showPassword() {
    document.getElementById('admin-pass').type = 'text';
    document.getElementById('admin-confirm').type = 'text';
}
function hidePassword() {
    document.getElementById('admin-pass').type = 'password';
    document.getElementById('admin-confirm').type = 'password';
}

function updateNetworkSelector(prefix) {
    var mode = Number(document.getElementById(prefix + 'net-mode').value);
    var show = (!hostBridge.isMac && mode === 2) ? '' : 'none';
    document.getElementById(prefix + 'net-adapter').style.display = show;
    var label = document.getElementById(prefix + 'net-adapter-label');
    if (label) label.style.display = show;
    return show === '';
}

function onNetModeChange(prefix = '') {
    if (updateNetworkSelector(prefix)) sendCmd('getAdapters');
}
onNetModeChange();

/* ---- Create VM ---- */

function gatherConfig(isTemplate) {
    var osType = selectedOsType();
    var gpu = createGpu(isTemplate);
    var imagePath = installSource() === 'file' ? document.getElementById('image-path').value.trim() : undefined;
    return {
        name:        document.getElementById('vm-name').value.trim(),
        osType:      osType,
        imagePath:   imagePath,
        diskDirectory: document.getElementById('disk-directory').value.trim() ===
            (lastHostInfo && lastHostInfo.defaultDiskDirectory) ? '' :
            document.getElementById('disk-directory').value.trim(),
        templateName: selectedTemplate && !selectedTemplate.id ? selectedTemplate.name : undefined,
        templateId: selectedTemplate?.id || undefined,
        hddGb:       document.getElementById('hdd-size').valueAsNumber,
        ramMb:       alignRamMb(document.getElementById('ram-size').valueAsNumber),
        cpuCores:    document.getElementById('cpu-cores').valueAsNumber,
        gpuMode:     gpu.gpuMode,
        gpuId:       gpu.gpuId,
        gpuMemoryMb: hostBridge.isMac && gpu.gpuId === metalGpuId ? metalMemoryValue('') : undefined,
        networkMode: hostBridge.isMac ? 1 : parseInt(document.getElementById('net-mode').value),
        netAdapter:  hostBridge.isMac ? '' : document.getElementById('net-adapter').value,
        adminUser:   document.getElementById('admin-user').value.trim(),
        adminPass:   document.getElementById('admin-pass').value,
        adminConfirm: document.getElementById('admin-confirm').value,
        testMode:    document.getElementById('test-mode').checked,
        sshEnabled:  document.getElementById('ssh-enabled').checked,
        sshDeployKey: document.getElementById('ssh-deploy-key').checked,
        unattendPath: selectedUnattendPath() || undefined
    };
}

/* "Deploy SSH key" depends on "SSH Server": grey it out (and clear it) unless
   SSH is enabled. The core also gates deploy on ssh_enabled as a backstop. */
function onSshToggle() {
    var ssh = document.getElementById('ssh-enabled').checked;
    var dep = document.getElementById('ssh-deploy-key');
    dep.disabled = !ssh;
    if (!ssh) dep.checked = false;
}

function validateVmName(name) {
    if (!name) return 'VM name is required.';
    var osType = selectedOsType();
    if (osType === 'macos27') {
        if (name.length > 63) return 'VM name cannot exceed 63 characters (macOS LocalHostName limit).';
    } else if (isLinuxGuest(osType)) {
        if (name.length > 63) return 'VM name cannot exceed 63 characters (Linux hostname limit).';
        if (/[A-Z]/.test(name)) return 'Linux hostname must be lowercase.';
    } else { /* Windows */
        if (name.length > 15) return 'VM name cannot exceed 15 characters (NetBIOS limit).';
    }
    if (/[^a-zA-Z0-9-]/.test(name)) return 'VM name can only contain letters, digits, and hyphens.';
    if (/^\d+$/.test(name)) return 'VM name cannot be only digits.';
    if (name.startsWith('-') || name.endsWith('-')) return 'VM name cannot start or end with a hyphen.';
    var lower = name.toLowerCase();
    for (var i = 0; i < vms.length; i++) {
        if (vms[i].name.toLowerCase() === lower) return 'A VM with this name already exists.';
    }
    for (var j = 0; j < currentTemplates.length; j++) {
        if (currentTemplates[j].name.toLowerCase() === lower) return 'A template with this name already exists.';
    }
    return null;
}

/* Username validation. Per-guest-OS rules keyed off osType. Each branch
   is explicit so it's clear which OS's account rules apply. */
function validateUsername(name, isTemplate) {
    if (name === undefined) return 'Username is required.';
    if (typeof name !== 'string') return 'Username must be a string.';
    name = name.trim();
    if (!name) return 'Username is required.';
    if (name.indexOf('\u0000') >= 0) return 'Username cannot contain NUL characters.';
    var bytes;
    try {
        bytes = unescape(encodeURIComponent(name)).length;
    } catch (e) {
        return 'Username contains invalid Unicode.';
    }
    var osType = selectedOsType();
    if (isLinuxGuest(osType)) {
        /* Ubuntu 26.04's installer grammar and reserved-usernames list.
           https://github.com/canonical/subiquity/tree/26.04 */
        if (name.length > 32) return 'Username cannot exceed 32 characters (Linux limit).';
        if (!/^[a-z_][a-z0-9_-]*$/.test(name))
            return 'Linux username: lowercase letters, digits, _ and - only; start with a letter or _.';
        var linuxReserved = (
            'root daemon bin sys sync games man lp mail news uucp proxy www-data backup list irc gnats nobody ' +
            'adm tty disk kmem dialout fax voice cdrom floppy tape sudo audio dip operator src shadow utmp video ' +
            'sasl plugdev staff users nogroup netplan ftn mysql tac-plus alias qmail qmaild qmails qmailr qmailq ' +
            'qmaill qmailp asterisk vpopmail vchkpw slurm hacluster haclient grsec-tpe grsec-sock-all grsec-sock-clt ' +
            'grsec-sock-srv grsec-proc ceph opensrf libvirt-qemu admin Debian-exim bind crontab cupsys dcc dhcp ' +
            'dictd dnsmasq dovecot fetchmail firebird ftp fuse gdm haldaemon hplilp identd input jwhois klog kvm ' +
            'lpadmin maas messagebus mythtv netdev powerdev radvd render saned sbuild scanner sgx slocate ssh ' +
            'sshd ssl-cert sslwrap statd syslog telnetd tftpd'
        ).split(' ');
        if (linuxReserved.indexOf(name) >= 0) return 'Username is a reserved name.';
        return null;
    }
    if (osType === 'macos27') {
        if (bytes > 63) return 'Username is too long (max 63 UTF-8 bytes in AppSandbox).';
        if (/\s/.test(name)) return 'Username cannot contain spaces (macOS short account name).';
        if (/[\x00-\x1f\x7f\ufffe\uffff/\\:]/.test(name)) return 'Username contains invalid characters.';
        if (name === '.' || name === '..') return 'Username cannot be . or .. (macOS short account name).';
        if (['root', 'daemon', 'nobody', 'guest', 'shared'].indexOf(name.toLowerCase()) >= 0)
            return 'Username is a reserved name.';
        return null;
    }
    if (name.length > 20) return 'Username cannot exceed 20 characters.';
    if (/[\x00-\x1f\ufffe\uffff"\\/\[\]:;|=,+*?<>%@]/.test(name)) return 'Username contains invalid characters.';
    if (/^[.\s]+$/.test(name)) return 'Username cannot be only dots or spaces.';
    if (name.endsWith('.')) return 'Username cannot end with a period.';
    var reserved = ['NONE','CON','PRN','AUX','NUL',
        'COM1','COM2','COM3','COM4','COM5','COM6','COM7','COM8','COM9',
        'LPT1','LPT2','LPT3','LPT4','LPT5','LPT6','LPT7','LPT8','LPT9'];
    if (reserved.indexOf(name.toUpperCase()) >= 0) return 'Username is a reserved name.';
    if (!isTemplate &&
        name.toLowerCase() === document.getElementById('vm-name').value.trim().toLowerCase())
        return 'Username cannot match the VM name (Windows computer name).';
    return null;
}

function validatePassword(pass) {
    if (!pass) return 'Password is required.';
    if (pass.indexOf('\u0000') >= 0) return 'Password cannot contain NUL characters.';
    var bytes;
    try {
        bytes = unescape(encodeURIComponent(pass)).length;
    } catch (e) {
        return 'Password contains invalid Unicode.';
    }
    var osType = selectedOsType();
    if (isLinuxGuest(osType)) {
        if (Array.from(pass).length < 6)
            return 'Password must be at least 6 characters (Linux minimum).';
        if (bytes > 255) return 'Password is too long (max 255 bytes).';
    } else if (osType === 'macos27') {
        if (Array.from(pass).length < 4)
            return 'Password must be at least 4 characters (macOS minimum).';
        if (bytes > 127) return 'Password is too long (max 127 UTF-8 bytes in AppSandbox).';
    } else if (pass.length > 127) {
        return 'Password is too long (max 127 characters for Windows).';
    }
    return null;
}

function onCreateVm() {
    var error = createValidationError(false);
    if (error) { sendCmd('log', { message: error }); updateCreateButtons(); return; }
    var cfg = gatherConfig();
    if (gridMode) expandedVm = null;
    sendCmd('createVm', cfg);
    closeCreateModal();
}

function onCreateTemplate() {
    var error = createValidationError(true);
    if (error) { sendCmd('log', { message: error }); updateCreateButtons(); return; }
    var cfg = gatherConfig(true);
    cfg.isTemplate = true;
    if (gridMode) expandedVm = null;
    sendCmd('createVm', cfg);
    closeCreateModal();
}

/* ---- Create Sandbox modal ---- */

function openCreateModal() {
    closeDiskLocationModal(false);
    /* Reset to defaults every time the modal opens */
    document.getElementById('vm-name').value = 'MyAppSandbox';
    document.querySelector('#install-source input[value="auto"]').checked = true;
    document.getElementById('unattend-path').value = '';
    document.getElementById('disk-directory').value = (lastHostInfo && lastHostInfo.defaultDiskDirectory) || '';
    revalidateDiskDirectory();
    document.getElementById('hdd-size').value = 64;
    createGpuAutomatic = true;
    setGpuSelection('gpu-mode', { gpuMode: 1 });
    document.getElementById('gpu-memory-size').value = '';
    document.getElementById('net-mode').value = '1';
    document.getElementById('admin-user').value = 'user';
    document.getElementById('admin-pass').value = 'test123';
    document.getElementById('admin-confirm').value = 'test123';
    document.getElementById('test-mode').checked = false;
    document.getElementById('ssh-enabled').checked = false;
    document.getElementById('ssh-deploy-key').checked = false;
    onSshToggle();   /* re-grey "Deploy SSH key" to match the cleared SSH checkbox */
    /* Reset OS type to Windows on each open. Valid on both hosts (a Mac host
       supports Windows via QEMU); the user can switch to macOS on a Mac. */
    document.querySelector('#os-type input[value="windows11"]').checked = true;

    /* Smart defaults (RAM/cores) from latest host info */
    if (lastHostInfo) applySmartDefaults(lastHostInfo);

    /* Clear validation state */
    document.getElementById('vm-name-warn').textContent = '';
    document.getElementById('admin-user-warn').textContent = '';
    document.getElementById('admin-pass-warn').textContent = '';
    checkPasswordMatch();
    onNetModeChange();
    applyOsTypeUI();   /* fires updateCreateButtons + revalidateVmName */

    var overlay = document.getElementById('create-vm-overlay');
    overlay.classList.add('active');
    overlay.querySelector('.modal-form-body').scrollTop = 0;
    setTimeout(function() {
        if (diskDirectoryBeforeEdit === null) document.getElementById('vm-name').focus({preventScroll: true});
    }, 0);
}

function closeCreateModal() {
    closeDiskLocationModal(false);
    hidePassword();
    document.getElementById('create-vm-overlay').classList.remove('active');
    document.getElementById('btn-new-sandbox').focus();
    clearTimeout(diskSpaceTimer);
    diskSpaceTimer = null;
    diskSpacePending = false;
    ++diskSpaceRequestId;
}

/* Close on backdrop click — but only when the press also STARTED on the backdrop.
   A click targets the common ancestor of the mousedown and mouseup, so pressing
   inside the modal (e.g. selecting text in a field) and releasing on the backdrop
   would otherwise close it. */
let createBackdropPress = false;
document.getElementById('create-vm-overlay').addEventListener('mousedown', function(e) {
    createBackdropPress = (e.target === this);
});
document.getElementById('create-vm-overlay').addEventListener('click', function(e) {
    if (e.target === this && createBackdropPress) closeCreateModal();
    createBackdropPress = false;
});

function trapModalFocus(event, overlay) {
    if (event.key !== 'Tab') return;
    var controls = Array.from(overlay.querySelectorAll('button, input, select, [tabindex]')).filter(function(el) {
        return !el.disabled && (el.type !== 'radio' || el.checked) && el.tabIndex >= 0 && el.getClientRects().length;
    });
    if (!controls.length) return;
    var first = controls[0], last = controls[controls.length - 1];
    if (!overlay.contains(document.activeElement) ||
        (event.shiftKey && document.activeElement === first) ||
        (!event.shiftKey && document.activeElement === last)) {
        event.preventDefault();
        (event.shiftKey ? last : first).focus();
    }
}

document.addEventListener('keydown', function(e) {
    var confirmOverlay = document.getElementById('modal-overlay');
    if (confirmOverlay.classList.contains('active')) {
        if (e.key === 'Escape') { e.preventDefault(); modalResolve(false); }
        else if (e.key === 'Tab' && pendingConfirm && pendingConfirm.working) e.preventDefault();
        else trapModalFocus(e, confirmOverlay);
        return;
    }
    var diskOverlay = document.getElementById('disk-location-overlay');
    if (diskOverlay.classList.contains('active')) {
        if (e.key === 'Escape') { e.preventDefault(); closeDiskLocationModal(false); }
        else if (e.key === 'Enter' && e.target.id === 'disk-directory') {
            e.preventDefault();
            closeDiskLocationModal(true);
        } else trapModalFocus(e, diskOverlay);
        return;
    }
    var editOverlay = document.getElementById('edit-vm-overlay');
    if (editOverlay.classList.contains('active')) {
        if (e.key === 'Escape') { e.preventDefault(); closeEditVmModal(); }
        else if (e.key === 'Enter' && e.target.tagName === 'INPUT') {
            e.preventDefault();
            saveEditVm();
        } else trapModalFocus(e, editOverlay);
        return;
    }
    var snapshotOverlay = document.getElementById('snapshot-overlay');
    if (snapshotOverlay.classList.contains('active')) {
        if (e.key === 'Escape') { e.preventDefault(); closeSnapshotModal(); }
        else trapModalFocus(e, snapshotOverlay);
        return;
    }
    var mcpOverlay = document.getElementById('mcp-overlay');
    if (mcpOverlay.classList.contains('active')) {
        if (e.key === 'Escape') closeMcpDetails();
        else trapModalFocus(e, mcpOverlay);
        return;
    }
    if (logOverlay.classList.contains('active')) {
        if (e.key === 'Escape') closeLog();
        else trapModalFocus(e, logOverlay);
        return;
    }
    var createOverlay = document.getElementById('create-vm-overlay');
    if (createOverlay.classList.contains('active')) {
        if (e.key === 'Escape') {
            if (document.getElementById('template-dropdown').classList.contains('open')) closeTemplateDropdown();
            else closeCreateModal();
        } else trapModalFocus(e, createOverlay);
    } else if (gridPicker.classList.contains('dropdown')) {
        if (e.key === 'Escape') closeGridPicker();
        else if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
            e.preventDefault();
            const choices = Array.from(gridChoices.querySelectorAll('input'));
            const index = choices.indexOf(document.activeElement);
            const next = e.key === 'ArrowDown' ? index + 1 : (index <= 0 ? choices.length - 1 : index - 1);
            choices[next % choices.length]?.focus();
        } else if (e.key === 'Enter' && gridChoices.contains(e.target)) {
            e.preventDefault();
            if (!gridSubmit.disabled) gridSubmit.click();
            else e.target.click();
        } else trapModalFocus(e, gridPicker);
    } else if (gridMode && e.key === 'Escape') {
        if (swapSource || gridDrag) { clearSwap(); e.preventDefault(); }
        else if (expandedVm) { expandedVm = null; renderMachines(); }
        else setGrid(false);
    }
});

function downloadDetails(vm) {
    if (!vm.downloadKbps) return 'Estimating download speed and time remaining…';
    const seconds = vm.downloadEta;
    const minutes = Math.floor(seconds / 60);
    const eta = minutes >= 60 ? Math.floor(minutes / 60) + 'h ' + minutes % 60 + 'm' :
        minutes ? minutes + 'm ' + seconds % 60 + 's' : seconds ? seconds + 's' : '<1s';
    return (vm.downloadKbps / 1000).toFixed(vm.downloadKbps < 100 ? 3 : 1) + ' Mbps · ETA ' + eta;
}

function updateStatusCell(td, vm) {
    var needsSpinner = false;
    var label = '';
    var className = '';

    if (vm.starting) {
        needsSpinner = true;
        label = 'Starting';
        className = 'status-building';
    } else if (vm.buildingVhdx) {
        needsSpinner = true;
        const percent = ' (' + (vm.vhdxProgress || 0) + '%)';
        if (vm.imageStage === 'downloading') label = 'Downloading' + percent;
        else if (vm.imageStage === 'queued') label = 'Waiting for download';
        else if (vm.imageStage === 'reconnecting') label = 'Reconnecting…';
        else if (vm.imageStage === 'checking') label = 'Checking image…';
        else if (vm.imageStage === 'verifying') label = 'Verifying image…';
        else label = vm.vhdxStaging ? 'Staging files…' :
            (vm.isTemplate ? 'Building Template' : 'Building Disk') + percent;
        className = 'status-building';
    } else if (vm.running && vm.shuttingDown) {
        className = 'status-shutting-down';
        label = 'Shutting Down';
    } else if (vm.running && vm.isTemplate) {
        needsSpinner = true;
        label = 'Building Template ';
        className = 'status-building';
    } else if (vm.running && !vm.installComplete && !vm.isTemplate) {
        needsSpinner = true;
        label = 'Installing ' + (vm.osName || 'guest');
        className = 'status-building';
    } else if (gridMode && vm.running && !vm.displayOpen) {
        needsSpinner = true;
        label = !vm.agentOnline ? 'Booting ' + (vm.osName || 'guest') :
            !vm.displayReady && vm.osType !== 'macos27' ? 'Initializing display' : 'Connecting display';
        className = 'status-building';
    } else if (vm.running) {
        className = 'status-running';
        label = 'Running';
    } else {
        className = 'status-stopped';
        label = 'Stopped';
    }

    const statusClass = 'vm-status ' + className;
    const downloading = vm.buildingVhdx && vm.imageStage === 'downloading';
    if (downloading) {
        td.dataset.download = downloadDetails(vm);
        if (td === downloadTrigger) downloadStats.textContent = td.dataset.download;
    } else if (td.dataset.download) {
        if (td === downloadTrigger) hideSpecs();
        delete td.dataset.download;
    }
    const title = downloading ? '' : label;
    if (td.title === title && td.firstChild?.nodeValue === label && td.className === statusClass) return;
    td.className = statusClass;
    td.title = title;
    if (needsSpinner && td.lastElementChild) {
        td.firstChild.nodeValue = label;
        return;
    }
    td.textContent = label;
    if (needsSpinner) {
        const spin = document.createElement('span');
        spin.className = 'spinner';
        td.appendChild(spin);
    }
}

function updateSpecs(entry, vm) {
    var gpu = vm.gpuName || (vm.gpuMode === 1 ? 'Default GPU' : 'None');
    entry.dataset.os = vm.osType;
    entry.querySelector('.os-mark').replaceChildren(vmIcon(vm.osType));
    var specs = entry.querySelector('.resources');
    specs.replaceChildren();
    function spec(icon, text, title) {
        var item = document.createElement('span');
        item.className = 'vm-' + icon;
        item.title = title || text;
        if (icon !== 'system') item.appendChild(vmIcon(icon));
        item.append(text);
        specs.appendChild(item);
    }
    spec('system', vm.osName || vm.osType);
    spec('cpu', vm.cpuCores + (vm.cpuCores === 1 ? ' core' : ' cores'), 'Virtual CPU cores');
    spec('memory', vm.ramMb % 1024 ? vm.ramMb + ' MB' : vm.ramMb / 1024 + ' GB', vm.ramMb + ' MB of memory');
    spec('disk', vm.hddGb + ' GB', 'Virtual disk size');
    spec('gpu', gpu, 'GPU: ' + gpu);
    spec('network', netNames[vm.networkMode] || 'None', 'Network mode');
}

function updateRow(entry, vm, snapshotLabel) {
    var busy = vm.buildingVhdx || vm.starting;
    entry.setAttribute('aria-label', vm.name);
    var name = entry.querySelector('h2');
    name.textContent = vm.name;
    name.parentElement.tabIndex = gridMode ? -1 : 0;
    var move = entry.querySelector('.grid-move');
    move.title = vm.name + ' — Drag to swap, or click two titles';
    move.setAttribute('aria-label', 'Swap ' + vm.name + ' with another viewer');
    if (!gridMode) {
        updateSpecs(entry, vm);
        var agent = entry.querySelector('.agent-dot');
        agent.hidden = vm.isTemplate;
        agent.classList.toggle('online', !!vm.running && !!vm.agentOnline);
        agent.title = (vm.running ? (vm.agentOnline ? 'Agent connected' : 'Agent disconnected') : 'Agent offline') +
            ' — ' + (vm.agentVersion || 'Unknown version');
        agent.setAttribute('aria-label', agent.title);
        entry.querySelector('.agent-version').textContent = vm.running && vm.agentOnline ? vm.agentVersion || '' : '';
    }
    if (!hostBridge.isMac) entry.querySelector('.snap-cell').replaceChildren(makeSnapshotButton(vm.id, snapshotLabel));

    var actions = entry.querySelector('.vm-actions');
    var focused = actions.contains(document.activeElement) && document.activeElement.dataset.vmAction;
    var primary = vm.running
        ? vmAction('connect-idd', 'Connect', hasViewer(vm) && !busy, function() { sendCmd('connectIddVm', {vmId: vm.id}); }, 'Open the VM display')
        : vmAction('start', 'Start', canStartVm(vm), function() { onStartVm(vmIndexById(vm.id)); }, 'Start the VM');
    primary.append(vm.running ? 'Open' : 'Start');
    actions.replaceChildren(primary);
    if (!gridMode || !vm.displayOpen) entry.gridOptions = null;
    if (gridMode && hasViewer(vm)) {
        if (vm.displayOpen) {
            for (const shortcut of viewerShortcuts) {
                if (shortcut[0] === 'usb' && vm.osType === 'macos27') continue;
                actions.appendChild(viewerShortcut(shortcut, button => showWindowOptions(button, vm.id)));
            }
            updateViewerControls(entry, entry.gridOptions);
        }
        var zoom = vm.id === expandedVm;
        actions.appendChild(vmAction(zoom ? 'shrink' : 'expand', zoom ? 'Show all viewers' : 'Enlarge viewer', true, function() {
            expandedVm = expandedVm === vm.id ? null : vm.id;
            renderMachines();
        }));
    }
    if (vm.sshEnabled) {
        var sshReady = vm.running && !busy && (vm.sshState === 2 || vm.sshState === 4);
        var title = vm.sshState === 1 ? 'Installing OpenSSH in the guest…' :
            vm.sshState === 3 ? 'SSH install failed' : !sshReady ? 'SSH unavailable' :
            'Open SSH terminal on localhost:' + vm.sshPort + (vm.sshState === 4 ? ' (key deployed)' : '');
        actions.appendChild(vmAction('ssh', 'SSH', sshReady, function() { sendCmd('sshConnect', {vmId: vm.id}); }, title));
    }
    actions.append(
        vmAction('shutdown', 'Shutdown', vm.running && !busy, function() { sendCmd('shutdownVm', {vmId: vm.id}); }, 'Shut down gracefully'),
        vmAction('stop', vm.isTemplate ? 'Cancel Template Build' : 'Force Stop', vm.running && !busy, function() { onStopVm(vmIndexById(vm.id)); }, 'Force stop immediately')
    );
    if (gridMode && hasViewer(vm)) {
        const options = vmAction('window-options', 'Window Options', vm.displayOpen, () => showWindowOptions(options, vm.id));
        options.setAttribute('aria-haspopup', 'menu');
        actions.appendChild(options);
    }
    actions.append(
        vmAction('edit', 'Edit', canEditVm(vm), function() { openEditVmModal(vmIndexById(vm.id)); }, 'Edit settings when stopped'),
        vmAction('delete', 'Delete', !busy, function() { onDeleteVm(vmIndexById(vm.id)); }, 'Delete sandbox and disks')
    );
    if (focused) actions.querySelector('.' + focused)?.focus({preventScroll: true});
}

const grid = document.getElementById('vm-grid');
const downloadStats = document.getElementById('download-stats');
let downloadTrigger = null;
let visibleSpecs = null;

function hideSpecs() {
    downloadTrigger = null;
    visibleSpecs?.classList.remove('revealed');
    visibleSpecs = null;
}

function revealSpecs(event) {
    const trigger = event.target.closest('.vm-info, .os-mark, .vm-status[data-download]');
    if (!trigger || (gridMode && !trigger.dataset.download)) return;
    const entry = trigger.closest('.vm-entry');
    const specs = trigger.dataset.download ? downloadStats : entry.querySelector('.resources');
    if (specs === downloadStats) specs.textContent = trigger.dataset.download;
    const height = specs.offsetHeight;
    if (!height) {
        const name = entry.querySelector('h2');
        name.title = name.scrollWidth > name.clientWidth ? name.textContent : '';
        return;
    }
    hideSpecs();
    const row = (specs === downloadStats ? trigger : entry).getBoundingClientRect();
    if (specs === downloadStats) {
        downloadTrigger = trigger;
        specs.style.left = Math.max(4, Math.min(row.left, innerWidth - specs.offsetWidth - 4)) + 'px';
    }
    const top = row.bottom + height <= innerHeight ? row.bottom : row.top - height;
    specs.style.setProperty('--spec-top', Math.max(0, top) + 'px');
    specs.classList.add('revealed');
    visibleSpecs = specs;
}

grid.addEventListener('pointerover', revealSpecs);
grid.addEventListener('pointerout', hideSpecs);
grid.addEventListener('focusin', revealSpecs);
grid.addEventListener('focusout', hideSpecs);
grid.addEventListener('pointerdown', hideSpecs);
grid.addEventListener('keydown', event => { if (event.key === 'Escape') hideSpecs(); });
grid.parentElement.addEventListener('scroll', hideSpecs);
window.addEventListener('resize', hideSpecs);
window.addEventListener('blur', hideSpecs);
const gridStart = document.getElementById('grid-start');

function canStartVm(vm) {
    return vm && !vm.running && !vm.starting && !vm.buildingVhdx && !vm.shuttingDown;
}

function inGrid(vm) {
    return vm.running || vm.starting || vm.buildingVhdx;
}

function hasViewer(vm) {
    return vm.running && !vm.isTemplate;
}

function canStartInGrid(vm) {
    return canStartVm(vm) && !vm.isTemplate;
}

const gridPicker = document.getElementById('grid-picker');
const gridChoices = document.getElementById('grid-choices');
const gridSubmit = gridPicker.querySelector('button');
let startingSelection = false;

function updateGridSubmit() {
    const count = gridChoices.querySelectorAll(':checked').length;
    gridSubmit.disabled = !count || startingSelection;
    gridSubmit.textContent = count ? 'Start ' + count + (count === 1 ? ' VM' : ' VMs') : 'Start';
}

function renderGridPicker(available, running) {
    gridStart.disabled = !available.length || startingSelection;
    gridStart.title = available.length ? 'Choose VMs to start' : 'No stopped VMs';
    if (!gridMode || !available.length) gridPicker.classList.remove('dropdown');
    const dropdown = gridPicker.classList.contains('dropdown');
    gridPicker.hidden = !gridMode || !available.length || (!!running && !dropdown);
    gridStart.setAttribute('aria-expanded', String(dropdown));
    gridPicker.querySelector('form').setAttribute('role', dropdown ? 'dialog' : 'group');
    if (gridPicker.hidden) {
        if (gridChoices.childElementCount) gridChoices.replaceChildren();
        return;
    }
    const choices = new Map(Array.from(gridChoices.children, el => [el.firstChild.value, el]));
    available.forEach((vm, i) => {
        let label = choices.get(vm.id);
        if (!label) {
            label = document.createElement('label');
            const input = document.createElement('input');
            input.type = 'checkbox';
            input.value = vm.id;
            const icon = document.createElement('span');
            icon.className = 'os-mark';
            icon.appendChild(vmIcon(vm.osType));
            label.dataset.os = vm.osType;
            label.append(input, icon, document.createElement('span'), document.createElement('small'));
        }
        choices.delete(vm.id);
        if (label.title !== vm.name) label.children[2].textContent = label.title = vm.name;
        const os = vm.osName || vm.osType;
        if (label.lastChild.textContent !== os) label.lastChild.textContent = os;
        if (gridChoices.children[i] !== label) gridChoices.insertBefore(label, gridChoices.children[i] || null);
    });
    for (const stale of choices.values()) stale.remove();
    updateGridSubmit();
}

function closeGridPicker() {
    if (!gridPicker.classList.contains('dropdown')) return;
    gridPicker.classList.remove('dropdown');
    gridStart.focus();
    renderMachines();
}

function positionGridPicker() {
    const bounds = gridStart.getBoundingClientRect();
    gridPicker.style.setProperty('--menu-top', Math.ceil(bounds.bottom + 4) + 'px');
    gridPicker.style.setProperty('--menu-right', Math.max(8, innerWidth - bounds.right) + 'px');
}

gridStart.onclick = function() {
    if (!gridMode || !vms.some(canStartInGrid) || startingSelection) return;
    gridPicker.classList.add('dropdown');
    renderMachines();
    gridChoices.querySelector('input')?.focus();
};

gridPicker.onclick = event => {
    if (event.target === gridPicker) closeGridPicker();
};
gridChoices.onchange = updateGridSubmit;
gridPicker.querySelector('form').onsubmit = async event => {
    event.preventDefault();
    if (!gridMode || startingSelection) return;
    const ids = Array.from(gridChoices.querySelectorAll(':checked'), input => input.value);
    if (!ids.length) return;
    event.target.reset();
    startingSelection = true;
    try {
        if (gridPicker.classList.contains('dropdown')) closeGridPicker();
        else renderMachines();
        for (const id of ids) {
            if (!gridMode) break;
            const idx = vmIndexById(id);
            if (canStartInGrid(vms[idx])) await onStartVm(idx);
        }
    } finally {
        startingSelection = false;
        renderMachines();
    }
};

function renderMachines() {
    updateEditVmModal();
    renderSnapshotModal();
    var ids = new Set(vms.map(function(vm) { return vm.id; }));
    Object.keys(rowCache).forEach(function(id) {
        if (ids.has(id)) return;
        if (visibleSpecs?.parentElement === rowCache[id] || rowCache[id].contains(downloadTrigger)) hideSpecs();
        rowCache[id].remove();
        delete rowCache[id];
        if (selectedVm === id) selectedVm = null;
    });
    const members = gridMode ? vms.filter(inGrid) : [];
    renderGridPicker(gridMode ? vms.filter(canStartInGrid) : [], members.length);
    if (!members.some(vm => vm.id === expandedVm && hasViewer(vm))) expandedVm = null;
    var canSwap = gridMode && members.length > 1 && !expandedVm;
    document.getElementById('vm-section').classList.toggle('can-swap', canSwap);
    if ((gridDrag || swapSource) && (!canSwap || (swapSource && !members.some(vm => vm.id === swapSource)))) clearSwap();
    document.getElementById('pane-size').hidden = !canSwap || !mainLayouts.includes(paneLayout);
    updateShareLabel();
    vms.forEach(function(vm, i) {
        var entry = rowCache[vm.id];
        if (!entry) {
            entry = document.createElement('article');
            entry.className = 'vm-entry';
            entry.dataset.vmId = vm.id;
            entry.innerHTML = '<div class="os-mark"></div><div class="vm-info"><h2></h2></div>' +
                '<div class="vm-state"><span class="agent-dot" role="img"></span><span class="vm-status"></span>' +
                '<span class="agent-version" aria-hidden="true"></span></div>' +
                '<div class="resources"></div>' +
                '<div class="snap-cell"></div><div class="vm-actions"></div><div class="viewer"><progress max="100" aria-label="Disk progress" hidden></progress></div>';
            entry.querySelector('.resources').id = 'specs-' + vm.id;
            entry.querySelector('.vm-info').setAttribute('aria-describedby', 'specs-' + vm.id);
            var move = document.createElement('button');
            move.className = 'grid-move';
            move.setAttribute('aria-pressed', 'false');
            move.appendChild(vmIcon('grip'));
            move.onclick = function(event) {
                if (event.detail === 0) choosePane(entry);
            };
            entry.querySelector('.vm-info').prepend(move);
            entry.onclick = function(e) {
                if (!e.target.closest('button')) selectVm(vm.id);
            };
            rowCache[vm.id] = entry;
        }
        if (grid.children[i] !== entry) grid.insertBefore(entry, grid.children[i] || null);
        entry.hidden = gridMode && (!inGrid(vm) || !!expandedVm && expandedVm !== vm.id);
        if (entry.hidden) return;
        updateStatusCell(entry.querySelector('.vm-status'), vm);
        entry.classList.toggle('provisioning', !vm.displayOpen || vm.isTemplate);
        const progress = entry.querySelector('progress');
        progress.hidden = !vm.buildingVhdx || vm.vhdxStaging || !!vm.imageStage && vm.imageStage !== 'downloading';
        if (!progress.hidden) progress.value = vm.vhdxProgress || 0;
        const snapshotLabel = !hostBridge.isMac && (vm.hasSnapshots
            ? snapshotPath(vm, selectedSnap.get(vm.id) || 'current') : 'No snapshots');
        var sig = JSON.stringify([gridMode, expandedVm === vm.id, gridMode && vm.displayOpen, vm.name, vm.running, vm.starting, vm.buildingVhdx, vm.shuttingDown,
            !gridMode && vm.agentOnline, !gridMode && vm.agentVersion, vm.installComplete, vm.isTemplate, vm.sshEnabled, vm.sshState,
            vm.sshPort, vm.osType, vm.osName, vm.ramMb, vm.hddGb, vm.cpuCores, vm.gpuMode, vm.gpuId,
            vm.gpuName, vm.networkMode, snapshotLabel]);
        if (entry.signature !== sig) {
            updateRow(entry, vm, snapshotLabel);
            entry.signature = sig;
        }
    });
    var empty = document.getElementById('empty-library');
    empty.hidden = gridMode ? members.length > 0 || !gridPicker.hidden : vms.length > 0;
    empty.querySelector('h2').textContent = gridMode ? 'No running VMs' : 'No sandboxes yet';
    empty.querySelector('button').textContent = gridMode ? 'Exit Swarm Manager' : 'Create your first sandbox';
    empty.querySelector('button').onclick = gridMode ? () => setGrid(false) : openCreateModal;
    if (gridMode) {
        if (layoutFrame) cancelAnimationFrame(layoutFrame);
        layoutViewers();
    }
}

let gridMode = false;
let gridOverlay = null;
let expandedVm = null;
let layoutFrame = 0;
let lastLayout = '';
const mainLayouts = ['left', 'right', 'top', 'bottom'];
const layoutPicker = document.getElementById('pane-layout');
const layoutNames = {
    auto: 'Auto', grid: 'Grid', columns: 'Columns', stack: 'Stacked rows',
    left: 'Main left', right: 'Main right', top: 'Main top', bottom: 'Main bottom'
};
let paneLayout = 'auto';
const paneShare = document.getElementById('pane-share');
let gridOrder = [];
let swapSource = null;
let gridDrag = null;

try {
    const savedGrid = JSON.parse(localStorage.getItem('viewerGrid') || '{}');
    if (Object.hasOwn(layoutNames, savedGrid.layout))
        paneLayout = savedGrid.layout;
    if (Number.isFinite(savedGrid.share)) paneShare.value = savedGrid.share;
    if (Array.isArray(savedGrid.order)) gridOrder = savedGrid.order.filter(id => typeof id === 'string');
} catch {}

function saveGrid() {
    try {
        localStorage.setItem('viewerGrid', JSON.stringify({
            layout: paneLayout, share: paneShare.valueAsNumber, order: gridOrder
        }));
    } catch {}
    renderMachines();
}

function clearSwap() {
    var drag = gridDrag;
    gridDrag = null;
    if (drag && drag.button.hasPointerCapture(drag.pointer)) drag.button.releasePointerCapture(drag.pointer);
    if (drag?.moving) {
        drag.button.closest('.vm-entry')?.classList.remove('dragging');
        document.getElementById('swap-hint').textContent = 'Choose another VM title to swap';
        scheduleLayout();
    }
    setSwapSource(null);
    grid.querySelector('.swap-target')?.classList.remove('swap-target');
}

function gridMachines(includeStopped = false) {
    if (!gridOrder.length) return vms.filter(inGrid);
    const rank = new Map(gridOrder.map((id, index) => [id, index]));
    const machines = vms.filter(vm => inGrid(vm) || (includeStopped && rank.has(vm.id)));
    return machines.sort((a, b) => (rank.get(a.id) ?? rank.size) - (rank.get(b.id) ?? rank.size));
}

function swapPanes(source, target) {
    clearSwap();
    if (!target || source === target) return;
    var order = gridMachines(true).map(vm => vm.id);
    var a = order.indexOf(source), b = order.indexOf(target);
    if (a < 0 || b < 0 || rowCache[source].hidden || rowCache[target].hidden) return;
    [order[a], order[b]] = [order[b], order[a]];
    gridOrder = order;
    saveGrid();
}

function setSwapSource(entry) {
    var previous = rowCache[swapSource];
    document.getElementById('vm-section').classList.toggle('swapping', !!entry);
    if (previous) {
        previous.classList.remove('swap-source');
        previous.querySelector('.grid-move').setAttribute('aria-pressed', 'false');
    }
    swapSource = entry ? entry.dataset.vmId : null;
    if (entry) {
        entry.classList.add('swap-source');
        entry.querySelector('.grid-move').setAttribute('aria-pressed', 'true');
    }
}

function choosePane(entry) {
    if (swapSource) swapPanes(swapSource, entry.dataset.vmId);
    else setSwapSource(entry);
}

function dropPane(event) {
    return document.elementFromPoint(event.clientX, event.clientY)?.closest('.vm-entry');
}

grid.addEventListener('pointerdown', function(event) {
    var button = event.target.closest('.grid-move');
    if (!button || !event.isPrimary || event.button !== 0) return;
    button.setPointerCapture(event.pointerId);
    gridDrag = { button, pointer: event.pointerId, x: event.clientX, y: event.clientY };
});

grid.addEventListener('pointermove', function(event) {
    if (!gridDrag || event.pointerId !== gridDrag.pointer) return;
    var source = gridDrag.button.closest('.vm-entry');
    if (!gridDrag.moving) {
        if (Math.hypot(event.clientX - gridDrag.x, event.clientY - gridDrag.y) < 5) return;
        gridDrag.moving = true;
        setSwapSource(source);
        if (vms[vmIndexById(swapSource)]?.displayOpen) source.classList.add('dragging');
        document.getElementById('swap-hint').textContent = 'Drop on a viewer to swap';
        scheduleLayout();
    }
    var target = dropPane(event);
    if (target === source) target = null;
    if (gridDrag.target === target) return;
    gridDrag.target?.classList.remove('swap-target');
    target?.classList.add('swap-target');
    gridDrag.target = target;
});

grid.addEventListener('pointerup', function(event) {
    if (!gridDrag || gridDrag.pointer !== event.pointerId) return;
    if (gridDrag.moving) swapPanes(swapSource, dropPane(event)?.dataset.vmId);
    else {
        const entry = gridDrag.button.closest('.vm-entry');
        gridDrag = null;
        choosePane(entry);
    }
});

for (const name of ['pointercancel', 'lostpointercapture']) {
    grid.addEventListener(name, event => {
        if (gridDrag && gridDrag.pointer === event.pointerId) clearSwap();
    });
}
window.addEventListener('blur', clearSwap);
document.addEventListener('pointerdown', event => {
    if (swapSource && !event.target.closest('.grid-move')) clearSwap();
});

function updateShareLabel() {
    document.querySelector('#pane-size output').value = paneShare.value + '%';
}

paneShare.oninput = updateShareLabel;
paneShare.onchange = saveGrid;

function configureGrid(settings) {
    const running = gridMachines().filter(hasViewer).map(vm => vm.id);
    const focus = settings.expandedVmId;
    if (settings.order?.some(id => !running.includes(id)) ||
        (focus && focus !== 'all' && !running.includes(focus))) return;
    clearSwap();
    if (settings.reset) {
        gridOrder = [];
        paneLayout = 'auto';
        paneShare.value = 60;
    }
    if (settings.layout) paneLayout = settings.layout;
    if (settings.mainPercent !== undefined) paneShare.value = settings.mainPercent;
    if (settings.order) {
        gridOrder = settings.order.slice();
        if (gridOrder.length && !settings.reset)
            gridOrder.push(...running.filter(id => !gridOrder.includes(id)));
    }
    if (settings.reset || focus !== undefined) expandedVm = focus && focus !== 'all' ? focus : null;
    saveGrid();
}

const gridView = document.getElementById('grid-view');
const gridLaunch = document.getElementById('grid-launch');
const gridWindowed = document.getElementById('grid-windowed');
const gridDisplays = document.getElementById('grid-displays');
const gridMonitors = document.getElementById('grid-monitors');

function launchGrid(monitorId) {
    gridLaunch.hidePopover();
    sendCmd('gridLaunch', {monitorId});
}

function showGridMonitors(monitors) {
    if (!gridLaunch.matches(':popover-open')) return;
    gridMonitors.replaceChildren(...monitors.map((monitor, index) => {
        const button = document.createElement('button');
        const number = monitor.id.match(/DISPLAY([0-9]+)$/)?.[1] || index + 1;
        const display = 'Display ' + number;
        button.textContent = monitor.name === monitor.id ? display : monitor.name;
        if (monitors.length > 1 && button.textContent !== display) {
            const label = document.createElement('span');
            label.textContent = display;
            button.appendChild(label);
        }
        button.onclick = () => launchGrid(monitor.id);
        return button;
    }));
    gridDisplays.disabled = !monitors.length;
}

function showDisplays(open) {
    gridMonitors.hidden = !open;
    gridDisplays.setAttribute('aria-expanded', String(open));
}

gridView.onclick = event => {
    if (!gridMode) {
        gridWindowed.autofocus = event.detail === 0;
        return;
    }
    event.preventDefault();
    setGrid(false);
};
gridLaunch.addEventListener('beforetoggle', event => {
    if (event.newState !== 'open') return;
    showDisplays(false);
    gridDisplays.disabled = true;
    sendCmd('gridMonitors');
});
gridLaunch.addEventListener('toggle', () => {
    if (hostBridge.isWebView2) reportMinSize();
});
gridWindowed.onclick = () => launchGrid();
gridWindowed.onpointerenter = () => showDisplays(false);
gridDisplays.onpointerenter = () => showDisplays(true);
gridDisplays.onclick = event => {
    showDisplays(true);
    if (event.detail === 0) gridMonitors.firstElementChild?.focus();
};
gridLaunch.onkeydown = event => {
    const inDisplays = gridMonitors.contains(event.target);
    if (event.key === 'ArrowRight' && event.target === gridDisplays) gridDisplays.click();
    else if ((event.key === 'ArrowLeft' || event.key === 'Escape') && !gridMonitors.hidden) {
        showDisplays(false);
        gridDisplays.focus();
    } else if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
        const buttons = Array.from((inDisplays ? gridMonitors : gridLaunch).querySelectorAll(':scope > button:enabled'));
        const next = buttons.indexOf(event.target) + (event.key === 'ArrowDown' ? 1 : -1);
        buttons[(next + buttons.length) % buttons.length]?.focus();
    } else return;
    event.preventDefault();
};

function setGrid(enabled, notify = true) {
    if (gridMode === enabled) return;
    hideSpecs();
    gridMode = enabled;
    if (enabled) document.getElementById('vm-scroll').scrollTop = 0;
    else {
        expandedVm = null;
        gridOverlay = null;
        positionGridToolbar();
    }
    document.getElementById('vm-section').classList.toggle('workspace', enabled);
    gridLaunch.hidePopover();
    gridView.popoverTargetElement = enabled ? null : gridLaunch;
    gridView.querySelector('span').textContent = enabled ? 'Exit Swarm Manager' : 'Swarm Manager';
    if (!enabled && notify) hostBridge.send('viewerGrid', {active: false});
    lastLayout = '';
    renderMachines();
}

function paneRects(mode, count, bounds) {
    const rects = [];
    if (!count) return rects;
    if (count === 1) mode = 'auto';
    var x = 0, y = 0, w = 1, h = 1;
    function place(left, top, width, height) {
        rects.push({left, top, width, height});
    }
    if (mainLayouts.includes(mode)) {
        var share = paneShare.valueAsNumber / 100;
        var side = mode === 'left' || mode === 'right';
        place(mode === 'right' ? 1 - share : 0, mode === 'bottom' ? 1 - share : 0,
            side ? share : 1, side ? 1 : share);
        count--;
        if (side) w -= share;
        else h -= share;
        if (mode === 'left') x = share;
        if (mode === 'top') y = share;
    }

    var width = bounds.width * w;
    var height = bounds.height * h;
    var rows = 1;
    var best = Infinity;
    if (mode === 'grid') rows = Math.ceil(count / Math.ceil(Math.sqrt(count)));
    else if (mode === 'columns') rows = Math.ceil(count / Math.max(1, Math.floor(width / 160)));
    else if (mode === 'stack') rows = Math.min(count, Math.max(1, Math.floor(height / 120)));
    else {
        for (var n = 1; n <= count; n++) {
            var score = 0;
            for (var r = 0; r < n; r++) {
                var cols = Math.floor(count / n) + (r < count % n ? 1 : 0);
                var aspect = Math.max(1, width / cols - 2) / Math.max(1, height / n - 24);
                score += cols * Math.abs(Math.log(aspect * 9 / 16));
            }
            if (score < best) { rows = n; best = score; }
        }
    }
    for (var row = 0; row < rows; row++) {
        var columns = Math.floor(count / rows) + (row < count % rows ? 1 : 0);
        for (var col = 0; col < columns; col++)
            place(x + col * w / columns, y + row * h / rows, w / columns, h / rows);
    }
    return rects;
}

for (const [mode, name] of Object.entries(layoutNames)) {
    const button = document.createElement('button');
    button.value = mode;
    button.title = name;
    button.setAttribute('aria-label', name);
    if (mode === 'auto') button.textContent = name;
    button.onclick = () => configureGrid({layout: mode, expandedVmId: 'all'});
    layoutPicker.appendChild(button);
}

let layoutPreviewKey;
function drawLayouts(count, bounds) {
    const key = [count, bounds.width, bounds.height, paneShare.value, paneLayout, !!expandedVm].join(':');
    if (key === layoutPreviewKey) return;
    layoutPreviewKey = key;
    for (const button of layoutPicker.children) {
        const mode = button.value;
        const selected = paneLayout === mode;
        button.setAttribute('aria-pressed', String(selected && !expandedVm));
        button.hidden = count < 2 || (mode === 'grid' && count === 2 && !selected);
        if (button.hidden || mode === 'auto') continue;
        const rects = paneRects(mode, count, bounds);
        const preview = rects.map(({left, top, width, height}) =>
            '<rect x="' + left * 18 + '" y="' + top * 10 + '" width="' + width * 18 +
            '" height="' + height * 10 + '"/>').join('');
        button.innerHTML = '<svg aria-hidden="true" viewBox="-1 -1 20 12">' + preview + '</svg>';
    }
}

const shiftedControls = new Set();

function positionGridToolbar() {
    for (const control of shiftedControls) control.style.translate = '';
    shiftedControls.clear();
    if (!gridOverlay) return;
    const bar = document.querySelector('.library-bar');
    if (gridOverlay.top >= bar.offsetHeight || gridOverlay.bottom <= 0) return;
    const controls = bar.querySelectorAll('#grid-layout button, #pane-size, #swap-hint, .library-bar > button');
    const items = [];
    for (const el of controls) {
        const left = el.offsetLeft, width = el.offsetWidth, top = el.offsetTop;
        if (width && top < gridOverlay.bottom && top + el.offsetHeight > gridOverlay.top)
            items.push({el, left, right: left + width, width});
    }
    const first = items.findIndex(item => item.right > gridOverlay.left);
    if (first < 0 || items[first].left >= gridOverlay.right) return;
    const last = items.findLastIndex(item => item.left < gridOverlay.right);
    let edge = gridOverlay.right;
    const shifts = [];
    for (let i = first; i < items.length && items[i].left < edge; ++i) {
        shifts.push([items[i].el, edge - items[i].left]);
        edge += items[i].width + 2;
    }
    if (edge > innerWidth) {
        shifts.length = 0;
        edge = gridOverlay.left;
        for (let i = last; i >= 0 && items[i].right > edge; --i) {
            shifts.push([items[i].el, edge - items[i].right]);
            edge -= items[i].width + 2;
        }
        if (edge < 0) return;
    }
    for (const [el, shift] of shifts) {
        el.style.translate = shift + 'px';
        shiftedControls.add(el);
    }
}

function layoutViewers() {
    layoutFrame = 0;
    if (!gridMode || !innerWidth || !innerHeight) return;
    const members = gridMachines();
    const running = members.filter(hasViewer);
    const visible = expandedVm ? members.filter(vm => vm.id === expandedVm) : members;
    const bounds = grid.getBoundingClientRect();
    drawLayouts(members.length, bounds);
    if (hostBridge.isMac) positionGridToolbar();
    paneRects(paneLayout, visible.length, bounds).forEach(({left, top, width, height}, index) => {
        const style = rowCache[visible[index].id].style;
        style.setProperty('--left', left * 100 + '%');
        style.setProperty('--top', top * 100 + '%');
        style.setProperty('--width', width * 100 + '%');
        style.setProperty('--height', height * 100 + '%');
        let titleInset = 0, actionsInset = 0;
        const headerTop = bounds.top + top * bounds.height;
        if (gridOverlay && headerTop < gridOverlay.bottom && headerTop + 23 > gridOverlay.top) {
            const start = bounds.left + left * bounds.width;
            const end = start + width * bounds.width;
            const leftSpace = gridOverlay.left - start;
            const rightSpace = end - gridOverlay.right;
            if (end > gridOverlay.left && start < gridOverlay.right) {
                if (rightSpace < 240 && leftSpace > rightSpace)
                    actionsInset = Math.min(end - gridOverlay.left, Math.max(0, end - start - 280));
                else if (leftSpace < 130 && rightSpace > leftSpace)
                    titleInset = Math.min(gridOverlay.right - start, Math.max(0, end - start - 280));
            }
        }
        style.setProperty('--title-inset', titleInset + 'px');
        style.setProperty('--actions-inset', actionsInset + 'px');
    });
    const dropdown = gridPicker.classList.contains('dropdown');
    if (dropdown) positionGridPicker();
    const modals = document.querySelectorAll('.modal-overlay.active');
    const modal = modals[0];
    const covered = dropdown || !!modal;
    if (covered && (gridDrag || swapSource)) clearSwap();
    var panes = running.map(function(vm) {
        var rect = rowCache[vm.id].querySelector('.viewer').getBoundingClientRect();
        return { vmId: vm.id, left: Math.round(rect.left), top: Math.round(rect.top),
            right: Math.round(rect.right), bottom: Math.round(rect.bottom) };
    });
    var data = {active: true, width: innerWidth, height: innerHeight, covered, panes,
        layout: paneLayout, mainPercent: paneShare.valueAsNumber, expandedVmId: expandedVm || 'all'};
    if (gridDrag?.moving && running.some(vm => vm.id === swapSource && vm.displayOpen)) data.dragVmId = swapSource;
    const overlay = dropdown && !modal ? gridPicker : !dropdown && modals.length === 1 ? modal : null;
    const panel = overlay?.querySelector('.grid-panel');
    if (panel) {
        const {left, top, right, bottom} = panel.getBoundingClientRect();
        data.panel = {left: Math.floor(left), top: Math.floor(top), right: Math.ceil(right), bottom: Math.ceil(bottom)};
    }
    var signature = JSON.stringify([data, running.map(vm => [vm.agentOnline, vm.displayReady, vm.displayOpen])]);
    if (lastLayout !== signature) {
        lastLayout = signature;
        hostBridge.send('viewerGrid', data);
    }
}

function scheduleLayout() {
    if (gridMode && !layoutFrame) layoutFrame = requestAnimationFrame(layoutViewers);
}

new ResizeObserver(function() {
    if (!gridMode && minSizeReported) reportMinSize();
    else scheduleLayout();
}).observe(grid);
const panels = new ResizeObserver(scheduleLayout);
document.querySelectorAll('.grid-panel').forEach(panel => panels.observe(panel));
gridStart.addEventListener('transitionend', scheduleLayout);
const overlayObserver = new MutationObserver(function() {
    if (gridMode) scheduleLayout();
    else if (hostBridge.isWebView2 && minSizeReported) reportMinSize();
});
document.querySelectorAll('.modal-overlay').forEach(el =>
    overlayObserver.observe(el, {attributes: true, attributeFilter: ['class']}));

const logOverlay = document.getElementById('log-overlay');
const logOutput = document.getElementById('log-output');

function appendLog(message) {
    const follow = logOverlay.classList.contains('active') &&
        logOutput.scrollTop + logOutput.clientHeight >= logOutput.scrollHeight - 4;
    logOutput.append(new Date().toLocaleTimeString() + '   ' + message + '\n');
    if (logOutput.childNodes.length > 500) logOutput.firstChild.remove();
    if (follow) logOutput.scrollTop = logOutput.scrollHeight;
}

function openLog() {
    logOverlay.classList.add('active');
    logOutput.scrollTop = logOutput.scrollHeight;
    logOverlay.querySelector('.modal-buttons button').focus();
}

logOverlay.addEventListener('click', function(event) {
    if (gridMode && event.target === this) closeLog();
});

function closeLog() {
    logOverlay.classList.remove('active');
    document.getElementById('btn-show-log').focus();
}

function showWindowOptions(button, id) {
    const rect = button.getBoundingClientRect();
    let toolbar = 0;
    for (const item of button.parentElement.querySelectorAll('[data-shortcut]'))
        if (item.offsetWidth) toolbar |= Number(item.dataset.shortcut);
    sendCmd('vmContextMenu', {
        vmId: id, items: [{action: 'window-options', label: 'Window Options'}],
        shortcut: Number(button.dataset.shortcut || 0), toolbar,
        x: Math.round(hostBridge.isMac && !button.dataset.shortcut ? rect.right : rect.left), y: Math.min(innerHeight, Math.round(rect.bottom + 2)),
        width: innerWidth, height: innerHeight
    });
}

function vmContextItems(id) {
    var row = rowCache[id], index = vmIndexById(id);
    if (!row || index < 0) return null;
    selectVm(id);
    var order = ['window-options', 'start', 'connect-idd', 'ssh', 'shutdown', 'stop', 'edit', 'snapshots', 'delete'];
    var buttons = order.map(function(action) { return row.querySelector('[data-vm-action="' + action + '"]'); })
        .filter(function(btn) { return btn && !btn.disabled; });
    const items = buttons.map(btn => ({action: btn.dataset.vmAction, label: btn.dataset.menuLabel}));
    return {vmId: id, items};
}

function takeVmContextItems() {
    var target = vmContextTarget;
    vmContextTarget = null;
    return target ? vmContextItems(target) : null;
}

function invokeVmContextAction(id, action) {
    var index = vmIndexById(id);
    if (pendingConfirm || index < 0) return;
    if (action === 'start') return onStartVm(index);
    var row = rowCache[id];
    if (!row || row.hidden) return;
    var button = Array.from(row.querySelectorAll('[data-vm-action]')).find(function(btn) { return btn.dataset.vmAction === action; });
    if (button && !button.disabled) button.click();
}

document.addEventListener('contextmenu', function(event) {
    var row = event.target.closest('#vm-grid [data-vm-id]');
    vmContextTarget = row ? row.dataset.vmId : null;
    if (hostBridge.isMac && row) {
        event.preventDefault();
        var menu = takeVmContextItems();
        if (menu && menu.items.length) sendCmd('vmContextMenu', Object.assign(menu, { x: event.clientX / innerWidth, y: event.clientY / innerHeight }));
    }
});

/* ---- VM Selection ---- */

function selectVm(id) {
    if (id === selectedVm) return;
    rowCache[selectedVm]?.classList.remove('selected');
    selectedVm = id;
    rowCache[id].classList.add('selected');
}

function updateVmList(next) {
    selectedSnap.forEach(function(value, id) {
        var before = vms.find(function(vm) { return vm.id === id; });
        var after = next.find(function(vm) { return vm.id === id; });
        if (!before || !after || snapshotTreeSignature(before) !== snapshotTreeSignature(after))
            selectedSnap.delete(id);
    });
    vms = next;
}

function vmIndexById(id) {
    return vms.findIndex(function(vm) { return vm.id === id; });
}

function canEditVm(vm) {
    return vm.installComplete && !vm.isTemplate && !vm.running && !vm.starting && !vm.buildingVhdx;
}

function openEditVmModal(idx) {
    var vm = vms[idx];
    if (!vm || !canEditVm(vm)) return;
    editVmState = {
        id: vm.id, name: vm.name, initial: Object.assign({}, vm), netAdapter: vm.netAdapter || '',
        gpuEditable: !hostBridge.isMac || vm.osType === 'windows11' || isLinuxGuest(vm.osType),
        previousFocus: rowCache[vm.id].querySelector('.edit')
    };
    document.getElementById('edit-vm-title').textContent = 'Edit ' + vm.name;
    document.getElementById('edit-ram-size').value = vm.ramMb;
    document.getElementById('edit-ram-size').min = 4096;
    document.getElementById('edit-cpu-cores').value = vm.cpuCores;
    document.getElementById('edit-hdd-size').value = vm.hddGb;
    document.getElementById('edit-hdd-size').min = vm.hddGb;
    document.getElementById('edit-gpu-label').style.display = editVmState.gpuEditable ? '' : 'none';
    document.getElementById('edit-gpu-row').style.display = editVmState.gpuEditable ? '' : 'none';
    if (hostBridge.isMac) {
        var gpuSelect = document.getElementById('edit-gpu-mode');
        gpuSelect.options[0].hidden = gpuSelect.options[0].disabled = true;
        gpuSelect.options[1].textContent = vm.osType === 'windows11' ? 'Software (WARP)' : 'Software';
    }
    setGpuSelection('edit-gpu-mode', vm);
    document.getElementById('edit-gpu-memory-size').value = vm.gpuMemoryMb || '';
    document.getElementById('edit-net-mode').value = String(vm.networkMode);
    setEditAdapter(vm.netAdapter);
    onNetModeChange('edit-');
    updateEditVmModal();
    document.getElementById('edit-vm-overlay').classList.add('active');
    document.getElementById('edit-ram-size').focus();
}

function closeEditVmModal() {
    document.getElementById('edit-vm-overlay').classList.remove('active');
    restoreVmModalFocus(editVmState, '.edit');
    editVmState = null;
}

function restoreVmModalFocus(state, selector) {
    if (!state) return;
    var target = state.previousFocus;
    if (!target || !target.isConnected || target.disabled) {
        var row = rowCache[state.id];
        target = row && row.querySelector(selector);
    }
    if (!target || !target.isConnected || target.disabled) target = document.getElementById('btn-new-sandbox');
    target.focus();
}

function editVmValues() {
    var values = {
        ramMb: document.getElementById('edit-ram-size').valueAsNumber,
        cpuCores: document.getElementById('edit-cpu-cores').valueAsNumber,
        hddGb: document.getElementById('edit-hdd-size').valueAsNumber
    };
    if (editVmState.gpuEditable) {
        Object.assign(values, selectedGpu('edit-gpu-mode'));
        if (hostBridge.isMac && values.gpuId === metalGpuId) values.gpuMemoryMb = metalMemoryValue('edit-');
    }
    if (!hostBridge.isMac) {
        values.networkMode = Number(document.getElementById('edit-net-mode').value);
        values.netAdapter = editVmState.netAdapter;
    }
    return values;
}

function editVmValidationError(values) {
    if (!Number.isInteger(values.cpuCores) || values.cpuCores < 1 || values.cpuCores > 2147483647)
        return 'CPU cores must be a whole number of at least 1.';
    var minRam = 4096;
    if (values.ramMb !== editVmState.initial.ramMb &&
        (!Number.isInteger(values.ramMb) || values.ramMb < minRam || values.ramMb > 2147483647))
        return 'RAM must be a whole number of at least ' + minRam + ' MB.';
    if (!Number.isInteger(values.hddGb) || values.hddGb < editVmState.initial.hddGb || values.hddGb > 2147483647)
        return 'Disk size must be a whole number of at least ' + editVmState.initial.hddGb + ' GB.';
    if (values.gpuMemoryMb !== undefined) return metalMemoryError('edit-') || '';
    return '';
}

function updateEditVmModal() {
    if (!editVmState) return;
    var vm = vms[vmIndexById(editVmState.id)];
    if (!vm) { closeEditVmModal(); return; }
    document.getElementById("edit-vm-title").textContent = "Edit " + vm.name;
    setMetalMemoryVisibility('edit-', hostBridge.isMac && editVmState.gpuEditable && selectedGpu('edit-gpu-mode').gpuId === metalGpuId);
    var values = editVmValues();
    var conflict = false;
    var fields = { ramMb: 'edit-ram-size', cpuCores: 'edit-cpu-cores', hddGb: 'edit-hdd-size' };
    var disk = document.getElementById('edit-hdd-size');
    disk.min = vm.hddGb;
    if (!hostBridge.isMac) {
        fields.networkMode = 'edit-net-mode';
        if (vm.netAdapter !== editVmState.initial.netAdapter) {
            if (values.netAdapter === (editVmState.initial.netAdapter || '')) {
                editVmState.netAdapter = vm.netAdapter || '';
                setEditAdapter(vm.netAdapter);
            }
            editVmState.initial.netAdapter = vm.netAdapter;
        }
    }
    Object.keys(fields).forEach(function(field) {
        if (vm[field] === editVmState.initial[field]) return;
        if (values[field] !== editVmState.initial[field] && values[field] !== vm[field]) {
            conflict = true;
            return;
        }
        document.getElementById(fields[field]).value = vm[field];
        editVmState.initial[field] = vm[field];
    });
    updateNetworkSelector('edit-');
    if (values.gpuMode !== undefined && gpuSelectionValue(vm) !== gpuSelectionValue(editVmState.initial)) {
        if (gpuSelectionValue(values) !== gpuSelectionValue(editVmState.initial) &&
            gpuSelectionValue(values) !== gpuSelectionValue(vm)) conflict = true;
        else {
            setGpuSelection('edit-gpu-mode', vm);
            editVmState.initial.gpuMode = vm.gpuMode;
            editVmState.initial.gpuId = vm.gpuId;
        }
    }
    var disabled = !canEditVm(vm);
    document.querySelectorAll('#edit-vm-overlay input, #edit-vm-overlay select').forEach(function(el) {
        el.disabled = !!disabled;
    });
    var diskError = vm.hasSnapshots ? 'Disk growth requires a VM without snapshots or branches.' : vm.diskResizeAgentError;
    disk.disabled = disabled || !!diskError;
    disk.parentElement.title = diskError || '';
    var values = editVmValues();
    var error = disabled ? 'Only fully installed, stopped VMs can be edited.' :
        conflict ? 'These settings changed in another interface. Reopen this editor to review the latest values.' : editVmValidationError(values);
    document.getElementById('edit-vm-warn').textContent = error;
    document.getElementById('btn-save-edit-vm').disabled = !!error;
}

function submitVmEdit(vmId, edit, awaitResult) {
    if (edit.field !== 'hddGb' && !awaitResult) {
        sendCmd('editVm', Object.assign({ vmId: vmId }, edit));
        return;
    }
    if (vmIndexById(vmId) < 0) return Promise.resolve('The VM is no longer available.');
    return new Promise(function(resolve) {
        var requestId = ++vmEditRequestId;
        pendingVmEdit = { requestId: requestId, resolve: resolve };
        sendCmd('editVm', Object.assign({ vmId: vmId, requestId: requestId }, edit));
    });
}

async function saveEditVm() {
    if (!editVmState || pendingConfirm || pendingVmEdit) return;
    updateEditVmModal();
    if (!editVmState || document.getElementById('btn-save-edit-vm').disabled) return;
    var draft = editVmState;
    var vm = vms[vmIndexById(draft.id)];
    var values = editVmValues();
    var edits = [];
    var adapterChanged = values.netAdapter !== (draft.initial.netAdapter || '');
    if (values.ramMb !== draft.initial.ramMb) values.ramMb = alignRamMb(values.ramMb);
    if (!hostBridge.isMac && (values.networkMode !== draft.initial.networkMode ||
        (values.networkMode === 2 && adapterChanged))) {
        var netAdapter = adapterChanged ? values.netAdapter : document.getElementById('edit-net-adapter').value;
        edits.push({
            field: 'networkMode', value: String(values.networkMode),
            netAdapter: values.networkMode === 2 ? netAdapter : undefined
        });
    }
    ['ramMb', 'cpuCores'].forEach(function(field) {
        if (values[field] !== draft.initial[field] && values[field] !== vm[field])
            edits.push({ field: field, value: String(values[field]) });
    });
    var gpuChanged = values.gpuMode !== undefined && gpuSelectionValue(values) !== gpuSelectionValue(draft.initial) &&
        gpuSelectionValue(values) !== gpuSelectionValue(vm);
    var memoryChanged = values.gpuMemoryMb !== undefined && values.gpuMemoryMb !== vm.gpuMemoryMb;
    if (gpuChanged || memoryChanged) {
        edits.push({ field: 'gpuMode', value: String(values.gpuMode), gpuId: values.gpuId,
            gpuMemoryMb: values.gpuMemoryMb });
    }

    if (values.hddGb > vm.hddGb) {
        var result = await showModal(
            'Increase Disk Size?',
            'Increasing the disk to ' + values.hddGb + ' GB is permanent. You cannot reduce its size afterward.',
            'Increase Disk Size',
            {
                cancelText: 'Cancel Disk Size Increase', confirmClass: 'primary',
                progressText: 'Increasing disk size…',
                action: function() { return submitVmEdit(draft.id, { field: 'hddGb', value: values.hddGb }); }
            }
        );
        if (typeof result === 'string') {
            showModal('Error', result, 'OK');
            return;
        }
        if (editVmState !== draft) return;
        if (result === false) {
            document.getElementById('edit-hdd-size').value = draft.initial.hddGb;
            updateEditVmModal();
            return;
        }
    }
    if (memoryChanged) {
        for (const edit of edits) {
            var saved = await submitVmEdit(draft.id, edit, true);
            if (typeof saved === 'string') {
                showModal('Error', saved, 'OK');
                return;
            }
            if (editVmState !== draft) return;
        }
        closeEditVmModal();
    } else {
        closeEditVmModal();
        for (const edit of edits) submitVmEdit(draft.id, edit);
    }
}

document.getElementById('edit-vm-overlay').addEventListener('input', updateEditVmModal);
document.getElementById('edit-vm-overlay').addEventListener('change', updateEditVmModal);
document.getElementById('edit-net-adapter').addEventListener('change', function() {
    if (editVmState) editVmState.netAdapter = this.value;
});
document.getElementById('edit-ram-size').addEventListener('change', function() {
    if (Number.isInteger(this.valueAsNumber)) this.value = alignRamMb(this.valueAsNumber);
    updateEditVmModal();
});

['edit-vm-overlay', 'snapshot-overlay'].forEach(function(id) {
    var backdropPress = false;
    var overlay = document.getElementById(id);
    overlay.addEventListener('mousedown', function(e) { backdropPress = e.target === overlay; });
    overlay.addEventListener('click', function(e) {
        if (backdropPress && e.target === overlay) {
            if (id === 'edit-vm-overlay') closeEditVmModal();
            else closeSnapshotModal();
        }
        backdropPress = false;
    });
});

/* ---- Force Stop VM ---- */

function onStopVm(idx) {
    var vm = vms[idx];
    if (!vm) return;
    if (vm.isTemplate) {
        showModal(
            'Cancel Template Build',
            'Stopping a template build will delete the incomplete template "' + vm.name + '".\n\nAre you sure?',
            'Stop & Delete'
        ).then(function(confirmed) {
            if (confirmed) {
                sendCmd('deleteTemplate', { templateId: vm.id });
            }
        });
    } else {
        sendCmd('stopVm', { vmId: vm.id, checkOnly: true });
    }
}

async function onStopCheck(msg) {
    var vm = vms[vmIndexById(msg.vmId)];
    if (!vm || !vm.running || pendingConfirm) return;
    var required = msg.transfersPending || msg.usbStorage;
    if (msg.force && !required && localStorage.getItem('suppress_force_stop_warn') === '1') {
        sendCmd('stopVm', { vmId: vm.id });
        return;
    }
    var action = msg.force ? 'Force Stop' : 'Shut Down';
    var warnings = msg.warning ? [msg.warning] : [];
    if (msg.force) warnings.push('Force Stop immediately powers off the VM and can corrupt its data.');
    var decision = showModal(action + ' "' + vm.name + '"?', warnings.join('\n\n'), action);
    var cb = document.getElementById('modal-dont-show');
    if (cb) { cb.checked = false; cb.parentElement.style.display = required ? 'none' : ''; }
    document.getElementById('modal-cancel-btn').focus();
    var confirmed = await decision;
    if (cb) cb.parentElement.style.display = 'none';
    if (!confirmed) return;
    if (!required && cb && cb.checked) localStorage.setItem('suppress_force_stop_warn', '1');
    sendCmd(msg.force ? 'stopVm' : 'shutdownVm', {
        vmId: vm.id, fileTransfersConfirmed: msg.transfersPending, usbStorageConfirmed: msg.usbStorage
    });
}

/* ---- Delete VM ---- */

function onDeleteVm(idx) {
    var vm = vms[idx];
    if (!vm) return;
    if (vm.isTemplate) { onStopVm(idx); return; }
    showModal(
        'Confirm Delete',
        'Are you sure you want to delete VM "' + vm.name + '"?\n\nThis will permanently delete all disk data and snapshots.',
        'Delete'
    ).then(function(confirmed) {
        if (confirmed) {
            sendCmd('deleteVm', { vmId: vm.id });
        }
    });
}

/* ---- Snapshots ---- */

/* Parse select value string into {snapIndex, branchIndex} */
function parseSnapValue(val) {
    if (!val || val === 'current') return {snapIndex: -1, branchIndex: -1};
    if (val === 'base') return {snapIndex: -2, branchIndex: -1};
    if (val.substring(0, 5) === 'base-') return {snapIndex: -2, branchIndex: parseInt(val.substring(5))};
    var parts = val.split('-');
    if (parts.length === 1) return {snapIndex: parseInt(parts[0]), branchIndex: -1};
    return {snapIndex: parseInt(parts[0]), branchIndex: parseInt(parts[1])};
}

function snapshotTreeSignature(vm) {
    return JSON.stringify([vm.hasSnapshots, vm.baseBranches || [], vm.snapshots || []]);
}

function snapshotSelection(vm, value) {
    var p = value === 'current' ? { snapIndex: vm.snapCurrent, branchIndex: vm.snapCurrentBranch } : parseSnapValue(value);
    var snap = p.snapIndex >= 0 && (vm.snapshots || [])[p.snapIndex];
    var branches = snap ? snap.branches || [] : vm.baseBranches || [];
    var branch = p.branchIndex >= 0 && branches[p.branchIndex];
    return { snapIndex: p.snapIndex, branchIndex: p.branchIndex, snapshot: snap, branch: branch };
}

function snapshotRowValue(vm, value) {
    var p = snapshotSelection(vm, value);
    if (p.branch) return (p.snapIndex === -2 ? 'base-' : p.snapIndex + '-') + p.branchIndex;
    if (p.snapshot) return String(p.snapIndex);
    return 'base';
}

function snapshotPath(vm, value) {
    var p = snapshotSelection(vm, value);
    var path = 'Base';
    if (p.snapshot) path += ' \u2192 ' + p.snapshot.name;
    if (p.branch) path += ' \u2192 ' + (p.branch.name || 'branch ' + (p.branchIndex + 1));
    if (value !== 'current' && p.branchIndex < 0) path += ' [new branch]';
    return path;
}

function makeSnapshotButton(id, label) {
    var button = document.createElement('button');
    button.className = 'snap-open';
    button.dataset.vmAction = 'snapshots';
    button.dataset.menuLabel = 'Snapshots';
    button.textContent = label;
    button.title = 'Snapshots — ' + button.textContent;
    button.setAttribute('aria-haspopup', 'dialog');
    button.onclick = function(e) { e.stopPropagation(); openSnapshotModal(vmIndexById(id)); };
    button.prepend(vmIcon('branch'));
    return button;
}

function openSnapshotModal(idx) {
    var vm = vms[idx];
    if (!vm || hostBridge.isMac) return;
    var value = selectedSnap.get(vm.id) || 'current';
    snapshotModal = {
        id: vm.id, name: vm.name,
        currentRow: snapshotRowValue(vm, value),
        currentPath: snapshotPath(vm, value),
        selectedValue: null,
        treeSignature: snapshotTreeSignature(vm),
        previousFocus: rowCache[vm.id].querySelector('.snap-open'),
        signature: null
    };
    document.getElementById('snapshot-title').textContent = 'Snapshots — ' + vm.name;
    document.getElementById('snapshot-warn').textContent = '';
    renderSnapshotModal();
    document.getElementById('snapshot-overlay').classList.add('active');
    var choice = document.querySelector('#snapshot-tree [aria-pressed="true"]:not(:disabled)');
    (choice || document.querySelector('#snapshot-overlay .modal-buttons button:last-child')).focus();
}

function closeSnapshotModal() {
    document.getElementById('snapshot-overlay').classList.remove('active');
    restoreVmModalFocus(snapshotModal, '.snap-open');
    snapshotModal = null;
}

function renderSnapshotModal() {
    if (!snapshotModal) return;
    var vm = vms[vmIndexById(snapshotModal.id)];
    if (!vm) { closeSnapshotModal(); return; }
    document.getElementById("snapshot-title").textContent = "Snapshots — " + vm.name;
    var value = selectedSnap.get(vm.id) || 'current';
    var disabled = !!(vm.running || vm.buildingVhdx);
    var treeSignature = snapshotTreeSignature(vm);
    if (treeSignature !== snapshotModal.treeSignature) {
        snapshotModal.currentRow = snapshotRowValue(vm, value);
        snapshotModal.currentPath = snapshotPath(vm, value);
        snapshotModal.selectedValue = null;
        snapshotModal.treeSignature = treeSignature;
    }
    var signature = [treeSignature, vm.snapCurrent, vm.snapCurrentBranch, value, snapshotModal.selectedValue, disabled].join('|');
    if (signature === snapshotModal.signature) return;
    snapshotModal.signature = signature;
    var tree = document.getElementById('snapshot-tree');
    var focusedValue = tree.contains(document.activeElement) ? document.activeElement.value : null;
    tree.textContent = '';
    var list = document.createElement('ul');
    tree.appendChild(list);
    var p = snapshotSelection(vm, value);
    var currentRow = snapshotModal.currentRow;
    var selectedRow = snapshotRowValue(vm, value);
    document.getElementById('snapshot-current').textContent = 'Current: ' + snapshotModal.currentPath;
    document.getElementById('snapshot-help').textContent = disabled
        ? 'Stop the VM to select a different disk or manage snapshots.'
        : !vm.hasSnapshots ? 'No snapshots. This VM uses its original disk.'
        : value === 'current' ? 'The next start resumes the current disk. A frozen disk will start in a new branch.'
        : p.branch ? 'The next start resumes this branch.'
        : 'The next start creates a new branch from this disk.';

    function addChoice(parent, val, name, meta) {
        var item = document.createElement('li');
        var choice = document.createElement('button');
        choice.type = 'button';
        choice.className = 'snapshot-choice';
        choice.value = val;
        choice.setAttribute('aria-pressed', String(selectedRow === val));
        choice.disabled = disabled;
        choice.onclick = function() {
            snapshotModal.selectedValue = val;
            selectedSnap.set(vm.id, vm.hasSnapshots ? val : 'current');
            document.getElementById('snapshot-warn').textContent = '';
            renderMachines();
        };
        var text = document.createElement('span');
        text.className = 'snapshot-name';
        text.textContent = name + (currentRow === val ? ' (current)' : '') +
            (snapshotModal.selectedValue === val ? ' (selected)' : '');
        choice.appendChild(text);
        if (meta) {
            var info = document.createElement('span');
            info.className = 'snapshot-meta';
            info.textContent = meta;
            choice.appendChild(info);
        }
        item.appendChild(choice);
        parent.appendChild(item);
        return item;
    }
    function addBranches(parent, branches, prefix) {
        branches.forEach(function(branch, b) {
            var meta = branch.date ? 'Modified ' + branch.date : '';
            if (branch.sizeGb) meta += (meta ? ' · ' : '') + branch.sizeGb + ' GB including parent disks';
            addChoice(parent, prefix + b, branch.name || 'branch ' + (b + 1), meta);
        });
    }
    var base = addChoice(list, 'base', 'Base', vm.hasSnapshots ? 'New branch on start' : 'Original disk');
    if (vm.hasSnapshots) {
        var children = document.createElement('ul');
        base.appendChild(children);
        addBranches(children, vm.baseBranches || [], 'base-');
        (vm.snapshots || []).forEach(function(snap, i) {
            var item = addChoice(children, String(i), snap.name,
                (snap.date ? 'Created ' + snap.date + ' · ' : '') + 'New branch on start');
            var branches = document.createElement('ul');
            item.appendChild(branches);
            addBranches(branches, snap.branches || [], i + '-');
        });
    }
    if (focusedValue !== null && !disabled) {
        var focusChoice = Array.from(tree.querySelectorAll('.snapshot-choice')).find(function(choice) { return choice.value === focusedValue; });
        (focusChoice || tree.querySelector('[aria-pressed="true"]')).focus();
    }
    var editable = !!(p.snapshot || p.branch);
    document.getElementById('btn-snapshot-create').disabled = disabled;
    document.getElementById('btn-snapshot-rename').disabled = disabled || !editable;
    document.getElementById('btn-snapshot-delete').disabled = disabled || !editable;
}

function snapshotActionContext() {
    if (!snapshotModal) return null;
    var vm = vms[vmIndexById(snapshotModal.id)];
    if (!vm || vm.running || vm.buildingVhdx) return null;
    return { modal: snapshotModal, id: vm.id, name: vm.name, value: selectedSnap.get(vm.id) || 'current',
        tree: snapshotTreeSignature(vm), vm: vm };
}

function snapshotActionIndex(context) {
    if (snapshotModal !== context.modal) return -1;
    var idx = vmIndexById(context.id);
    var vm = vms[idx];
    if (!vm || vm.running || vm.buildingVhdx) return -1;
    if (context.tree !== snapshotTreeSignature(vm)) {
        document.getElementById('snapshot-warn').textContent = 'Snapshots changed. Select the disk again.';
        return -1;
    }
    return idx;
}

function takeSnapshot() {
    var context = snapshotActionContext();
    if (!context) return;
    showModal('New Snapshot', 'Create a new snapshot of the base disk. Snapshots are frozen points in time that you can create independent branches from.', 'Create', {
        confirmClass: 'primary',
        input: { label: 'Snapshot name:', value: 'Snapshot ' + ((context.vm.snapshots || []).length + 1) }
    }).then(function(result) {
        if (result === false) return;
        var idx = snapshotActionIndex(context);
        if (idx >= 0) sendCmd('snapTake', { vmId: vms[idx].id, name: result });
    });
}

function renameSnapshot() {
    var context = snapshotActionContext();
    if (!context) return;
    var p = snapshotSelection(context.vm, context.value);
    var target = p.branch || p.snapshot;
    if (!target) return;
    showModal('Rename', 'Enter a new name:', 'Rename', {
        confirmClass: 'primary',
        input: { label: 'Name:', value: target.name || '' }
    }).then(function(result) {
        if (result === false || result === target.name) return;
        var idx = snapshotActionIndex(context);
        if (idx < 0) return;
        var cmd = { vmId: vms[idx].id, snapIndex: p.snapIndex, name: result };
        if (p.branchIndex >= 0) cmd.branchIndex = p.branchIndex;
        sendCmd('snapRename', cmd);
    });
}

function deleteSnapshot() {
    var context = snapshotActionContext();
    if (!context) return;
    var p = snapshotSelection(context.vm, context.value);
    var target = p.branch || p.snapshot;
    if (!target) return;
    showModal(p.branch ? 'Delete Branch' : 'Delete Snapshot',
        p.branch ? 'Delete branch "' + (target.name || '') + '"? Its parent disk will be kept.'
            : 'Delete snapshot "' + target.name + '" and all its branches?', 'Delete'
    ).then(function(confirmed) {
        if (!confirmed) return;
        var idx = snapshotActionIndex(context);
        if (idx < 0) return;
        selectedSnap.delete(context.id);
        if (p.branch) sendCmd('snapDeleteBranch', { vmId: vms[idx].id, snapIndex: p.snapIndex, branchIndex: p.branchIndex });
        else sendCmd('snapDelete', { vmId: vms[idx].id, snapIndex: p.snapIndex });
    });
}

function onStartVm(idx) {
    var vm = vms[idx];
    if (!canStartVm(vm) || (gridMode && vm.isTemplate)) return;
    if (expandedVm) {
        expandedVm = null;
        renderMachines();
    }
    var id = vm.id;
    var p = parseSnapValue(selectedSnap.get(id) || 'current');
    if ((p.snapIndex >= 0 || p.snapIndex === -2) && p.branchIndex < 0) {
        var tree = snapshotTreeSignature(vm);
        var parentName = p.snapIndex === -2 ? 'Base' : vm.snapshots[p.snapIndex].name;
        var now = new Date();
        var pad = function(n) { return n < 10 ? '0' + n : '' + n; };
        var defaultName = now.getFullYear() + '-' + pad(now.getMonth()+1) + '-' + pad(now.getDate()) + ' ' + pad(now.getHours()) + ':' + pad(now.getMinutes()) + ':' + pad(now.getSeconds());
        return showModal(startingSelection ? 'New Branch for ' + vm.name : 'New Branch', 'A new branch will be created from ' + parentName + '. Branches are independent working copies \u2014 changes in one branch don\u2019t affect others or modify the base snapshot.', 'Boot', {
            confirmClass: 'primary', input: { label: 'Branch name:', value: defaultName }
        }).then(function(result) {
            if (result === false) return;
            var currentIdx = vmIndexById(id);
            var current = vms[currentIdx];
            if (!canStartVm(current)) return;
            if (tree !== snapshotTreeSignature(current)) {
                return showModal('Snapshots Changed', 'Select the disk again before starting the VM.', 'OK', { confirmClass: 'primary' });
            }
            selectedSnap.delete(id);
            sendCmd('startVm', { vmId: current.id, snapIndex: p.snapIndex, branchIndex: p.branchIndex, branchName: result });
        });
    } else {
        sendCmd('startVm', { vmId: vms[idx].id, snapIndex: p.snapIndex, branchIndex: p.branchIndex });
    }
}

/* ---- Prerequisite check ---- */

function onPrereqRequired() {
    document.getElementById('prereq-message').innerHTML =
        'App Sandbox requires the <strong>Virtual Machine Platform</strong> Windows feature to create and run VMs. This feature is not currently enabled.';
    document.getElementById('prereq-buttons').innerHTML =
        '<button onclick="document.getElementById(\'prereq-overlay\').classList.remove(\'active\')">Cancel</button>' +
        '<button class="primary" onclick="enableFeature()">Enable</button>';
    document.getElementById('prereq-buttons').style.display = '';
    document.getElementById('prereq-overlay').classList.add('active');
}

function onPrereqReboot() {
    document.getElementById('prereq-message').innerHTML =
        '<strong>Virtual Machine Platform</strong> has been enabled but a reboot is required before VMs can be created or started.';
    document.getElementById('prereq-buttons').innerHTML =
        '<button onclick="document.getElementById(\'prereq-overlay\').classList.remove(\'active\')">Later</button>' +
        '<button class="primary" onclick="sendCmd(\'enableFeatureReboot\')">Reboot Now</button>';
    document.getElementById('prereq-buttons').style.display = '';
    document.getElementById('prereq-overlay').classList.add('active');
}

function enableFeature() {
    document.getElementById('prereq-message').innerHTML =
        'Enabling <strong>Virtual Machine Platform</strong>. This may take a minute...' +
        '<div class="prereq-progress"><div class="prereq-progress-bar" id="prereq-bar"></div></div>' +
        '<div class="prereq-pct" id="prereq-pct">0%</div>';
    document.getElementById('prereq-buttons').style.display = 'none';
    sendCmd('enableFeature');
}

function onPrereqProgress(msg) {
    var bar = document.getElementById('prereq-bar');
    var pctEl = document.getElementById('prereq-pct');
    if (bar) bar.style.width = msg.pct + '%';
    if (pctEl) pctEl.textContent = msg.pct + '%';
}

function onPrereqResult(msg) {
    if (msg.ok && !msg.reboot) {
        document.getElementById('prereq-overlay').classList.remove('active');
    } else if (msg.ok && msg.reboot) {
        document.getElementById('prereq-message').innerHTML =
            '<strong>Virtual Machine Platform</strong> has been enabled. A reboot is required for the change to take effect.';
        document.getElementById('prereq-buttons').innerHTML =
            '<button onclick="document.getElementById(\'prereq-overlay\').classList.remove(\'active\')">Later</button>' +
            '<button class="primary" onclick="sendCmd(\'enableFeatureReboot\')">Reboot Now</button>';
        document.getElementById('prereq-buttons').style.display = '';
    } else {
        document.getElementById('prereq-message').innerHTML =
            'Failed to enable <strong>Virtual Machine Platform</strong>.<br><br>' +
            'Try enabling it manually:<br>' +
            'Settings &gt; System &gt; Optional Features &gt; More Windows Features &gt; Virtual Machine Platform';
        document.getElementById('prereq-buttons').innerHTML =
            '<button onclick="document.getElementById(\'prereq-overlay\').classList.remove(\'active\')">Close</button>';
        document.getElementById('prereq-buttons').style.display = '';
    }
}

/* ---- Modal ---- */

function showModal(title, message, confirmText, opts) {
    var previousFocus = document.activeElement;
    document.getElementById('modal-title').textContent = title;
    document.getElementById('modal-message').textContent = message;
    document.getElementById('modal-cancel-btn').textContent = (opts && opts.cancelText) || 'Cancel';
    var confirmBtn = document.getElementById('modal-confirm-btn');
    confirmBtn.textContent = confirmText || 'Confirm';
    confirmBtn.className = (opts && opts.confirmClass) || 'danger';
    var cb = document.getElementById('modal-dont-show');
    if (cb) cb.parentElement.style.display = 'none';
    var inputRow = document.getElementById('modal-input-row');
    var inputEl = document.getElementById('modal-input');
    if (opts && opts.input) {
        inputRow.style.display = 'block';
        inputEl.value = opts.input.value || '';
        if (opts.input.label) document.getElementById('modal-input-label').textContent = opts.input.label;
        inputEl.onkeydown = function(e) { if (e.key === 'Enter') modalResolve(true); };
        inputEl.oninput = function() {
            /* Strip characters that would break the INI-style .dat file */
            var clean = inputEl.value.replace(/[\n\r\t\[\]\\]/g, '');
            if (clean !== inputEl.value) inputEl.value = clean;
        };
        inputEl.maxLength = 127;
        setTimeout(function() { inputEl.select(); inputEl.focus(); }, 50);
    } else {
        inputRow.style.display = 'none';
    }
    document.getElementById('modal-overlay').classList.add('active');
    if (!(opts && opts.input)) confirmBtn.focus();

    return new Promise(function(resolve) {
        pendingConfirm = {
            resolve: resolve, hasInput: !!(opts && opts.input), previousFocus: previousFocus,
            action: opts && opts.action, progressText: opts && opts.progressText
        };
    });
}

async function modalResolve(result) {
    if (pendingConfirm && pendingConfirm.working) return;
    var progress = document.getElementById('modal-progress');
    var cancelBtn = document.getElementById('modal-cancel-btn');
    var confirmBtn = document.getElementById('modal-confirm-btn');
    if (result === true && pendingConfirm && pendingConfirm.action) {
        pendingConfirm.working = true;
        cancelBtn.disabled = true;
        confirmBtn.disabled = true;
        document.getElementById('modal-progress-text').textContent = pendingConfirm.progressText;
        progress.hidden = false;
        progress.focus();
        result = await pendingConfirm.action();
    }
    document.getElementById('modal-overlay').classList.remove('active');
    progress.hidden = true;
    cancelBtn.disabled = false;
    cancelBtn.textContent = 'Cancel';
    confirmBtn.disabled = false;
    if (pendingConfirm) {
        if (pendingConfirm.previousFocus && pendingConfirm.previousFocus.isConnected) {
            pendingConfirm.previousFocus.focus();
        } else if (snapshotModal) {
            document.querySelector('#snapshot-overlay .modal-buttons button:last-child').focus();
        } else if (editVmState) {
            document.getElementById('btn-save-edit-vm').focus();
        }
        if (result && pendingConfirm.hasInput) {
            pendingConfirm.resolve(document.getElementById('modal-input').value);
        } else {
            pendingConfirm.resolve(result);
        }
        pendingConfirm = null;
    }
}

/* ---- Minimum size reporting ---- */

const fittedDialogs = ':is(#mcp-overlay, #create-vm-overlay, #edit-vm-overlay)';
let lastDialogHeight = 0;
const dialogSizer = new ResizeObserver(() => {
    const dialog = document.querySelector(fittedDialogs + '.active .modal');
    const body = dialog?.querySelector('.modal-form-body');
    const height = dialog ? dialog.offsetHeight + body.scrollHeight - body.clientHeight + 34 : 0;
    if (height === lastDialogHeight) return;
    lastDialogHeight = height;
    sendCmd('setMinSize', {dialogHeight: height});
});
document.querySelectorAll(fittedDialogs + ' .modal-form-body > *').forEach(el => dialogSizer.observe(el));

function reportMinSize() {
    if (gridMode) return;
    const header = document.querySelector('.library-bar').offsetHeight +
        document.querySelector('.vm-columns').offsetHeight + (hostBridge.isMac ? 8 : 0);
    const tenth = grid.childElementCount > 10 && grid.children[9];
    let height = header + (tenth ? tenth.offsetTop + tenth.offsetHeight : grid.offsetHeight);
    let maxHeight = tenth ? header + grid.offsetHeight : 0;
    if (hostBridge.isWebView2) {
        if (!grid.childElementCount) height = 240;
        if (gridLaunch.matches(':popover-open')) height = Math.max(height, 240);
        if (document.querySelector('.modal-overlay.active:not(' + fittedDialogs + ')')) {
            height = Math.max(height, 460);
            maxHeight = 0;
        }
    }
    if (height === lastRowsHeight && maxHeight === lastMaxRowsHeight) return;
    lastRowsHeight = height;
    lastMaxRowsHeight = maxHeight;
    sendCmd('setMinSize', {rowsHeight: height, maxRowsHeight: maxHeight});
}

/* ---- Init ---- */
/* Signal to C that the UI is ready */
sendCmd('uiReady');

/* Report min size once layout is complete (covers case with no VMs) */
setTimeout(function() {
    if (!minSizeReported) {
        minSizeReported = true;
        reportMinSize();
    }
}, 300);
