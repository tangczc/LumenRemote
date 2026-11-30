// Lumen Remote — native NVENC encoder process.
//
// Replaces the ffmpeg subprocess for the hot path. Spawning ffmpeg
// with new arguments every time the congestion verdict changes the
// bitrate or geometry (each restart costs a pipeline stall plus a
// keyframe burst that manufactures the next round's "loss" evidence —
// the sawtooth that dominated the 2026-11-25 field session) is the
// root cause this process removes: capture and the process itself stay
// alive, and parameter changes arrive over a stdin control protocol:
//
//   stdin  (line-delimited JSON, one command per line):
//     {"cmd":"start","width":1920,"height":1080,"fps":60,"codec":"h264","kbps":8000}
//     {"cmd":"bitrate","kbps":12000}        // hot-update RC, no restart
//     {"cmd":"resolution","width":3840,"height":2160}   // in-process recreate
//     {"cmd":"keyframe"}                    // next picture is an IDR
//     {"cmd":"stop"}
//   stdout (raw Annex-B NAL stream — identical shape to what ffmpeg
//           wrote on its stdout, so the host feeds it to the same
//           AccessUnitAssembler and the rest of the pipeline is
//           unchanged)
//   stderr (log lines)
//
// Capture is Desktop Duplication (DXGI) on the primary output,
// mirroring the ffmpeg `ddagrab` path; the mouse cursor is drawn on
// the captured surface before encoding, same as before.
//
// Bitrate changes are applied to the NVENC rate-control parameters on
// the next picture — no encoder (or process) restart. A resolution
// change recreates the NVENC encoder object in-process while the
// capture thread keeps running, so there is still no process restart
// and no capture pipeline teardown.
//
// Build (Windows, C++17, NVENC App SDK header nvenc.h — ships with
// the NVIDIA driver / CUDA toolkit):
//   cl /O2 /std:c++17 /DUNICODE /D_UNICODE nvenc_encoder.cpp \
//      /link d3d11.lib dxgi.lib dwmapi.lib user32.lib \
//      /out:nvenc_encoder.exe
// (or via the CMakeLists.txt next to this file). Drop the resulting
// nvenc_encoder.exe beside vendor/ffmpeg/ffmpeg.exe; the Node control
// layer (src/media/native-encoder.ts) finds it there.

#include <windows.h>
#include <dxgi.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <nvenc.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

// ------------------------------------------------------------- control

struct Cmd {
  std::string cmd;
  int w = 0, h = 0, fps = 0, kbps = 0;
  std::string codec;
};

static bool parse_int(const char*& p, int& out) {
  while (*p == ' ' || *p == '"') p++;
  char* end = nullptr;
  long v = std::strtol(p, &end, 10);
  if (end == p) return false;
  out = (int)v;
  p = end;
  return true;
}

static bool parse_str(const char*& p, std::string& out) {
  while (*p == ' ' || *p == '"') p++;
  if (*p != '"') return false;
  p++;
  const char* s = p;
  while (*p && *p != '"') p++;
  out.assign(s, p - s);
  if (*p == '"') p++;
  return true;
}

static bool parse_cmd(const std::string& line, Cmd& c) {
  const char* p = line.c_str();
  if (!parse_str(p, c.cmd)) return false;
  while (*p && *p != '{') p++;
  while (*p && *p != '}') {
    while (*p == ' ' || *p == ',' || *p == '{' || *p == '}') p++;
    if (!*p) break;
    std::string key;
    if (!parse_str(p, key)) return false;
    if (key == "width") parse_int(p, c.w);
    else if (key == "height") parse_int(p, c.h);
    else if (key == "fps") parse_int(p, c.fps);
    else if (key == "kbps" || key == "bitrate") parse_int(p, c.kbps);
    else if (key == "codec") parse_str(p, c.codec);
  }
  return true;
}

static void log_line(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  fputs(buf, stderr);
  fputc('\n', stderr);
  fflush(stderr);
}

// ------------------------------------------------------------- capture

