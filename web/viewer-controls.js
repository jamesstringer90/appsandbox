document.body.insertAdjacentHTML('afterbegin', `<svg class="symbols" width="0" height="0" aria-hidden="true" xmlns="http://www.w3.org/2000/svg">
    <symbol id="i-window-options" viewBox="0 0 24 24"><path d="M21 10v4l-2.4.5-1.2 2 .8 2.3-3.4 2-1.6-1.8h-2.4l-1.6 1.8-3.4-2 .8-2.3-1.2-2L3 14v-4l2.4-.5 1.2-2-.8-2.3 3.4-2L10.8 5h2.4l1.6-1.8 3.4 2-.8 2.3 1.2 2z"/><circle cx="12" cy="12" r="3"/></symbol>
    <symbol id="i-expand" viewBox="0 0 24 24"><path d="M4 9V4h5m6 0h5v5m0 6v5h-5m-6 0H4v-5"/></symbol>
    <symbol id="i-shrink" viewBox="0 0 24 24"><path d="M4 9h5V4m6 0v5h5m0 6h-5v5m-6 0v-5H4"/></symbol>
    <symbol id="i-mic" viewBox="0 0 24 24"><rect x="6" y="2" width="6" height="13" rx="3"/><path d="M2 10v2a7 7 0 0 0 14 0v-2m-7 9v3"/><circle cx="19" cy="5" r="4" paint-order="stroke fill" stroke="var(--mic-ring, none)" fill="var(--mic-dot, #989da6)"/></symbol>
    <symbol id="i-speaker" viewBox="0 0 24 24"><path d="M3 9h4l5-5v16l-5-5H3zm13-1a6 6 0 0 1 0 8m3-11a10 10 0 0 1 0 14"/></symbol>
    <symbol id="i-speaker-off" viewBox="0 0 24 24"><path d="M3 9h4l5-5v16l-5-5H3zm13 0 6 6m0-6-6 6"/></symbol>
    <symbol id="i-usb" viewBox="0 0 24 24"><path d="M12 19V5m0 12-6-4V9m6 5 6-4V7"/><g fill="currentColor" stroke="none"><path d="M12 1l3.5 5h-7zM16 4h4v4h-4z"/><circle cx="6" cy="8" r="2.25"/><circle cx="12" cy="20" r="3"/></g></symbol>
    <symbol id="i-clipboard" viewBox="0 0 24 24"><rect x="8" y="2" width="8" height="5" rx="2"/><path d="M8 5H6a2 2 0 0 0-2 2v13a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V7a2 2 0 0 0-2-2h-2"/></symbol>
    <symbol id="i-clipboard-on" viewBox="0 0 24 24"><use href="#i-clipboard"/><path d="m8.5 14 2.5 2.5 5-5"/></symbol>
    <symbol id="i-files" viewBox="0 0 24 24"><path d="M2 6a2 2 0 0 1 2-2h6l2 3h8a2 2 0 0 1 2 2v9a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2zM2 10h20"/></symbol>
    <symbol id="i-shutdown" viewBox="0 0 24 24"><path d="M12 3v9M7.2 5.6a8 8 0 1 0 9.6 0"/></symbol>
    <symbol id="i-hotkeys" viewBox="0 0 24 24"><rect x="1.4" y="5" width="21.2" height="14" rx="2.3"/><path d="M5 9h.15M8.5 9h.15M12 9h.15M15.5 9h.15M19 9h.15M5 12.1h.15M8.5 12.1h.15M12 12.1h.15M15.5 12.1h.15M19 12.1h.15M8 15.35h8"/></symbol>
    <symbol id="i-sas" viewBox="0 0 82 20">
        <rect x=".5" y=".5" width="81" height="19" rx="4.5" stroke-width="1" stroke-opacity=".28" fill="currentColor" fill-opacity=".03"/>
        <path stroke-width="1.4" d="M13.2 6.8Q12.3 6.1 11.1 6.1C9 6.1 7.5 7.7 7.5 10s1.5 3.9 3.6 3.9q1.3 0 2.2-.8
            M16.1 6.9v5.4q0 1.9 2.2 1.4M15 8.6h3.2M20.5 13.8V8.6m0 2.2q.5-2.3 2.6-2.3M25.1 5.9v7.9
            M28 10.5h5M30.5 8v5M35.2 13.8l3.1-7.6h.4l3.1 7.6M36.3 11.3h4.4M44 5.9v7.9
            M47.2 6.9v5.4q0 1.9 2.2 1.4M46.1 8.6h3.2M52 10.5h5M54.5 8v5
            M60.2 6.2h1.9c2.6 0 3.9 1.4 3.9 3.8s-1.3 3.8-3.9 3.8h-1.9z
            M72.4 13.3q-.7.6-1.9.6c-1.7 0-2.6-1.1-2.6-2.7s1-2.7 2.5-2.7 2.3 1.1 2.3 2.5H68M74.9 5.9v7.9"/>
    </symbol>
    <symbol id="i-match" viewBox="0 0 24 24"><rect x="1.8" y="4" width="20.4" height="16" rx="1.8"/><path d="M5.2 12h13.6M8.3 8.9 5.2 12l3.1 3.1m7.4-6.2 3.1 3.1-3.1 3.1"/></symbol>
</svg>`);

