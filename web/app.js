/* App Sandbox - WebView2 Frontend */
'use strict';

/* ---- State ---- */
let vms = [];
let selectedVm = -1;
let selectedSnap = new Map();
let editVmState = null;
let vmEditRequestId = 0;
let pendingVmEdit = null;
let snapshotModal = null;
let usbDialog = null;
let pendingConfirm = null; /* {resolve} */
let minSizeReported = false;
let lastHostInfo = null;
let diskSpaceInfo = null;
let diskSpaceRequestId = 0;
let diskSpaceTimer = null;
let diskSpacePending = false;
let diskDirectoryBeforeEdit = null;
let rowCache = {};
let rowSigCache = {};
let vmContextTarget = null;

/* ---- Collapsible sections ---- */
function toggleSection(id) {
    var section = document.getElementById(id);
    var collapsed = section.classList.toggle('collapsed');
    localStorage.setItem('collapse_' + id, collapsed ? '1' : '0');
}
(function restoreCollapse() {
    var defaults = { 'log-section': '1' };
    Object.keys(defaults).forEach(function(id) {
        var val = localStorage.getItem('collapse_' + id);
        if (val === null) val = defaults[id];
        if (val === '1') document.getElementById(id).classList.add('collapsed');
    });
})();

const netNames = ['None', 'NAT', 'External', 'Internal'];
const metalGpuId = 'appsandbox-metal';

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
    var hide = document.querySelectorAll('.win-only, .windows-host-only, .needs-linux-version');
    for (var i = 0; i < hide.length; i++) hide[i].style.display = 'none';
}

if (!hostBridge.isMac) {
    var macOsOption = document.querySelector('#os-type option[value="macos27"]');
    if (macOsOption) macOsOption.remove();
}

function applyOsTypeUI() {
    var modal = document.getElementById('create-vm-overlay');
    var osType = document.getElementById('os-type').value;
    var isWindows = osType === 'windows11';
    var isLinux = osType === 'ubuntu2604lts';
    var selected = currentTemplates.find(function(t) { return t.name === document.getElementById('template-select').value; });
    if (selected && selected.osType !== osType) selectTemplate('', templateDefaultLabel());
    modal.querySelectorAll('.templates-supported').forEach(function(el) {
        el.style.display = (isWindows || osType === 'macos27') ? '' : 'none';
    });
    populateTemplates(currentTemplates);
    updateDiskMinimum();
    var winOnly = modal.querySelectorAll('.win-only');
    var needsIso = modal.querySelectorAll('.needs-iso');
    var needsWindows = modal.querySelectorAll('.needs-windows');
    var needsLinuxVersion = modal.querySelectorAll('.needs-linux-version');
    /* .win-only = template/snapshot features that exist only on a Windows *host*;
       never shown on a Mac host, even for a Windows guest. */
    for (var i = 0; i < winOnly.length; i++)
        winOnly[i].style.display = (!hostBridge.isMac && isWindows) ? '' : 'none';
    /* .needs-windows = Windows-*guest* options (Test Mode); shown for a Windows
       guest on EITHER host (a Windows-on-Mac VM uses it too), hidden otherwise. */
    for (var w = 0; w < needsWindows.length; w++) needsWindows[w].style.display = isWindows ? '' : 'none';
    /* ISO picker shows for both Windows and Linux now. */
    for (var j = 0; j < needsIso.length; j++) needsIso[j].style.display = (isWindows || isLinux) ? '' : 'none';
    document.getElementById('macos-image-source').style.display = osType === 'macos27' ? '' : 'none';
    /* Linux distribution dropdown is dormant — kept in the DOM but always
       hidden so the cloud-image code path can be revived without
       re-adding the markup. */
    for (var k = 0; k < needsLinuxVersion.length; k++) needsLinuxVersion[k].style.display = 'none';
    /* Swap the default VM name between OS conventions, but only when the
       field still holds the *other* OS's untouched default — never clobber a
       name the user typed. Linux hostnames must be lowercase. */
    var nameEl = document.getElementById('vm-name');
    if (isLinux && nameEl.value === 'MyAppSandbox') nameEl.value = 'myappsandbox';
    else if (!isLinux && nameEl.value === 'myappsandbox') nameEl.value = 'MyAppSandbox';
    revalidateVmName();
    revalidateUsername();
    revalidatePassword();
    updateMacCreateGpu();
    updateCreateButtons();
}

/* Unified dispatch. Native code on either platform calls
 * window.onHostMessage(obj) with an already-parsed object. WebView2 also
 * delivers messages through chrome.webview.addEventListener('message'),
 * which we route into the same handler so both paths end up in one place. */