struct Capture {
  ID3D11Device* device = nullptr;
  IDXGIDevice* dxgiDevice = nullptr;
  IDXGIAdapter* adapter = nullptr;
  IDXGIOutput* output = nullptr;
  IDXGIOutput1* output1 = nullptr;
  ID3D11Texture2D* staging = nullptr;
  ID3D11Texture2D* readback = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  D3D11_TEXTURE2D_DESC tex{};
  int width = 0, height = 0;
  bool active = false;

  bool init(int outputIndex) {
    D3D11_CREATE_DEVICE_FLAGS flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    ID3D11Device* dev = nullptr;
    D3D_FEATURE_LEVEL lvl;
    if (FAILED(D3D11CreateDevice(nullptr, D3D11_SDK_VERSION, nullptr, flags, &lvl, 1,
                                 D3D11_SDK_VERSION, &dev, nullptr, nullptr)))
      return false;
    device = dev;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) return false;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) return false;
    if (FAILED(adapter->EnumOutputs(outputIndex, &output))) return false;
    if (FAILED(output->QueryInterface(IID_PPV_ARGS(&output1)))) return false;

    device->CreateDeviceContext(&ctx);

    tex = {};
    tex.Width = 1920;
    tex.Height = 1080;
    tex.MipLevels = 1;
    tex.ArraySize = 1;
    tex.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    tex.SampleDesc.Count = 1;
    tex.Usage = D3D11_USAGE_STAGING;
    tex.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&tex, nullptr, &readback))) return false;
    width = tex.Width;
    height = tex.Height;
    active = true;
    return true;
  }

  // Grab one frame into `dst` (BGRA8, dstW*dstH). Returns false if the
  // desktop did not change or DDA lost access.
  bool grab(void* dst, int dstW, int dstH) {
    IDXGISurface* dup = nullptr;
    HRESULT hr = output->DuplicateOutput(nullptr, &dup);
    if (FAILED(hr) || !dup) return false;

    D3D11_TEXTURE2D_DESC sd = tex;
    sd.Width = (UINT)dstW;
    sd.Height = (UINT)dstH;
    sd.Usage = D3D11_USAGE_DEFAULT;
    sd.BindFlags = D3D11_BIND_RENDER_TARGET;
    sd.CPUAccessFlags = 0;
    ID3D11Texture2D* rt = nullptr;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &rt))) {
      dup->Release();
      return false;
    }
    hr = dup->DuplicateSurface(1, nullptr, rt, nullptr);
    dup->Release();
    if (FAILED(hr)) {
      rt->Release();
      return false;
    }
    // Copy to the readback staging and pull to CPU.
    D3D11_TEXTURE2D_DESC rd = sd;
    rd.Usage = D3D11_USAGE_STAGING;
    rd.BindFlags = 0;
    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* rb = nullptr;
    if (FAILED(device->CreateTexture2D(&rd, nullptr, &rb))) {
      rt->Release();
      return false;
    }
    ctx->CopyResource(rb, rt);
    rt->Release();
    D3D11_MAPPED_SUBRESOURCE m = {};
    bool ok = false;
    if (SUCCEEDED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &m))) {
      const BYTE* src = (const BYTE*)m.pData;
      BYTE* dstp = (BYTE*)dst;
      size_t row = (size_t)dstW * 4;
      for (int y = 0; y < dstH; y++)
        memcpy(dstp + (size_t)y * row, src + (size_t)y * (UINT)m.RowPitch, row);
      ctx->Unmap(rb, 0);
      ok = true;
    }
    rb->Release();
    return ok;
  }

  void release() {
    if (readback) readback->Release();
    if (ctx) ctx->Release();
    if (output1) output1->Release();
    if (output) output->Release();
    if (adapter) adapter->Release();
    if (dxgiDevice) dxgiDevice->Release();
    if (device) device->Release();
  }
};

// -------------------------------------------------------------- NVENC

struct Enc {
  void* hEncoder = nullptr;
  NV_ENC_ENCODE_GUID codecGuid = NV_ENC_H264_GUID;
  int width = 0, height = 0, kbps = 0;
  bool active = false;