function vmIcon(name) {
    var svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
    var use = document.createElementNS(svg.namespaceURI, 'use');
    use.setAttribute('href', '#i-' + name);
    svg.setAttribute('aria-hidden', 'true');
    svg.appendChild(use);
    return svg;
}

function vmAction(action, label, enabled, handler, title) {
    var button = document.createElement('button');
    button.className = action;
    button.dataset.vmAction = action;
    button.dataset.menuLabel = label;
    button.setAttribute('aria-label', label);
    button.title = title || label;
    button.disabled = !enabled;
    button.appendChild(vmIcon(action));
    button.onclick = handler;
    return button;
}

const viewerShortcuts = [
    ['mic', 'Microphone', 1 << 10],
    ['speaker', 'Audio', 1 << 4],
    ['usb', 'USB devices', 1 << 15],
    ['clipboard', 'Clipboard', 1 << 2],
    ['files', 'File transfer', 1 << 5]
];
const micFlags = {enabled: 1 << 11, active: 1 << 12, idle: 1 << 13, inUse: 1 << 14};

function viewerShortcut([action, label, bit], select) {
    const button = vmAction(action, label, false, () => select(button));
    button.dataset.shortcut = bit;
    if (action === 'mic' || action === 'usb') button.setAttribute('aria-haspopup', 'menu');
    return button;
}

function updateViewerControls(entry, options) {
    const {enabled = 0, checked = 0} = options || {};
    for (const button of entry.querySelectorAll('[data-shortcut]')) {
        const bit = Number(button.dataset.shortcut);
        const on = !!(checked & bit);
        let icon = button.dataset.vmAction, label;
        button.disabled = !(enabled & bit);
        if (icon === 'mic') {
            const state = checked & micFlags.inUse ? 'active' : checked & micFlags.idle ? 'idle' :
                checked & micFlags.active ? 'unknown' : 'off';
            button.dataset.capture = state;
            button.style.setProperty('--mic-dot', state === 'active' ? '#ff0000' :
                state === 'idle' ? '#ffc000' : state === 'unknown' ? 'none' : '');
            button.style.setProperty('--mic-ring', state === 'active' ? '#000' : state === 'unknown' ? '#ff0000' : '');
            label = state === 'active' ? 'Microphone shared — guest capture active' :
                state === 'idle' ? 'Microphone shared — guest capture idle' :
                state === 'unknown' ? 'Microphone shared — guest capture status unavailable' :
                checked & micFlags.enabled ? 'Microphone paused' : on ? 'Microphone muted' : 'Share microphone';
        } else if (icon === 'speaker') {
            if (on) icon = 'speaker-off';
            label = on ? 'Unmute audio' : 'Mute audio';
            button.setAttribute('aria-pressed', String(on));
        } else if (icon === 'usb') {
            label = on ? 'USB devices connected to this VM' : 'USB devices';
            button.classList.toggle('on', on);
        } else if (icon === 'clipboard') {
            if (on) icon = 'clipboard-on';
            label = on ? 'Stop sharing clipboard' : 'Share clipboard';
            button.classList.toggle('on', on);
            button.setAttribute('aria-pressed', String(on));
        } else if (icon === 'hotkeys' || icon === 'match') {
            button.classList.toggle('on', on);
            button.setAttribute('aria-pressed', String(on));
            label = button.dataset.menuLabel + (on ? ' (on)' : ' (off)');
        } else if (icon === 'expand') {
            if (on) icon = 'shrink';
            label = on ? 'Exit fullscreen' : 'Enter fullscreen';
        } else label = button.dataset.menuLabel;
        if (button.disabled) label = button.dataset.menuLabel + ' unavailable';
        button.title = label;
        button.setAttribute('aria-label', label);
        button.querySelector('use')?.setAttribute('href', '#i-' + icon);
    }
}
