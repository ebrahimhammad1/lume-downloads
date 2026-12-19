// Bridge to the Windows native helper (desktop/native/windows/lume-native.cpp).
//
// The helper is a long lived process that speaks one JSON object per line on
// stdin and answers on stdout. This module owns that process: it starts it,
// matches answers to requests by id, re-emits the asynchronous key events and
// restarts the helper if it dies.
//
// Nothing here imports Electron, so the same file runs under a plain node test.

import { spawn } from 'node:child_process';
import { existsSync } from 'node:fs';
import { EventEmitter } from 'node:events';
import { createInterface } from 'node:readline';
import { join } from 'node:path';

const defaultTimeoutMs = 5000;
const restartDelayMs = 2000;

export const virtualKeys = {
  f1: 112,
  f2: 113,
  f3: 114,
  f4: 115,
  f5: 116,
  f6: 117,
  f7: 118,
  f8: 119,
  f9: 120,
  f10: 121,
  f11: 122,
  f12: 123,
  scrolllock: 145,
  pause: 19,
  capslock: 20,
  space: 32,
};

export function vkForName(name) {
  const key = String(name || '').trim().toLowerCase();
  if (virtualKeys[key] !== undefined) return virtualKeys[key];
  if (/^f([1-9]|1[0-9]|2[0-4])$/.test(key)) return 111 + Number(key.slice(1));
  if (key.length === 1) {
    const code = key.toUpperCase().charCodeAt(0);
    if (code >= 48 && code <= 90) return code;
  }
  return null;
}

export function resolveHelperPath({ appRoot, resourcesPath, platform = process.platform } = {}) {
  if (platform !== 'win32') return null;
  const candidates = [];
  if (resourcesPath) candidates.push(join(resourcesPath, 'native', 'lume-native.exe'));
  if (appRoot) {
    candidates.push(join(appRoot, 'desktop', 'native', 'windows', 'lume-native.exe'));
    candidates.push(join(appRoot, 'native', 'lume-native.exe'));
  }
  for (const candidate of candidates) {
    if (existsSync(candidate)) return candidate;
  }
  return null;
}

export class NativeHelper extends EventEmitter {
  constructor({ exePath, timeoutMs = defaultTimeoutMs } = {}) {
    super();
    this.exePath = exePath || null;
    this.timeoutMs = timeoutMs;
    this.child = null;
    this.pending = new Map();
    this.nextId = 1;
    this.closed = false;
    this.lastError = null;
  }

  get available() {
    return Boolean(this.exePath && existsSync(this.exePath));
  }

  get running() {
    return Boolean(this.child && this.child.exitCode === null && !this.child.killed);
  }

  start() {
    if (!this.available) throw new Error('the Windows native helper is not built: expected lume-native.exe');
    if (this.running) return this;
    const child = spawn(this.exePath, ['serve'], { stdio: ['pipe', 'pipe', 'pipe'], windowsHide: true });
    this.child = child;
    const lines = createInterface({ input: child.stdout });
    lines.on('line', (line) => this.handleLine(line));
    child.stderr.on('data', (chunk) => {
      this.lastError = String(chunk).trim();
      this.emit('stderr', this.lastError);
    });
    child.on('exit', (code) => {
      this.child = null;
      for (const [, entry] of this.pending) entry.reject(new Error(`the native helper exited with code ${code}`));
      this.pending.clear();
      this.emit('exit', code);
      if (!this.closed) {
        setTimeout(() => {
          if (!this.closed && !this.running) {
            try {
              this.start();
            } catch {
              // a missing build is reported by available() instead of thrown here
            }
          }
        }, restartDelayMs).unref?.();
      }
    });
    child.on('error', (error) => {
      this.lastError = error.message;
      this.emit('error', error);
    });
    return this;
  }

  handleLine(line) {
    const text = line.trim();
    if (!text) return;
    let message;
    try {
      message = JSON.parse(text);
    } catch {
      this.emit('unparsed', text);
      return;
    }
    if (message.id && this.pending.has(message.id)) {
      const entry = this.pending.get(message.id);
      this.pending.delete(message.id);
      clearTimeout(entry.timer);
      if (message.evt === 'error') entry.reject(new Error(message.message || message.code || 'native helper error'));
      else entry.resolve(message);
      return;
    }
    if (message.evt === 'key') {
      this.emit('key', message);
      return;
    }
    this.emit('event', message);
  }

  request(command, timeoutMs = this.timeoutMs) {
    if (!this.running) this.start();
    const id = String(this.nextId++);
    const payload = { ...command, id };
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new Error(`the native helper did not answer ${command.cmd} within ${timeoutMs}ms`));
      }, timeoutMs);
      this.pending.set(id, { resolve, reject, timer });
      this.child.stdin.write(`${JSON.stringify(payload)}\n`, (error) => {
        if (error) {
          clearTimeout(timer);
          this.pending.delete(id);
          reject(error);
        }
      });
    });
  }

  ping() {
    return this.request({ cmd: 'ping' });
  }

  injectText(text, delayMs = 0) {
    return this.request({ cmd: 'inject', text: String(text), delay_ms: delayMs });
  }

  pressKeys(combo) {
    return this.request({ cmd: 'key', keys: String(combo) });
  }

  readFocus() {
    return this.request({ cmd: 'focus' });
  }

  watchKey(vk) {
    return this.request({ cmd: 'watch', vk: Number(vk) });
  }

  watchAllKeys() {
    return this.request({ cmd: 'watch', all: true });
  }

  unwatch() {
    return this.request({ cmd: 'unwatch' });
  }

  async clipboardGet() {
    const answer = await this.request({ cmd: 'clipboard', op: 'get' });
    return answer.text ?? '';
  }

  clipboardSet(text) {
    return this.request({ cmd: 'clipboard', op: 'set', text: String(text) });
  }

  dispose() {
    this.closed = true;
    if (this.child) {
      try {
        this.child.stdin.write('{"cmd":"quit"}\n');
      } catch {
        // the pipe may already be gone; kill below is enough
      }
      const child = this.child;
      setTimeout(() => {
        if (child.exitCode === null) child.kill();
      }, 500).unref?.();
    }
    this.child = null;
  }
}
