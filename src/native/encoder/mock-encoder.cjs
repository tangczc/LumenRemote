/**
 * Mock native encoder — speaks the exact nvenc_encoder.exe control
 * protocol (stdin line-delimited JSON, stdout Annex-B NAL stream) so
 * the NativeEncoder control layer is testable without NVENC hardware.
 *
 * It emits a valid H.264 Annex-B stream: an SPS/PPS pair and a
 * keyframe (IDR) per "keyframe" command, plus P-frames sized to the
 * requested bitrate. The control behaviour (hot bitrate / geometry /
 * keyframe, no process restart) is what the tests exercise.
 */
'use strict';

// Minimal H.264 SPS/PPS + a tiny IDR slice, enough for the
// AccessUnitAssembler to parse NAL types and the tests to assert
// on the control protocol.
const SPS = Buffer.from([
  0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00,
]);
const PPS = Buffer.from([0x68, 0xce, 0x38, 0x80]);
const IDR = Buffer.from([
  0x65, 0x88, 0x84, 0x00, 0x88, 0x84, 0x00, 0x88, 0x84, 0x00, 0x88, 0x84, 0x00, 0x88, 0x84, 0x00,
]);
const P = Buffer.from([
  0x41, 0x88, 0x84, 0x00, 0x88, 0x84, 0x00, 0x88, 0x84, 0x00, 0x88, 0x84, 0x00, 0x88, 0x84, 0x00,
]);

function annexB(units) {
  const parts = [];
  for (const u of units) {
    parts.push(Buffer.from([0, 0, 0, 1]));
    parts.push(u);
  }
  return Buffer.concat(parts);
}

function write(cmd) {
  process.stdout.write(JSON.stringify(cmd) + '\n');
}

let state = { started: false, kbps: 0, width: 0, height: 0, forceKey: false, frames: 0 };
let frameTimer = null;

function emit() {
  if (!state.started) return;
  state.frames++;
  const units = [];
  if (state.forceKey || state.frames === 1) {
    units.push(SPS, PPS, IDR);
    state.forceKey = false;
  } else {
    units.push(P);
  }
  // Scale the emitted payload toward the requested bitrate so tests
  // can observe that a bitrate change takes effect without a restart.
  const payload = Buffer.concat([units[0], Buffer.alloc(Math.min(256, Math.max(8, state.kbps / 40)), state.frames & 0xff)]);
  process.stdout.write(annexB(units.length === 1 ? [payload] : units));
  if (frameTimer) clearTimeout(frameTimer);
  frameTimer = setTimeout(emit, 1000 / 60);
  frameTimer.unref?.();
}

process.stdin.setEncoding('utf8');
let lineBuf = '';
process.stdin.on('data', (chunk) => {
  lineBuf += chunk;
  let idx;
  while ((idx = lineBuf.indexOf('\n')) >= 0) {
    const line = lineBuf.slice(0, idx).trim();
    lineBuf = lineBuf.slice(idx + 1);
    if (!line) continue;
    let cmd;
    try {
      cmd = JSON.parse(line);
    } catch {
      process.stderr.write(`mock: bad command: ${line}\n`);
      continue;
    }
    if (cmd.cmd === 'start') {
      state = {
        started: true,
        kbps: cmd.kbps || 8000,
        width: cmd.width || 1920,
        height: cmd.height || 1080,
        forceKey: false,
        frames: 0,
      };
      process.stderr.write(`mock: started ${state.width}x${state.height} ${state.kbps} kbps\n`);
      emit();
    } else if (cmd.cmd === 'bitrate') {
      state.kbps = cmd.kbps || 0;
      process.stderr.write(`mock: bitrate -> ${state.kbps} kbps (no restart)\n`);
    } else if (cmd.cmd === 'resolution') {
      state.width = cmd.width || state.width;
      state.height = cmd.height || state.height;
      process.stderr.write(`mock: resolution -> ${state.width}x${state.height} (no restart)\n`);
    } else if (cmd.cmd === 'keyframe') {
      state.forceKey = true;
      process.stderr.write('mock: keyframe requested\n');
    } else if (cmd.cmd === 'stop') {
      if (frameTimer) clearTimeout(frameTimer);
      state.started = false;
      process.stderr.write('mock: stopped\n');
      process.exit(0);
    }
  }
});

process.stderr.write('mock: ready\n');