window.onHostMessage = function(msg) {
    if (!msg || typeof msg !== 'object') return;
    switch (msg.type) {
        case 'fullState':     onFullState(msg); break;
        case 'vmListChanged': updateVmList(msg.vms); renderVmTable(); updateHostInfo(msg.hostInfo); revalidateVmName(); break;
        case 'vmStateChanged': onVmStateChanged(msg); break;
        case 'snapListChanged': break;
        case 'log':           appendLog(msg.message); break;
        case 'hostInfo':      updateHostInfo(msg); break;
        case 'browseResult':  onBrowseResult(msg.path); break;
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
        case 'forceStopCheck': onForceStopCheck(msg); break;
        case 'vmContextAction': invokeVmContextAction(msg.vmId, msg.menuAction); break;
        case 'physicalDisks': renderUsb(msg); break;
        case 'adapters':      populateAdapters(msg); break;
        case 'templates':     populateTemplates(msg.templates); break;
        case 'alert':
            if (pendingConfirm && pendingConfirm.working) appendLog(msg.message);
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

function onFullState(msg) {
    updateVmList(msg.vms || []);
    renderVmTable();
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
    renderVmTable();
    if (msg.hostInfo) updateHostInfo(msg.hostInfo);
}

/* ---- Host info ---- */

function updateHostInfo(info) {
    if (!info) return;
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
    var isWindows = document.getElementById('os-type').value === 'windows11';
    var isLinux = document.getElementById('os-type').value === 'ubuntu2604lts';
    var select = document.getElementById('gpu-mode');
    select.options[0].hidden = isWindows;
    select.options[0].disabled = isWindows;
    select.options[1].textContent = isWindows ? 'Software (WARP)' : isLinux ? 'Software' : 'Default GPU';
    var metal = select.querySelector('option[value="gpu:' + metalGpuId + '"]');
    if (metal) metal.disabled = metal.hidden = !(isWindows || isLinux);
    if ((isWindows && select.value === '0') || (metal && metal.disabled && select.value === metal.value))
        select.value = '1';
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

document.getElementById('gpu-mode').addEventListener('change', updateMacCreateGpu);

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
var selectedTemplateId = null;

function templatesForSelectedOS() {
    var osType = document.getElementById('os-type').value;
    return currentTemplates.filter(function(t) { return t.osType === osType; });
}

function templateDefaultLabel() {
    var n = templatesForSelectedOS().length;
    if (n === 0) return '(None)';
    return '(' + n + ' template' + (n === 1 ? '' : 's') + ' available)';
}

function populateTemplates(templates) {
    currentTemplates = templates || [];
    var list = document.getElementById('template-dropdown-list');
    var hidden = document.getElementById('template-select');
    list.innerHTML = '';

    /* Default (None) item — always shows "None" inside the list */
    var noneItem = document.createElement('div');
    noneItem.className = 'template-dropdown-item';
    noneItem.innerHTML = '<span class="tpl-name">(None)</span>';
    noneItem.addEventListener('click', function() { selectTemplate('', templateDefaultLabel()); });
    list.appendChild(noneItem);

    templatesForSelectedOS().forEach(function(t) {
        var item = document.createElement('div');
        item.className = 'template-dropdown-item';

        var nameSpan = document.createElement('span');
        nameSpan.className = 'tpl-name';
        nameSpan.textContent = t.name + ' [' + (t.osName || t.osType) + ']';
        item.appendChild(nameSpan);

        var delBtn = document.createElement('span');
        delBtn.className = 'tpl-delete';
        delBtn.textContent = '\uD83D\uDDD1\uFE0F';
        delBtn.title = 'Delete template';
        delBtn.addEventListener('click', function(e) {
            e.stopPropagation();
            closeTemplateDropdown();
            onDeleteTemplate(t.name, t.id);
        });
        item.appendChild(delBtn);

        item.addEventListener('click', function() {
            selectTemplate(t.name, t.name + ' [' + (t.osName || t.osType) + ']');
        });
        list.appendChild(item);
    });

    /* If the currently selected template was deleted, reset */
    if (hidden.value !== '') {
        var found = currentTemplates.some(function(t) {
            return selectedTemplateId ? t.id === selectedTemplateId : t.name === hidden.value;
        });
        if (!found) selectTemplate('', templateDefaultLabel());
    } else {
        /* No template selected — update default label in case count changed */
        document.getElementById('template-dropdown-selected').textContent = templateDefaultLabel();
    }
    revalidateVmName();
}

function selectTemplate(value, label) {
    document.getElementById('template-select').value = value;
    document.getElementById('template-dropdown-selected').textContent = label;
    closeTemplateDropdown();
    if (value !== '') {
        document.getElementById('image-path').value = '';
    }
    var template = currentTemplates.find(function(t) { return t.name === value; });
    selectedTemplateId = template ? template.id || null : null;
    updateDiskMinimum();
    updateMacCreateGpu();
    updateCreateButtons();
}

function updateDiskMinimum() {
    var minimum = document.getElementById('os-type').value === 'ubuntu2604lts' ? 40 : 64;
    var template = currentTemplates.find(function(t) { return t.id === selectedTemplateId; });
    if (template && template.hddGb) minimum = Math.max(minimum, template.hddGb);
    var disk = document.getElementById('hdd-size');
    if (Number(disk.value) === Number(disk.min)) disk.value = minimum;
    disk.min = minimum;
    if (template) disk.value = Math.max(Number(disk.value), minimum);
}

function closeTemplateDropdown() {
    document.getElementById('template-dropdown').classList.remove('open');
}

document.getElementById('template-dropdown-selected').addEventListener('click', function() {
    document.getElementById('template-dropdown').classList.toggle('open');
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
    if (path) {
        document.getElementById('image-path').value = path;
        selectTemplate('', templateDefaultLabel());
        updateCreateButtons();
    }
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

function createValidationError(isTemplate) {
    var osType = document.getElementById('os-type').value;
    if (hostBridge.isMac && selectedGpu('gpu-mode').gpuId === metalGpuId) {
        if (isTemplate) return 'Select Software (WARP) to build a template.';
        var memoryError = metalMemoryError('');
        if (memoryError) return memoryError;
    }
    if (isTemplate && osType !== 'windows11' && osType !== 'macos27')
        return 'Templates require a Windows or macOS guest.';
    if (isTemplate && document.getElementById('template-select').value)
        return 'Select an OS image to build a new template.';
    var error = validateVmName(document.getElementById('vm-name').value.trim()) ||
        validateDiskDirectory(document.getElementById('disk-directory').value.trim()) ||
        validateUsername(document.getElementById('admin-user').value.trim(), isTemplate) ||
        validatePassword(document.getElementById('admin-pass').value);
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

    var hasImage = document.getElementById('image-path').value.trim() !== '';
    var hasTemplate = (osType === 'windows11' || osType === 'macos27') &&
        document.getElementById('template-select').value !== '';
    if (osType !== 'macos27' && !hasImage && (isTemplate || !hasTemplate))
        return 'Select an OS image or an available template.';
    return null;
}

function updateCreateButtons() {
    document.getElementById('btn-create').disabled = !!createValidationError(false);
    document.getElementById('btn-create-template').disabled = !!createValidationError(true);
}

/* Wire up change events */
document.getElementById('create-vm-overlay').addEventListener('input', updateCreateButtons);
document.getElementById('create-vm-overlay').addEventListener('change', updateCreateButtons);
document.getElementById('image-path').addEventListener('input', function() {
    if (this.value.trim() !== '') {
        selectTemplate('', templateDefaultLabel());
    }
    updateCreateButtons();
});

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

function gatherConfig() {
    var osType = document.getElementById('os-type').value;
    var gpu = selectedGpu('gpu-mode');
    /* Same ISO-picker path for Windows and Linux. The cloud-image
       Linux-version dropdown is dormant (see applyOsTypeUI). */
    var imagePath = osType === 'macos27' ? undefined : document.getElementById('image-path').value.trim();
    return {
        name:        document.getElementById('vm-name').value.trim(),
        osType:      osType,
        imagePath:   imagePath,
        diskDirectory: document.getElementById('disk-directory').value.trim() ===
            (lastHostInfo && lastHostInfo.defaultDiskDirectory) ? '' :
            document.getElementById('disk-directory').value.trim(),
        templateName: selectedTemplateId ? undefined : document.getElementById('template-select').value,
        templateId: selectedTemplateId || undefined,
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
        sshDeployKey: document.getElementById('ssh-deploy-key').checked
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

function clearCreateForm() {
    document.getElementById('image-path').value = '';
    selectTemplate('', templateDefaultLabel());
    updateCreateButtons();
}

/* VM name / hostname validation. Per-guest-OS rules, keyed off the
   selected OS Type (on a macOS host the dropdown is locked to 'macOS',
   so osType is an accurate guest discriminator on all hosts). */
function validateVmName(name) {
    if (!name) return 'VM name is required.';
    var osSelect = document.getElementById('os-type');
    var osType = osSelect ? osSelect.value : 'windows11';
    if (osType === 'macos27') {
        if (name.length > 63) return 'VM name cannot exceed 63 characters (macOS LocalHostName limit).';
    } else if (osType === 'ubuntu2604lts') {
        if (name.length > 63) return 'VM name cannot exceed 63 characters (Ubuntu hostname limit).';
        if (/[A-Z]/.test(name)) return 'Ubuntu hostname must be lowercase.';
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
    var osSelect = document.getElementById('os-type');
    var osType = osSelect ? osSelect.value : 'windows11';
    if (osType === 'ubuntu2604lts') {
        /* Ubuntu 26.04's installer grammar and reserved-usernames list.
           https://github.com/canonical/subiquity/tree/26.04 */
        if (name.length > 32) return 'Username cannot exceed 32 characters (Ubuntu limit).';
        if (!/^[a-z_][a-z0-9_-]*$/.test(name))
            return 'Ubuntu username: lowercase letters, digits, _ and - only; start with a letter or _.';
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
    var osSelect = document.getElementById('os-type');
    var osType = osSelect ? osSelect.value : 'windows11';
    if (osType === 'ubuntu2604lts') {
        if (Array.from(pass).length < 6)
            return 'Password must be at least 6 characters (Ubuntu minimum).';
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
    sendCmd('createVm', cfg);
    clearCreateForm();
    closeCreateModal();
}

function onCreateTemplate() {
    var error = createValidationError(true);
    if (error) { sendCmd('log', { message: error }); updateCreateButtons(); return; }
    var cfg = gatherConfig();
    cfg.isTemplate = true;
    sendCmd('createVm', cfg);
    clearCreateForm();
    closeCreateModal();
}

/* ---- Create Sandbox modal ---- */

function openCreateModal() {
    closeDiskLocationModal(false);
    /* Reset to defaults every time the modal opens */
    document.getElementById('vm-name').value = 'MyAppSandbox';
    document.getElementById('image-path').value = '';
    document.getElementById('disk-directory').value = (lastHostInfo && lastHostInfo.defaultDiskDirectory) || '';
    revalidateDiskDirectory();
    selectTemplate('', templateDefaultLabel());
    document.getElementById('hdd-size').value = 64;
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
    document.getElementById('os-type').value = 'windows11';

    /* Smart defaults (RAM/cores) from latest host info */
    if (lastHostInfo) applySmartDefaults(lastHostInfo);

    /* Clear validation state */
    document.getElementById('vm-name-warn').textContent = '';
    document.getElementById('admin-user-warn').textContent = '';
    document.getElementById('admin-pass-warn').textContent = '';
    checkPasswordMatch();
    onNetModeChange();
    applyOsTypeUI();   /* fires updateCreateButtons + revalidateVmName */

    document.getElementById('create-vm-overlay').classList.add('active');
    setTimeout(function() {
        if (diskDirectoryBeforeEdit === null) document.getElementById('vm-name').focus();
    }, 0);
}

function closeCreateModal() {
    closeDiskLocationModal(false);
    document.getElementById('create-vm-overlay').classList.remove('active');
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
        return !el.disabled && el.tabIndex >= 0 && el.getClientRects().length;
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
    var usb = document.getElementById('usb-overlay');
    if (usb.classList.contains('active')) {
        if (e.key === 'Escape') { e.preventDefault(); closeUsb(); }
        else trapModalFocus(e, usb);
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
    if (e.key !== 'Escape') return;
    if (document.getElementById('create-vm-overlay').classList.contains('active')) {
        closeCreateModal();
    }
});

/* ---- VM Table ---- */

/* Update the status <td> in place. Preserves the spinner element across
   updates so its CSS animation doesn't restart on every staging-file tick. */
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
        label = vm.vhdxStaging ? 'Staging files... ' : 'Building Disk (' + (vm.vhdxProgress || 0) + '%) ';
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
        var defaultLabel;
        if (vm.osType === 'macos27')      defaultLabel = 'Installing macOS 27 ';
        else if (vm.osType === 'ubuntu2604lts') defaultLabel = 'Installing Ubuntu 26.04 LTS ';
        else                            defaultLabel = 'Installing Windows 11 ';
        label = (vm.installStatus && vm.installStatus.length > 0)
            ? (vm.installStatus + ' ')
            : defaultLabel;
        className = 'status-building';
    } else if (vm.running) {
        className = 'status-running';
        label = 'Running';
    } else {
        className = 'status-stopped';
        label = 'Stopped';
    }

    td.className = className;

    var existingSpinner = td.querySelector('.spinner');

    if (needsSpinner) {
        /* Drop any existing children except the spinner, then insert the new text
           before it. The spinner stays in the document the whole time, so its
           CSS animation clock isn't reset. */
        if (existingSpinner) {
            var child = td.firstChild;
            while (child) {
                var next = child.nextSibling;
                if (child !== existingSpinner) td.removeChild(child);
                child = next;
            }
            td.insertBefore(document.createTextNode(label), existingSpinner);
        } else {
            td.textContent = '';
            td.appendChild(document.createTextNode(label));
            var spin = document.createElement('span');
            spin.className = 'spinner';
            td.appendChild(spin);
        }
    } else {
        /* No spinner needed — wipe and set plain text. Any existing spinner is
           removed along with the old text. */
        td.textContent = label;
    }
}

/* Build the list of <td> cells for a row. The status cell is passed in and
   updated in place (rather than recreated) so the spinner animation survives. */
function buildRowCells(vm, i, statusTd) {
    updateStatusCell(statusTd, vm);

    var agentTd = document.createElement('td');
    var agentOff = !vm.running || vm.isTemplate;
    var dotClass = 'agent-dot' + (vm.agentOnline ? ' online' : '') + (agentOff ? ' disabled' : '');
    agentTd.innerHTML = '<span class="' + dotClass + '"></span>';
    agentTd.title = vm.isTemplate
        ? 'Templates do not run the in-VM agent'
        : (!vm.running
            ? 'VM is not running'
            : (vm.agentOnline
                ? 'In-VM agent is connected — host can manage the guest'
                : 'In-VM agent is not connected'));
    if (!vm.isTemplate)
        agentTd.title += '\nAgent version: ' + (vm.agentVersion || 'Unknown');

    var bld = vm.buildingVhdx || vm.starting;

    var sshActive = vm.sshEnabled && (vm.sshState === 2 || vm.sshState === 4) && vm.running && !bld;
    var sshCell = makeIconCell('ssh', 'SSH', '>_', sshActive, function() { sendCmd('sshConnect', {vmId: vm.id}); }, !vm.sshEnabled ? 'hidden' : '');
    if (vm.sshEnabled) {
        var sshBtn = sshCell.querySelector('.icon-btn');
        if (vm.sshState === 1) sshBtn.title = 'Installing OpenSSH in the guest...';
        else if (vm.sshState === 4) sshBtn.title = 'Open an SSH terminal (localhost:' + vm.sshPort + '; AppSandbox key deployed — key auth works)';
        else if (vm.sshState === 2) sshBtn.title = 'Open an SSH terminal to the VM (localhost:' + vm.sshPort + ', tunneled over HvSocket)';
        else if (vm.sshState === 3) sshBtn.title = 'SSH install failed';
        else sshBtn.title = 'SSH: waiting for the in-VM agent to come online';
    }

    var cells = [
        makeCell(vm.name),
        makeCell(vm.osName || vm.osType),
        statusTd,
        agentTd,
        makeCell(vm.cpuCores, 'Number of virtual CPU cores assigned to this VM'),
        makeCell(vm.ramMb + ' MB', 'Memory allocated to this VM, in megabytes'),
        makeCell(vm.hddGb + ' GB', 'Virtual disk size, in gigabytes'),
        makeCell(vm.gpuName || (vm.gpuMode === 1 ? 'Default GPU' : 'None'),
            hostBridge.isMac && vm.osType === 'windows11'
                ? 'Windows software rendering (WARP) on the CPU'
                : 'GPU passed through to the VM via GPU-PV, or None'),
        makeCell(netNames[vm.networkMode] || 'None',
            hostBridge.isMac ? 'NAT (shared networking)'
                : 'Networking mode: NAT (shared), External (bridged), Internal (host-only), or None'),
    ];
    if (!hostBridge.isMac) cells.push(makeSnapCell(vm, i));
    cells.push(
        makeIconCell('start', 'Start', '\u25B6\uFE0F', !vm.running && !bld, function() { onStartVm(vmIndexById(vm.id)); }, '', 'Start the VM (boots from the selected snapshot/branch)'),
        makeIconCell('connect-idd', 'Connect', '\uD83D\uDCFA', vm.running && !bld, function() { sendCmd('connectIddVm', {vmId: vm.id}); }, '', 'Open the VM display window (IDD virtual monitor)'),
        sshCell,
        makeIconCell('shutdown', 'Shutdown', '\u23FB', vm.running && !bld, function() { sendCmd('shutdownVm', {vmId: vm.id}); }, '', 'Request a graceful shutdown from the guest OS'),
        makeIconCell('stop', vm.isTemplate ? 'Cancel Template Build' : 'Force Stop', '\u2715\uFE0F', vm.running && !bld, function() { onStopVm(vmIndexById(vm.id)); }, '', 'Force power off the VM immediately (may lose unsaved guest data)'),
        makeIconCell('delete', 'Delete', '\uD83D\uDDD1\uFE0F', !bld, function() { onDeleteVm(vmIndexById(vm.id)); }, vm.running ? 'running' : '', 'Delete this VM and its virtual disks'),
        makeIconCell('edit', 'Edit', '\u270F\uFE0F', canEditVm(vm), function() { openEditVmModal(vmIndexById(vm.id)); }, '', 'Edit VM configuration — VM must be stopped and fully installed'),
    );
    if (!hostBridge.isMac) cells.push(makeIconCell('usb', 'Physical USB disks', 'USB',
        canManageUsb(vm), function() { openUsb(vm.id); }, '',
        'Attach a physical USB disk or configure automatic attachment'));
    return cells;
}

function renderVmTable() {
    if (usbDialog) {
        const target = vms[vmIndexById(usbDialog.id)];
        if (!canManageUsb(target) || target.running !== usbDialog.running) closeUsb();
    }
    updateEditVmModal();
    renderSnapshotModal();
    var tbody = document.getElementById('vm-tbody');

    if (vms.length === 0) {
        rowCache = {};
        rowSigCache = {};
        tbody.innerHTML = '';
        var tr = document.createElement('tr');
        var td = document.createElement('td');
        td.colSpan = hostBridge.isMac ? 16 : 18;
        td.className = 'empty-state';
        var btn = document.createElement('button');
        btn.className = 'primary empty-state-btn';
        btn.textContent = '+ Create your first sandbox';
        btn.onclick = openCreateModal;
        td.appendChild(btn);
        tr.appendChild(td);
        tbody.appendChild(tr);
        return;
    }

    /* Drop cached rows for VMs that no longer exist. */
    var seen = {};
    vms.forEach(function(vm) { seen[vm.id] = true; });
    Object.keys(rowCache).forEach(function(name) {
        if (!seen[name]) {
            var stale = rowCache[name];
            if (stale.parentNode) stale.parentNode.removeChild(stale);
            delete rowCache[name];
            delete rowSigCache[name];
        }
    });

    /* Remove any non-cached tbody children (e.g. leftover empty-state row). */
    var kids = Array.prototype.slice.call(tbody.children);
    kids.forEach(function(c) {
        var cached = false;
        for (var n in rowCache) { if (rowCache[n] === c) { cached = true; break; } }
        if (!cached) tbody.removeChild(c);
    });

    /* Skip the cell rebuild when button-relevant fields are unchanged; the
     * install progress tick would otherwise destroy the button DOM mid-click. */
    vms.forEach(function(vm, i) {
        var tr = rowCache[vm.id];
        var firstBuild = !tr;
        if (!tr) {
            tr = document.createElement('tr');
            tr.dataset.vmId = vm.id;
            rowCache[vm.id] = tr;
        }

        var statusTd = tr.children[2] || document.createElement('td');
        updateStatusCell(statusTd, vm);

        var sig = [
            i, i === selectedVm, vm.name,
            vm.running, vm.starting, vm.buildingVhdx, vm.shuttingDown, vm.agentOnline,
            vm.agentVersion,
            vm.installComplete, vm.isTemplate,
            vm.sshEnabled, vm.sshState, vm.sshPort,
            vm.osType, vm.osName, vm.ramMb, vm.hddGb, vm.cpuCores,
            vm.gpuMode, vm.gpuId, vm.gpuName, vm.networkMode,
            selectedSnap.get(vm.id) || 'current',
            /* Snapshot tree: take/delete/rename/branch must trigger a row rebuild
               so makeSnapCell re-runs. These fields only change on user snapshot
               actions (never on install-progress ticks — a VM can't be snapshotted
               while running), so the rebuild-skip optimization above is preserved. */
            vm.hasSnapshots, vm.snapCurrent, vm.snapCurrentBranch,
            JSON.stringify(vm.snapshots || []), JSON.stringify(vm.baseBranches || [])
        ].join('|');

        if (!firstBuild && rowSigCache[vm.id] === sig) {
            if (tbody.children[i] !== tr) {
                tbody.insertBefore(tr, tbody.children[i] || null);
            }
            return;
        }
        rowSigCache[vm.id] = sig;

        tr.className = (i === selectedVm ? 'selected ' : '') +
                       (vm.running ? 'running' : 'stopped');
        tr.onclick = function(e) {
            if (e.target.closest('.icon-btn')) return;
            if (e.target.closest('.snap-cell')) return;
            selectVm(vmIndexById(vm.id));
        };

        var cells = buildRowCells(vm, i, statusTd);

        for (var c = 0; c < cells.length; c++) {
            var newCell = cells[c];
            var oldCell = tr.children[c];
            if (oldCell === newCell) continue;
            if (oldCell) tr.replaceChild(newCell, oldCell);
            else tr.appendChild(newCell);
        }
        while (tr.children.length > cells.length) tr.removeChild(tr.lastChild);

        if (tbody.children[i] !== tr) {
            tbody.insertBefore(tr, tbody.children[i] || null);
        }
    });
}

function makeCell(text, title) {
    var td = document.createElement('td');
    td.textContent = text;
    if (title) td.title = title;
    return td;
}

function makeIconCell(cls, label, icon, active, handler, extraClass, title) {
    var td = document.createElement('td');
    td.className = 'icon-col';
    var btn = document.createElement('button');
    btn.className = 'icon-btn ' + cls + (active ? '' : ' inactive') + (extraClass ? ' ' + extraClass : '');
    btn.textContent = icon;
    btn.dataset.vmAction = cls;
    btn.dataset.menuLabel = label;
    btn.setAttribute('aria-label', label);
    if (title) btn.title = title;
    if (active) btn.onclick = handler;
    else btn.disabled = true;
    td.appendChild(btn);
    return td;
}

function vmContextItems(id) {
    var row = rowCache[id], index = vmIndexById(id);
    if (!row || index < 0) return null;
    if (index !== selectedVm) selectVm(index);
    var order = ['start', 'connect-idd', 'ssh', 'shutdown', 'stop', 'edit', 'usb', 'snapshots', 'delete'];
    var buttons = order.map(function(action) { return row.querySelector('[data-vm-action="' + action + '"]'); })
        .filter(function(btn) { return btn && !btn.disabled && !btn.classList.contains('hidden'); });
    return { vmId: id, items: buttons.map(function(btn) { return { action: btn.dataset.vmAction, label: btn.dataset.menuLabel }; }) };
}

function takeVmContextItems() {
    var target = vmContextTarget;
    vmContextTarget = null;
    return target ? vmContextItems(target) : null;
}

function invokeVmContextAction(id, action) {
    var row = rowCache[id];
    if (!row || vmIndexById(id) < 0) return;
    var button = Array.from(row.querySelectorAll('[data-vm-action]')).find(function(btn) { return btn.dataset.vmAction === action; });
    if (button && !button.disabled && !button.classList.contains('hidden')) button.click();
}

document.addEventListener('contextmenu', function(event) {
    var row = event.target.closest('#vm-tbody tr[data-vm-id]');
    vmContextTarget = row ? row.dataset.vmId : null;
    if (hostBridge.isMac && row) {
        event.preventDefault();
        var menu = takeVmContextItems();
        if (menu && menu.items.length) hostBridge.send('vmContextMenu', Object.assign(menu, { x: event.clientX / innerWidth, y: event.clientY / innerHeight }));
    }
});

/* ---- VM Selection ---- */

function selectVm(idx) {
    if (!vms[idx]) return;
    selectedVm = idx;
    renderVmTable();
    sendCmd('selectVm', { vmId: vms[idx].id });
}

function updateVmList(next) {
    var selectedId = vms[selectedVm] && vms[selectedVm].id;
    selectedSnap.forEach(function(value, id) {
        var before = vms.find(function(vm) { return vm.id === id; });
        var after = next.find(function(vm) { return vm.id === id; });
        if (!before || !after || snapshotTreeSignature(before) !== snapshotTreeSignature(after))
            selectedSnap.delete(id);
    });
    vms = next;
    selectedVm = selectedId ? vmIndexById(selectedId) : -1;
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
        previousFocus: rowCache[vm.id].querySelector('.edit')
    };
    document.getElementById('edit-vm-title').textContent = 'Edit ' + vm.name;
    document.getElementById('edit-ram-size').value = vm.ramMb;
    document.getElementById('edit-ram-size').min = 4096;
    document.getElementById('edit-cpu-cores').value = vm.cpuCores;
    document.getElementById('edit-hdd-size').value = vm.hddGb;
    document.getElementById('edit-hdd-size').min = vm.hddGb;
    var gpuEditable = !hostBridge.isMac || vm.osType === 'windows11' || vm.osType === 'ubuntu2604lts';
    document.getElementById('edit-gpu-label').style.display = gpuEditable ? '' : 'none';
    document.getElementById('edit-gpu-row').style.display = gpuEditable ? '' : 'none';
    if (hostBridge.isMac) {
        var gpuSelect = document.getElementById('edit-gpu-mode');
        gpuSelect.options[0].hidden = gpuSelect.options[0].disabled = true;
        gpuSelect.options[1].textContent = vm.osType === 'windows11' ? 'Software (WARP)' : 'Software';
    }
    setGpuSelection('edit-gpu-mode', vm);
    document.getElementById('edit-gpu-memory-size').value = vm.gpuMemoryMb || '';
    setMetalMemoryVisibility('edit-', hostBridge.isMac && vm.gpuId === metalGpuId);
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
    if (!hostBridge.isMac) {
        Object.assign(values, selectedGpu('edit-gpu-mode'));
        values.networkMode = Number(document.getElementById('edit-net-mode').value);
        values.netAdapter = editVmState.netAdapter;
    } else if (editVmState.initial.osType === 'windows11') {
        Object.assign(values, selectedGpu('edit-gpu-mode'));
        if (values.gpuId === metalGpuId) values.gpuMemoryMb = metalMemoryValue('edit-');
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
    setMetalMemoryVisibility('edit-', hostBridge.isMac && (editVmState.initial.osType === 'windows11' || editVmState.initial.osType === 'ubuntu2604lts') && selectedGpu('edit-gpu-mode').gpuId === metalGpuId);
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

function onForceStopCheck(msg) {
    var idx = vmIndexById(msg.vmId);
    var vm = vms[idx];
    if (!vm || !vm.running || pendingConfirm) return;
    if (msg.transfersPending || localStorage.getItem('suppress_force_stop_warn') !== '1') {
        showForceStopModal(idx, !!msg.transfersPending);
    } else {
        sendCmd('stopVm', { vmId: vm.id });
    }
}

function showForceStopModal(idx, transfersPending) {
    var vm = vms[idx];
    if (!vm) return;
    document.getElementById('modal-title').textContent = 'Force Stop';
    document.getElementById('modal-message').textContent =
        (transfersPending ? 'File transfers are in progress or queued for this VM. Force Stop will cancel these transfers.\n\n' : '') +
        'Force Stop will immediately power-off "' + vm.name + '" which may result in corruption of its data.' +
        (transfersPending ? '\n\nAre you sure you want to force stop this VM?' : '');
    document.getElementById('modal-confirm-btn').textContent = 'Force Stop';

    var cb = document.getElementById('modal-dont-show');
    if (cb) { cb.checked = false; cb.parentElement.style.display = transfersPending ? 'none' : ''; }

    document.getElementById('modal-overlay').classList.add('active');
    pendingConfirm = { resolve: function(confirmed) {
        if (confirmed) {
            if (!transfersPending && cb && cb.checked) localStorage.setItem('suppress_force_stop_warn', '1');
            sendCmd('stopVm', { vmId: vm.id, fileTransfersConfirmed: transfersPending });
        }
        if (cb) cb.parentElement.style.display = 'none';
    }};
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

function makeSnapCell(vm, vmIdx) {
    var td = document.createElement('td');
    td.className = 'snap-cell';
    var button = document.createElement('button');
    button.className = 'snap-open';
    button.dataset.vmAction = 'snapshots';
    button.dataset.menuLabel = 'Snapshots';
    button.textContent = vm.hasSnapshots ? snapshotPath(vm, selectedSnap.get(vm.id) || 'current') : 'No snapshots';
    button.title = 'Snapshots — ' + button.textContent;
    button.setAttribute('aria-haspopup', 'dialog');
    button.onclick = function(e) { e.stopPropagation(); openSnapshotModal(vmIndexById(vm.id)); };
    td.appendChild(button);
    return td;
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
            renderVmTable();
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
    if (!vm || vm.running || vm.buildingVhdx) return;
    var id = vm.id;
    var p = parseSnapValue(selectedSnap.get(id) || 'current');
    if ((p.snapIndex >= 0 || p.snapIndex === -2) && p.branchIndex < 0) {
        var tree = snapshotTreeSignature(vm);
        var parentName = p.snapIndex === -2 ? 'Base' : vm.snapshots[p.snapIndex].name;
        var now = new Date();
        var pad = function(n) { return n < 10 ? '0' + n : '' + n; };
        var defaultName = now.getFullYear() + '-' + pad(now.getMonth()+1) + '-' + pad(now.getDate()) + ' ' + pad(now.getHours()) + ':' + pad(now.getMinutes()) + ':' + pad(now.getSeconds());
        showModal('New Branch', 'A new branch will be created from ' + parentName + '. Branches are independent working copies \u2014 changes in one branch don\u2019t affect others or modify the base snapshot.', 'Boot', {
            confirmClass: 'primary', input: { label: 'Branch name:', value: defaultName }
        }).then(function(result) {
            if (result === false) return;
            var currentIdx = vmIndexById(id);
            var current = vms[currentIdx];
            if (!current || current.running || current.buildingVhdx) return;
            if (tree !== snapshotTreeSignature(current)) {
                showModal('Snapshots Changed', 'Select the disk again before starting the VM.', 'OK', { confirmClass: 'primary' });
                return;
            }
            selectedSnap.delete(id);
            sendCmd('startVm', { vmId: current.id, snapIndex: p.snapIndex, branchIndex: p.branchIndex, branchName: result });
        });
    } else {
        sendCmd('startVm', { vmId: vms[idx].id, snapIndex: p.snapIndex, branchIndex: p.branchIndex });
    }
}

/* ---- Log ---- */

function appendLog(msg) {
    var panel = document.getElementById('log-panel');
    var div = document.createElement('div');
    div.className = 'log-line';
    div.textContent = msg;
    panel.appendChild(div);
    panel.scrollTop = panel.scrollHeight;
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
    if (opts && opts.focusCancel) document.getElementById('modal-cancel-btn').focus();
    else if (!(opts && opts.input)) confirmBtn.focus();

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

function reportMinSize() {
    var minW = 0;

    /* Measure <table> elements directly — they always report true natural width */
    var tables = document.querySelectorAll('table');
    tables.forEach(function(t) {
        if (t.scrollWidth > minW) minW = t.scrollWidth;
    });

    /* Add wrapper border (2px) + body padding (24px) */
    minW += 28;

    /* Height: sum of all sections at minimum height (log just needs ~100px) */
    var minH = 0;
    var sections = document.querySelectorAll('section');
    sections.forEach(function(s, i) {
        if (i < sections.length - 1) {
            minH += s.scrollHeight + 12;
        } else {
            minH += 100;
        }
    });
    minH += 16;

    sendCmd('setMinSize', { width: minW, height: minH });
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


/* Physical disks are a Windows host facility for both guest OSes. */
function canManageUsb(vm) {
    return !hostBridge.isMac && vm && vm.installComplete && !vm.isTemplate &&
        !vm.starting && !vm.buildingVhdx && !vm.shuttingDown;
}

function openUsb(id) {
    const vm = vms[vmIndexById(id)];
    if (!canManageUsb(vm)) return;
    usbDialog = { id, name: vm.name, running: vm.running, previousFocus: document.activeElement };
    document.getElementById('usb-title').textContent = 'Physical USB disks · ' + vm.name;
    document.getElementById('usb-overlay').classList.add('active');
    document.querySelector('#usb-overlay .modal-buttons .primary').focus();
    refreshUsb();
}

function closeUsb() {
    document.getElementById('usb-overlay').classList.remove('active');
    if (usbDialog) restoreVmModalFocus(usbDialog, '.usb');
    usbDialog = null;
}

function refreshUsb() {
    if (!usbDialog) return;
    document.getElementById('usb-refresh').disabled = true;
    document.getElementById('usb-list').replaceChildren();
    document.getElementById('usb-status').textContent = 'Looking for USB disks…';
    sendCmd('physicalDisks', { vmId: usbDialog.id });
}

function usbRows(msg) {
    const rows = msg.disks.slice();
    for (const active of msg.active) {
        if (!rows.some(d => d.id === active.id)) rows.push(active);
    }
    for (const saved of msg.saved) {
        if (!rows.some(d => d.id === saved.id))
            rows.push({ id: saved.id, label: saved.label, missing: true });
    }
    return rows.map(d => {
        const saved = msg.saved.find(s => s.id === d.id);
        const active = msg.active.find(a => a.id === d.id);
        const reason = active ? 'Connected to this VM' : d.missing ? 'Disconnected' : d.busy ? 'In use or ambiguous identity' :
            d.offline ? 'Offline on host' : d.protected ? 'Write protected' : '';
        return { ...d, label: active?.label || d.label, saved, reason, active: !!active };
    });
}

function renderUsb(msg) {
    const dialog = usbDialog;
    if (!dialog || msg.vmId !== dialog.id || msg.running !== dialog.running) return;
    const list = document.getElementById('usb-list');
    const status = document.getElementById('usb-status');
    list.replaceChildren();
    const rows = usbRows(msg);
    const pending = dialog.pending;
    if (msg.error) {
        dialog.pending = null;
    } else if (pending) {
        const disk = rows.find(row => row.id === pending.id);
        const returned = disk && !disk.missing && !disk.active && !disk.offline && !disk.busy;
        if (pending.detach ? returned : disk?.active) {
            dialog.notice = pending.detach ? 'Disk returned to Windows.' : 'Disk connected to ' + dialog.name + '.';
            dialog.pending = null;
        } else if (pending.retries-- > 0) {
            setTimeout(() => {
                if (usbDialog === dialog && dialog.pending === pending)
                    sendCmd('physicalDisks', { vmId: dialog.id });
            }, 1500);
        } else {
            dialog.notice = 'USB operation not confirmed. Check the log and refresh before unplugging.';
            dialog.pending = null;
        }
    }
    document.getElementById('usb-refresh').disabled = !!dialog.pending;
    status.textContent = msg.error || dialog.notice || (dialog.pending ? pending.message : rows.length ? '' :
        'No eligible USB disks found. Connect a disk and refresh.');
    dialog.notice = '';
    for (const disk of rows) {
        const card = document.createElement('div');
        list.appendChild(card);
        function add(tag, text) {
            const el = document.createElement(tag);
            el.textContent = text;
            card.appendChild(el);
            return el;
        }
        add('strong', disk.label);
        if (disk.reason) add('p', disk.reason);
        if (dialog.pending) continue;
        if (disk.active) {
            add('button', 'Disconnect').onclick = async () => {
                if (!await showModal('Return the disk to Windows?',
                    disk.label + '\n\nFirst take this disk offline in the guest or unmount all its volumes. ' +
                    'Disconnecting during a write can corrupt data. If unsure, shut down the VM instead.',
                    'Disconnect', { focusCancel: true })) return;
                if (usbDialog !== dialog || dialog.pending) return;
                dialog.pending = { id: disk.id, detach: true, retries: 3, message: 'Returning ' + disk.label + ' to Windows…' };
                document.getElementById('usb-refresh').disabled = true;
                status.textContent = dialog.pending.message;
                sendCmd('setPhysicalDisk', { vmId: msg.vmId, detachId: disk.id });
            };
        }
        if (disk.saved) {
            add('p', disk.saved.automatic ? 'Every start' : 'Next start in this app session');
            add('button', 'Remove assignment').onclick = () => apply(true);
        }
        if (disk.reason) continue;
        const auto = document.createElement('input');
        auto.type = 'checkbox';
        auto.checked = !!disk.saved?.automatic;
        add('label', ' Automatically attach at every start').prepend(auto);
        const action = add('button', '');
        action.className = 'primary';
        function label() {
            action.textContent = msg.running ? 'Attach now' : auto.checked ? 'Save assignment' : 'Attach on next start';
        }
        auto.onchange = label;
        label();
        action.onclick = () => apply(false);

        async function apply(remove) {
            const data = { vmId: msg.vmId, diskId: disk.id, running: msg.running, remove,
                automatic: !remove && auto.checked };
            if (!remove) {
                const when = msg.running ? 'now' : 'when the VM starts';
                const access = 'The guest can overwrite or erase every partition. Only allow writes for a trusted guest.';
                const repeat = data.automatic ? ' This will happen automatically at every start.' : '';
                if (!await showModal('Attach the entire USB disk?',
                    disk.label + '\n\n' + dialog.name + ' will take control of this disk ' + when +
                    '. Windows will regain access when you disconnect it or stop the VM. ' + access + repeat,
                    'Allow writes', { confirmClass: 'danger', focusCancel: true })) return;
            }
            if (usbDialog !== dialog || dialog.pending) return;
            if (msg.running && !remove)
                dialog.pending = { id: disk.id, detach: false, retries: 3, message: 'Connecting ' + disk.label + '…' };
            else dialog.notice = remove ? 'Assignment removed.' :
                data.automatic ? 'Saved for future starts.' : 'Queued for the next start in this app session.';
            document.getElementById('usb-refresh').disabled = true;
            status.textContent = dialog.pending?.message || 'Updating assignment…';
            sendCmd('setPhysicalDisk', data);
        }
    }
}
