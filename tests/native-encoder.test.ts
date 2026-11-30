import { test, describe } from 'node:test';
import assert from 'node:assert/strict';
import { join } from 'node:path';
import { NativeEncoder } from '../src/media/native-encoder.ts';

const MOCK = join(process.cwd(), 'src/native/encoder/mock-encoder.cjs');

function collect() {
  const au: any[] = [];
  const logs: string[] = [];
  const enc = new NativeEncoder({
    exePath: MOCK,
    codec: 'h264',
    width: 1920,
    height: 1080,
    fps: 60,
    bitrateKbps: 8000,
    onAccessUnit: (u) => au.push(u),
    onLog: (l) => logs.push(l),
  });
  return { enc, au, logs };
}

describe('native encoder control layer', () => {
  test('emits an H.264 stream and stays alive across hot changes', async () => {
    const { enc, au, logs } = collect();
    enc.start();
    // Wait for the first access units (mock emits ~60fps).
    await new Promise((r) => setTimeout(r, 250));
    assert.ok(au.length > 0, 'should receive access units');
    const firstKbps = enc.running;

    // Hot bitrate change: process must NOT restart.
    enc.setBitrate(20000);
    await new Promise((r) => setTimeout(r, 100));
    assert.ok(enc.running, 'encoder must stay running after hot bitrate change');

    // Hot geometry change: still no restart.
    enc.setGeometry(3840, 2160);
    await new Promise((r) => setTimeout(r, 100));
    assert.ok(enc.running, 'encoder must stay running after hot geometry change');

    // Keyframe request still keeps it alive.
    enc.requestKeyframe();
    await new Promise((r) => setTimeout(r, 100));
    assert.ok(enc.running, 'encoder must stay running after keyframe request');

    // The mock logs confirm the commands arrived and were applied.
    const logText = logs.join('\n');
    assert.match(logText, /bitrate -> 20000/);
    assert.match(logText, /resolution -> 3840x2160/);
    assert.match(logText, /keyframe requested/);
    assert.ok(firstKbps, 'was running');

    enc.stop();
    await new Promise((r) => setTimeout(r, 300));
  });

  test('stop terminates the process', async () => {
    const { enc } = collect();
    enc.start();
    await new Promise((r) => setTimeout(r, 150));
    enc.stop();
    await new Promise((r) => setTimeout(r, 400));
    assert.ok(!enc.running, 'must not be running after stop');
  });
});
