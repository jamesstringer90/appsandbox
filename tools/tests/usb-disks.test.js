// Run with node --test tools/tests/usb-disks.test.js. No hardware required.
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '../../web/app.js'), 'utf8');
function dialog(confirmed = true, running = true) {
    const calls = [];
    const timers = [];
    const elements = new Map();
    function element(tag) {
        return {
            tag, children: [], style: {}, value: '', classList: { add() {}, remove() {} },
            addEventListener() {}, focus() { context.document.activeElement = this; },
            appendChild(child) { this.children.push(child); },
            prepend(child) { this.children.unshift(child); },
            replaceChildren() { this.children = []; }
        };
    }
    function byId(id) {
        if (!elements.has(id)) elements.set(id, element('div'));
        return elements.get(id);
    }
    const context = vm.createContext({
        window: {}, localStorage: { getItem: () => null },
        document: { createElement: element, getElementById: byId, addEventListener() {},
            querySelector: selector => selector.startsWith('#usb-overlay') ? byId('done') : null },
        hostBridge: { send: (action, data) => calls.push({ action, ...data }) },
        setTimeout: fn => timers.push(fn)
    });
    vm.runInContext(source, context);
    if (confirmed !== null) context.showModal = async () => confirmed;
    byId('modal-dont-show').parentElement = element('label');
    context.updateVmList([{ id: 'vm', name: 'Test VM', installComplete: true, running }]);
    context.openUsb('vm');
    assert.deepEqual(calls.pop(), { action: 'physicalDisks', vmId: 'vm' });
    calls.length = timers.length = 0;
    return {
        calls, timers, context, byId, status: byId('usb-status'),
        render(overrides = {}) {
            context.window.onHostMessage({
                type: 'physicalDisks', vmId: 'vm', running, disks: [{ id: 'disk', label: 'USB' }],
                active: [], saved: [], ...overrides
            });
            return byId('usb-list').children.flatMap(card => card.children);
        }
    };
}

test('cancel never grants access, confirmed attachment defaults to once', async () => {
    for (const confirm of [false, true]) {
        const d = dialog(confirm);
        const controls = d.render();
        assert.equal(controls.filter(c => c.tag === 'label').length, 1);
        await controls.find(c => c.textContent === 'Attach now').onclick();
        assert.deepEqual(d.calls, confirm ? [{
            action: 'setPhysicalDisk', vmId: 'vm', diskId: 'disk',
            running: true, remove: false, automatic: false
        }] : []);
    }
});

test('automatic attachment requires opting in', async () => {
    const d = dialog(true, false);
    const controls = d.render();
    const checkbox = controls.find(c => c.tag === 'label').children[0];
    checkbox.checked = true;
    checkbox.onchange();
    await controls.find(c => c.textContent === 'Save assignment').onclick();
    assert.equal(d.calls[0].automatic, true);
});

test('a connected disk stays detachable when absent from host enumeration', async () => {
    const d = dialog();
    const disk = { id: 'disk', label: 'USB', automatic: true };
    const controls = d.render({ disks: [], saved: [disk], active: [disk] });
    await controls.find(c => c.textContent === 'Remove assignment').onclick();
    assert.equal(d.calls[0].remove, true);
    assert.equal(d.calls[0].detachId, undefined);
    await controls.find(c => c.textContent === 'Disconnect').onclick();
    assert.deepEqual(d.calls[1], { action: 'setPhysicalDisk', vmId: 'vm', detachId: 'disk' });
});

test('unavailable disks cannot be attached and stale VM responses are ignored', () => {
    const d = dialog();
    for (const flag of ['busy', 'offline', 'protected']) {
        const controls = d.render({ disks: [{ id: 'disk', [flag]: true }] });
        assert.ok(!controls.some(c => c.tag === 'button'));
    }
    assert.ok(!d.render({ vmId: 'other' }).some(c => c.tag === 'button'));
    assert.ok(!d.render({ running: false }).some(c => c.tag === 'button'));
});

test('only installed Windows-host VMs can manage USB storage', () => {
    const { context } = dialog();
    const guest = { installComplete: true, osType: 'ubuntu2604lts' };
    assert.ok(context.canManageUsb(guest));
    for (const flag of ['isTemplate', 'starting', 'buildingVhdx', 'shuttingDown'])
        assert.ok(!context.canManageUsb({ ...guest, [flag]: true }));
    assert.ok(!context.canManageUsb({ installComplete: false }));
    context.hostBridge.isMac = true;
    assert.ok(!context.canManageUsb(guest));
});

test('a late confirmation cannot authorize a different dialog for the same VM', async () => {
    const d = dialog();
    const confirming = d.render().find(c => c.textContent === 'Attach now').onclick();
    d.context.openUsb('vm');
    await confirming;
    assert.deepEqual(d.calls, [{ action: 'physicalDisks', vmId: 'vm' }]);
});

test('attach and disconnect default to Cancel in the actual confirmation dialog', async () => {
    const d = dialog(null);
    for (const active of [[], [{ id: 'disk', label: 'USB' }]]) {
        const confirming = d.render({ active }).find(c => c.tag === 'button').onclick();
        assert.equal(d.context.document.activeElement, d.byId('modal-cancel-btn'));
        await d.context.modalResolve(false);
        await confirming;
    }
    assert.deepEqual(d.calls, []);
});

test('a pending attach cannot be repeated and stops polling on success or error', async () => {
    for (const error of ['', 'Disk busy']) {
        const d = dialog();
        await d.render().find(c => c.textContent === 'Attach now').onclick();
        assert.ok(!d.render().some(c => c.tag === 'button'));
        d.timers.shift()();
        assert.deepEqual(d.calls.pop(), { action: 'physicalDisks', vmId: 'vm' });
        d.render({ error, active: error ? [] : [{ id: 'disk', label: 'USB' }] });
        assert.equal(d.status.textContent, error || 'Disk connected to Test VM.');
        assert.equal(d.timers.length, 0);
    }
});

test('disconnect is confirmed only when Windows reports the disk back online', async () => {
    const d = dialog();
    const disk = { id: 'disk', label: 'USB' };
    await d.render({ active: [disk] }).find(c => c.textContent === 'Disconnect').onclick();
    d.render({ disks: [], saved: [disk] });
    assert.doesNotMatch(d.status.textContent, /returned/);
    d.render({ disks: [{ ...disk, offline: true }] });
    assert.doesNotMatch(d.status.textContent, /returned/);
    d.render();
    assert.match(d.status.textContent, /returned/);
    d.timers.forEach(fn => fn());
    assert.equal(d.calls.length, 1);
});
