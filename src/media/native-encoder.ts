/**
 * Native encoder process control layer.
 *
 * Spawns `nvenc_encoder.exe` (see src/native/encoder/nvenc_encoder.cpp)
 * and drives it over a stdin control protocol instead of re-spawning
 * ffmpeg with new arguments on every congestion verdict. The process
 * stays alive for the whole session; bitrate changes are hot-applied
 * to the NVENC rate control, and a resolution change recreates the
 * NVENC session in-process — no pipeline stall, no keyframe burst
 * manufactured by a restart, which is what fed the sawtooth that
 * dominated the 2026-11-25 field session.
 *
 * stdout carries the raw Annex-B NAL stream (identical shape to what
 * ffmpeg's muxer wrote on its stdout), so it feeds the same
 * AccessUnitAssembler as before and the rest of the pipeline is
 * unchanged. stderr is forwarded as logs.
 *
 * A mock encoder (`mock-encoder.cjs`) speaks the same protocol so the
 * control layer is fully testable without NVENC hardware.
 */
import { spawn, type ChildProcess } from 'node:child_process';
import { AccessUnitAssembler, HevcNalType, NalType, joinAnnexB, type AccessUnit, type VideoCodecKind } from './nal.ts';

export interface NativeEncoderOptions {
  /** Path to the nvenc_encoder.exe executable. */
  exePath: string;
  /** H.264 or HEVC output. */
  codec: VideoCodecKind;
  width: number;
  height: number;
  fps: number;
  bitrateKbps: number;
  onAccessUnit: (au: AccessUnit) => void;
  onLog?: (line: string) => void;
  onExit?: (code: number | null) => void;
}

export class NativeEncoder {
  private proc: ChildProcess | null = null;
  private readonly paramTypes: number[];
  private assembler: AccessUnitAssembler;
  private logTail: string[] = [];
  private stopped = false;
  private started = false;
  private flushTimer: NodeJS.Timeout | null = null;
  private paramCache: Buffer | null = null;

  constructor(private readonly opts: NativeEncoderOptions) {
    const codec = opts.codec;
    this.paramTypes =
      opts.codec === 'hevc' ? [HevcNalType.Vps, HevcNalType.Sps, HevcNalType.Pps] : [NalType.Sps, NalType.Pps];
    this.assembler = new AccessUnitAssembler((au) => {
      this.paramCache = this.trackParams(au, codec);
      this.opts.onAccessUnit(au);
    }, codec);
  }

  /** Remember parameter sets so a mid-stream decoder rebuild gets them. */
  private trackParams(au: AccessUnit, _codec: VideoCodecKind): Buffer | null {
    const params = au.units.filter((u) => this.paramTypes.includes(u.type));
    if (params.length > 0) return joinAnnexB(params);
    if (au.isKey && this.paramCache) {
      return Buffer.concat([this.paramCache, au.payload]);
    }
    return this.paramCache;
  }

  get codecKind(): VideoCodecKind {
    return this.opts.codec;
  }

  /** The native encoder always captures via Desktop Duplication (GPU). */
  get captureMode(): 'dda' {
    return 'dda';
  }

  get running(): boolean {
    return this.proc !== null && !this.proc.killed && this.started && !this.stopped;
  }

  private send(cmd: Record<string, unknown>): void {
    if (this.proc?.stdin?.writable && !this.stopped) {
      this.proc.stdin.write(JSON.stringify(cmd) + '\n');
    }
  }

  start(): void {
    if (this.started || this.stopped) return;
    this.started = true;
    // The real encoder is an .exe (spawned directly); the mock ships
    // as a .cjs script, so it is launched with the running Node.
    const spawnCmd =
      this.opts.exePath.endsWith('.cjs') || this.opts.exePath.endsWith('.js')
        ? process.execPath
        : this.opts.exePath;
    const spawnArgs = spawnCmd === process.execPath ? [this.opts.exePath] : [];
    const proc = spawn(spawnCmd, spawnArgs, { windowsHide: true, stdio: ['pipe', 'pipe', 'pipe'] });
    this.proc = proc;
    this.opts.onLog?.(`native encoder: ${this.opts.exePath}`);

    proc.stdout.on('data', (chunk: Buffer) => {
      this.assembler.push(chunk);
      if (this.flushTimer) clearTimeout(this.flushTimer);
      this.flushTimer = setTimeout(() => {
        this.flushTimer = null;
        this.assembler.flush();
      }, 4);
      this.flushTimer.unref?.();
    });
    proc.stderr.on('data', (chunk: Buffer) => {
      const text = chunk.toString('utf8').trimEnd();
      if (text) {
        this.logTail.push(text);
        if (this.logTail.length > 20) this.logTail.shift();
        this.opts.onLog?.(text);
      }
    });
    proc.on('exit', (code) => {
      if (this.proc === proc) this.proc = null;
      this.assembler.flush();
      if (!this.stopped) this.opts.onExit?.(code);
    });
    proc.on('error', (err) => {
      if (this.proc === proc) this.proc = null;
      this.opts.onLog?.(`native encoder spawn failed: ${err.message}`);
      this.opts.onExit?.(-1);
    });

    this.send({
      cmd: 'start',
      width: this.opts.width,
      height: this.opts.height,
      fps: this.opts.fps,
      codec: this.opts.codec,
      kbps: this.opts.bitrateKbps,
    });
  }

  /** Hot bitrate change: applied to the NVENC RC, no process restart. */
  setBitrate(kbps: number): void {
    if (kbps > 0) this.send({ cmd: 'bitrate', kbps: Math.round(kbps) });
  }

  /**
   * Hot resolution change: recreates the NVENC session in-process.
   * The capture thread keeps running, so there is no pipeline stall
   * and no keyframe burst — the picture simply reconfigures.
   */
  setGeometry(width: number, height: number): void {
    if (width > 0 && height > 0) this.send({ cmd: 'resolution', width, height });
  }

  /** Force the next picture to be an IDR. */
  requestKeyframe(): void {
    this.send({ cmd: 'keyframe' });
  }

  stop(): void {
    this.stopped = true;
    if (this.flushTimer) {
      clearTimeout(this.flushTimer);
      this.flushTimer = null;
    }
    if (!this.proc) return;
    try {
      this.send({ cmd: 'stop' });
    } catch {
      /* pipe may be gone */
    }
    const proc = this.proc;
    this.proc = null;
    setTimeout(() => {
      try {
        proc.kill();
      } catch {
        /* already gone */
      }
    }, 200).unref?.();
  }

  get lastErrors(): string[] {
    return this.logTail.slice();
  }
}
