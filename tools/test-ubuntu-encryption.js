const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '../web/app.js'), 'utf8');

function form() {
    const fields = {};
    const get = id => fields[id] ||= { value: '', checked: false };
    const context = vm.createContext({
        document: { getElementById: get },
        hostBridge: { isMac: false },
        gatherConfig: () => ({}),
        clearCreateForm() {},
        closeCreateModal() { context.resetDiskEncryption(); },
        sendCmd(action, data) { context.sent = { action, data }; }
    });
    for (const name of ['encryptUbuntuDisk', 'resetDiskEncryption', 'diskPassphraseError', 'onCreateVm']) {
        const start = source.indexOf('function ' + name + '(');
        assert.ok(start >= 0);
        vm.runInContext(source.slice(start, source.indexOf('\n}', start) + 2), context);
    }
    context.createValidationError = context.diskPassphraseError;
    get('os-type').value = 'ubuntu2604lts';
    get('encrypt-disk').checked = true;
    return { get, context };
}

test('missing, blank, non-ASCII, oversized and mismatched passphrases fail', () => {
    const { get, context } = form();
    for (const key of ['', 'short', ' '.repeat(12), 'ć'.repeat(12), 'x'.repeat(128)]) {
        get('disk-pass').value = get('disk-confirm').value = key;
        assert.ok(context.diskPassphraseError());
    }
    get('disk-pass').value = 'long enough to pass';
    assert.match(context.diskPassphraseError(), /match/);
});

test('encrypted create preserves spaces and clears both fields', () => {
    const { get, context } = form();
    const key = ' spaced $ " \\ key ';
    get('disk-pass').value = get('disk-confirm').value = key;
    context.onCreateVm();
    assert.equal(context.sent.action, 'createEncryptedVm');
    assert.equal(context.sent.data.diskPassphrase, key);
    assert.equal(get('disk-pass').value, '');
    assert.equal(get('disk-confirm').value, '');
    assert.equal(get('encrypt-disk').checked, false);
});

test('ordinary Ubuntu, Windows and Mac requests omit the key', () => {
    for (const mode of ['off', 'windows', 'mac']) {
        const { get, context } = form();
        if (mode === 'off') get('encrypt-disk').checked = false;
        if (mode === 'windows') get('os-type').value = 'windows11';
        context.hostBridge.isMac = mode === 'mac';
        context.onCreateVm();
        assert.equal(context.sent.action, 'createVm');
        assert.equal(context.sent.data.diskPassphrase, undefined);
    }
});
