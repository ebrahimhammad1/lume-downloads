// Tests the Electron side bridge (desktop/main/native-helper.mjs) against the
// real lume-native.exe. Runs under plain node, no Electron and no dependencies.
//
//   node desktop/native/windows/bridge.test.mjs
//   LUME_NATIVE_EXE=/path/to/lume-native.exe node desktop/native/windows/bridge.test.mjs

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { existsSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { NativeHelper, resolveHelperPath, vkForName } from '../../main/native-helper.mjs';

const here = dirname(fileURLToPath(import.meta.url));
const exePath = process.env.LUME_NATIVE_EXE || join(here, 'lume-native.exe');

if (process.platform !== 'win32') {
  test('the native helper only runs on Windows', { skip: 'not Windows' }, () => {});
} else if (!existsSync(exePath)) {
  test('lume-native.exe is built', () => {
    assert.fail(`missing ${exePath}: build it with the windows-native workflow first`);
  });
} else {
  test('resolves the helper next to the app in a packaged build', () => {
    const resolved = resolveHelperPath({ resourcesPath: join(here, '..', '..', '..'), platform: 'win32' });
    assert.ok(resolved === null || resolved.endsWith('lume-native.exe'));
    assert.equal(resolveHelperPath({ platform: 'darwin' }), null);
  });

  test('maps hotkey names to Windows virtual keys', () => {
    assert.equal(vkForName('F9'), 120);
    assert.equal(vkForName('f12'), 123);
    assert.equal(vkForName('space'), 32);
    assert.equal(vkForName('A'), 65);
    assert.equal(vkForName('nope'), null);
  });

  test('starts, answers ping and reports the version', async () => {
    const helper = new NativeHelper({ exePath });
    try {
      const answer = await helper.ping();
      assert.equal(answer.evt, 'pong');
      assert.match(answer.version, /^\d+\.\d+\.\d+$/);
      assert.ok(answer.id, 'the answer carries the request id');
    } finally {
      helper.dispose();
    }
  });

  test('round trips the clipboard through the bridge', async () => {
    const helper = new NativeHelper({ exePath });
    try {
      const probe = 'Lume bridge أهلا 42';
      await helper.clipboardSet(probe);
      assert.equal(await helper.clipboardGet(), probe);
    } finally {
      helper.dispose();
    }
  });

  test('injects unicode text with SendInput', async () => {
    const helper = new NativeHelper({ exePath });
    try {
      const answer = await helper.injectText('Lume bridge أهلا 42');
      assert.equal(answer.evt, 'injected');
      assert.equal(answer.method, 'sendinput');
      assert.equal(answer.chars, 'Lume bridge أهلا 42'.length);
    } finally {
      helper.dispose();
    }
  });

  test('reads the focused element through UI Automation', async () => {
    const helper = new NativeHelper({ exePath });
    try {
      const focus = await helper.readFocus();
      assert.equal(focus.evt, 'focus');
      assert.equal(typeof focus.control_type, 'string');
    } finally {
      helper.dispose();
    }
  });

  test('watches a hotkey and emits key events', async () => {
    const helper = new NativeHelper({ exePath });
    try {
      const seen = new Promise((resolve, reject) => {
        const timer = setTimeout(() => reject(new Error('no key event arrived')), 8000);
        helper.on('key', (event) => {
          if (event.vk === 120) {
            clearTimeout(timer);
            resolve(event);
          }
        });
      });
      await helper.watchKey(vkForName('f9'));
      await helper.pressKeys('f9');
      const event = await seen;
      assert.equal(event.down, true);
      assert.equal(event.injected, true);
      await helper.unwatch();
    } finally {
      helper.dispose();
    }
  });

  test('reports an error for an unknown command instead of hanging', async () => {
    const helper = new NativeHelper({ exePath });
    try {
      await assert.rejects(() => helper.request({ cmd: 'nonsense' }), /nonsense/);
    } finally {
      helper.dispose();
    }
  });

  test('restarts the helper after it exits', async () => {
    const helper = new NativeHelper({ exePath });
    try {
      await helper.ping();
      const first = helper.child.pid;
      helper.child.kill();
      await new Promise((resolve) => setTimeout(resolve, 2500));
      await helper.ping();
      assert.notEqual(helper.child.pid, first);
    } finally {
      helper.dispose();
    }
  });
}
