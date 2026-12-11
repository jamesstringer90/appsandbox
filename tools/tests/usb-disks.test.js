// Run with node --test tools/tests/usb-disks.test.js. No hardware required.
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '../../web/app.js'), 'utf8');
function dialog(confirmed = true) {
    const calls = [];
    function element(tag) {
        return {
            tag, children: [],
            appendChild(child) { this.children.push(child); },
            prepend(child) { this.children.unshift(child); },
            replaceChildren() { this.children = []; }
        };
    }
    const list = element('div');
    const context = vm.createContext({
        document: { createElement: element, getElementById: id => id === 'usb-list' ? list : element('div') },
        showModal: async () => confirmed,
        sendCmd: (action, data) => calls.push({ action, ...data }),
        setTimeout() {}
    });
    vm.runInContext(source.slice(source.indexOf('let usbDialog = null;')) +
        '\nusbDialog = { id: "vm" };', context);
    return {
        calls,
        render(overrides = {}) {
            context.renderUsb({
                vmId: 'vm', running: true, disks: [{ id: 'disk', label: 'USB' }],
                active: [], saved: [], ...overrides
            });
            return list.children.flatMap(card => card.children);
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
    const d = dialog();
    const controls = d.render({ running: false });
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
});