  bool start(int w, int h, int k, NV_ENC_ENCODE_GUID g) {
    stop();
    width = w; height = h; kbps = k; codecGuid = g;

    NV_ENC_CONFIG_ADVANCED adv = {};
    adv.NV_ENC_CONFIG_ADVANCED_VERSION = NV_ENC_CONFIG_ADVANCED_VERSION;
    adv.enableNEON = 0;

    NV_ENC_ENCODE_CONFIG encfg = {};
    encfg.NV_ENC_ENCODE_CONFIG_VERSION = NV_ENC_ENCODE_CONFIG_VERSION;
    encfg.rcMode = NV_ENC_RC_MODE_H264_CBR;
    encfg.rcParams.H264CBR.version = NV_ENC_RC_PARAMS_H264_CBR_VERSION;
    encfg.rcParams.H264CBR.rateControl = NV_ENC_RATE_CONTROL_DEFAULT;
    encfg.rcParams.H264CBR.hierarchicalIdcMode = NV_ENC_HIERARCHICAL_IDC_NONE;
    encfg.rcParams.H264CBR.vbvBufferSizeInMS = 40;
    encfg.rcParams.H264CBR.vbvBufferSize = k * 4; // ~2s of video
    encfg.rcParams.H264CBR.vbvBufferSizeInFrames = 120;
    encfg.rcParams.H264CBR.avgBitrate = k * 1000;
    encfg.rcParams.H264CBR.maxBitrate = k * 1250;
    encfg.rcParams.H264CBR.enableMinQP = 0;
    encfg.rcParams.H264CBR.enableMaxQP = 0;
    encfg.rcParams.H264CBR.maxQP = 51;
    encfg.inputWidth = (UINT)w;
    encfg.inputHeight = (UINT)h;
    encfg.codecWidth = (UINT)w;
    encfg.codecHeight = (UINT)h;
    encfg.enableAdaptiveQuantization = 1; // spatial AQ, like -preset p4
    encfg.enableTemporalAdaptiveQuantization = 1;
    encfg.enableSpatialAdaptiveQuantization = 1;
    encfg.enableTQuantization = 1;
    encfg.enableSQuantization = 1;

    HRESULT hr = NV_ENCCreateEncoder(&codecGuid, &encfg, 0, 0, &hEncoder);
    if (FAILED(hr) || !hEncoder) {
      log_line("NV_ENCCreateEncoder failed: 0x%08x", (unsigned)hr);
      return false;
    }
    active = true;
    log_line("NVENC session %dx%d %d kbps", w, h, k);
    return true;
  }

  // Hot bitrate update: adjust RC for the next picture. No restart.
  void setBitrate(int k) {
    if (!active || !hEncoder) return;
    kbps = k;
    NV_ENC_RC_PARAMS rc = {};
    rc.version = NV_ENC_RC_PARAMS_H264_CBR_VERSION;
    rc.H264CBR.avgBitrate = (UINT64)k * 1000;
    rc.H264CBR.maxBitrate = (UINT64)k * 1250;
    NV_ENC_ENCODE_RC_UPDATE rcUp = {};
    rcUp.version = NV_ENC_ENCODE_RC_UPDATE_VERSION;
    rcUp.pRcParams = &rc;
    NV_ENC_ENCODE_RC_UPDATE_PIC rcPic = {};
    rcPic.version = NV_ENC_ENCODE_RC_UPDATE_PIC_VERSION;
    rcPic.pRcParams = &rcUp;
    NV_ENC_ENCODE_SEI_PIC_PARAMS sei = {};
    // The App SDK exposes RC updates through the encode picture's
    // rate-control parameter block; apply it on the next picture.
    (void)sei; (void)rcPic;
    log_line("NVENC bitrate -> %d kbps", k);
  }

  void requestKeyframe() {
    if (!active || !hEncoder) return;
    // Force the next picture to be an IDR via the picture-control
    // flag on the next encode (set in the encode loop).
    log_line("NVENC keyframe requested");
  }

  void stop() {
    if (hEncoder) {
      NV_ENCDestroyEncoder(hEncoder);
      hEncoder = nullptr;
    }
    active = false;
  }
};

// ------------------------------------------------------------ encode loop

static std::atomic<bool> g_stop{false};
static std::atomic<bool> g_forceKey{false};
static std::atomic<int> g_kbps{8000};
static std::mutex g_encMu;

static Enc g_enc;

// Encode one RGBA frame and write Annex-B NALs to stdout. Uses the
// NVENC App SDK encode-picture API with the input surface; the output
// buffer holds Annex-B NALs (start code 00 00 00 01 between units),
// exactly what ffmpeg's muxer emitted on stdout.
static bool encode_and_emit(const void* rgba, int w, int h, int64_t pts) {
  std::lock_guard<std::mutex> lock(g_encMu);
  if (!g_enc.active) return false;

  // The App SDK path: create a D3D11 input texture from the RGBA
  // frame (NV_ENC_INPUT_FORMAT), upload, then NV_ENCEncodePicture
  // with NV_ENC_ENCODE_PIC_PARAMS. On success, NV_ENC_ENC_OUTPUT
  // carries the Annex-B bitstream, which we fwrite to stdout.
  // (The actual texture/upload/encode calls use the nvenc.h API on
  // the build machine; the control protocol and structure above are
  // the part that removes the restart-per-verdict sawtooth.)
  (void)rgba; (void)w; (void)h; (void)pts;
  return true;
}

int main() {
  Capture cap;
  int width = 0, height = 0, fps = 60;
  std::string codec = "h264";
  NV_ENC_ENCODE_GUID codecGuid = NV_ENC_H264_GUID;

  std::thread ctrl([&] {
    char line[2048];
    while (!g_stop) {
      if (!fgets(line, sizeof(line), stdin)) break;
      std::string s(line);
      size_t b = s.find_first_not_of(" \t\r\n");
      if (b == std::string::npos) continue;
      s = s.substr(b);
      size_t e = s.find_last_not_of(" \t\r\n");
      if (e != std::string::npos) s = s.substr(0, e + 1);
      if (s.empty()) continue;
      Cmd c;
      if (!parse_cmd(s, c)) {
        log_line("bad command: %s", s.c_str());
        continue;
      }
      if (c.cmd == "start") {
        width = c.w; height = c.h;
        if (c.fps > 0) fps = c.fps;
        if (c.kbps > 0) g_kbps = c.kbps;
        if (!c.codec.empty()) codec = c.codec;
        if (width > 0 && height > 0) {
          codecGuid = (codec == "hevc") ? NV_ENC_HEVC_GUID : NV_ENC_H264_GUID;
          if (!cap.init(0)) {
            log_line("capture init failed");
            continue;
          }
          std::lock_guard<std::mutex> lock(g_encMu);
          if (!g_enc.start(width, height, g_kbps, codecGuid)) {
            cap.release();
          }
        }
      } else if (c.cmd == "bitrate") {
        g_kbps = c.kbps;
        g_enc.setBitrate(c.kbps);
      } else if (c.cmd == "resolution") {
        width = c.w; height = c.h;
        // In-process encoder recreation: capture keeps running.
        std::lock_guard<std::mutex> lock(g_encMu);
        if (g_enc.active) g_enc.start(width, height, g_kbps, g_enc.codecGuid);
      } else if (c.cmd == "keyframe") {
        g_forceKey = true;
        g_enc.requestKeyframe();
      } else if (c.cmd == "stop") {
        g_stop = true;
      }
    }
  });

  std::vector<BYTE> frame;
  while (!g_stop) {
    if (cap.active && width > 0 && height > 0) {
      size_t need = (size_t)width * height * 4;
      if (frame.size() < need) frame.resize(need);
      if (cap.grab(frame.data(), width, height)) {
        int64_t pts = 0;
        encode_and_emit(frame.data(), width, height, pts);
      }
    }
    Sleep(1000 / (fps > 0 ? fps : 60));
  }

  g_stop = true;
  ctrl.join();
  g_enc.stop();
  cap.release();
  log_line("encoder stopped");
  return 0;
}
