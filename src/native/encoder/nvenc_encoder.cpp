// Lumen Remote — native NVENC encoder process (real implementation).
//
// Replaces the ffmpeg subprocess for the hot path. Spawning ffmpeg with new
// arguments every time the congestion verdict changes the bitrate or geometry
// costs a pipeline stall plus a keyframe burst — and that keyframe burst is
// itself read as "loss" by the next receiver report, which is the sawtooth
// that dominated the 2026-11-25 field session. Here the process, the D3D11
// device and the Desktop Duplication session all stay alive:
//
//   stdin  (line-delimited JSON, one command per line):
//     {"cmd":"start","width":1920,"height":1080,"fps":60,"codec":"h264","kbps":8000}
//     {"cmd":"bitrate","kbps":12000}                    // hot RC update
//     {"cmd":"resolution","width":2560,"height":1440}    // in-process recreate
//     {"cmd":"keyframe"}                                // next picture is an IDR
//     {"cmd":"stop"}
//   stdout (raw Annex-B NAL stream — the same shape ffmpeg's muxer wrote, so
//           the Node side feeds it to the same AccessUnitAssembler)
//   stderr (log lines)
//
// Pipeline: DXGI Desktop Duplication (BGRA) -> optional D3D11 VideoProcessor
// scale to the requested geometry -> NVENC (H.264 or HEVC, CBR, no B frames,
// SPS/PPS repeated on every IDR). The cursor is not baked in, matching the
// ffmpeg `draw_mouse=0` path: the controller draws its own pointer locally.
//
// Build: see scripts/build-native.ps1 (MinGW g++ or MSVC). nvEncodeAPI.h is
// NVIDIA's header redistributed by github.com/FFmpeg/nv-codec-headers;
// nvEncodeAPI64.dll ships with the NVIDIA driver, so nothing links the SDK.

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <fcntl.h>
#include <io.h>
#include <nvEncodeAPI.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace {

void log_line(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  fputs(buf, stderr);
  fputc('\n', stderr);
  fflush(stderr);
}

int64_t now_us() {
  using namespace std::chrono;
  return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

// ------------------------------------------------------------------ control

struct Control {
  std::mutex mu;
  bool stop = false;
  bool recreate = false;     // geometry / codec changed -> rebuild the session
  bool reconfigure = false;  // bitrate changed -> hot RC update
  bool forceKey = false;
  int width = 0;
  int height = 0;
  int fps = 60;
  int kbps = 8000;
  std::string codec = "h264";
};

Control g_ctl;

/** Reads `"key": value` out of one command line; enough for our protocol. */
std::string json_value(const std::string& line, const char* key, const std::string& fallback = "") {
  const std::string needle = std::string("\"") + key + "\"";
  size_t at = line.find(needle);
  if (at == std::string::npos) return fallback;
  at = line.find(':', at + needle.size());
  if (at == std::string::npos) return fallback;
  at++;
  while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) at++;
  if (at < line.size() && line[at] == '"') {
    const size_t end = line.find('"', at + 1);
    if (end == std::string::npos) return fallback;
    return line.substr(at + 1, end - at - 1);
  }
  size_t end = at;
  while (end < line.size() && line[end] != ',' && line[end] != '}' && line[end] != ' ') end++;
  if (end == at) return fallback;
  return line.substr(at, end - at);
}

int json_int(const std::string& line, const char* key, int fallback = 0) {
  const std::string raw = json_value(line, key);
  if (raw.empty()) return fallback;
  return atoi(raw.c_str());
}

void control_thread() {
  char line[2048];
  while (fgets(line, sizeof(line), stdin)) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    if (s.empty()) continue;
    const std::string cmd = json_value(s, "cmd");
    if (cmd.empty()) {
      log_line("bad command: %s", s.c_str());
      continue;
    }
    std::lock_guard<std::mutex> lock(g_ctl.mu);
    if (cmd == "start") {
      const int w = json_int(s, "width");
      const int h = json_int(s, "height");
      const int fps = json_int(s, "fps");
      const int kbps = json_int(s, "kbps", json_int(s, "bitrate"));
      const std::string codec = json_value(s, "codec", "h264");
      if (w > 0 && h > 0) {
        g_ctl.width = w;
        g_ctl.height = h;
      }
      if (fps > 0) g_ctl.fps = fps;
      if (kbps > 0) g_ctl.kbps = kbps;
      if (!codec.empty()) g_ctl.codec = codec;
      g_ctl.recreate = true;
    } else if (cmd == "bitrate") {
      const int kbps = json_int(s, "kbps", json_int(s, "bitrate"));
      if (kbps > 0) {
        g_ctl.kbps = kbps;
        g_ctl.reconfigure = true;
      }
    } else if (cmd == "resolution") {
      const int w = json_int(s, "width");
      const int h = json_int(s, "height");
      if (w > 0 && h > 0) {
        g_ctl.width = w;
        g_ctl.height = h;
        g_ctl.recreate = true;
      }
    } else if (cmd == "keyframe") {
      g_ctl.forceKey = true;
    } else if (cmd == "stop") {
      g_ctl.stop = true;
    } else {
      log_line("unknown command: %s", cmd.c_str());
    }
  }
  // stdin closed: whoever drives us is gone, so must we be.
  std::lock_guard<std::mutex> lock(g_ctl.mu);
  g_ctl.stop = true;
}

// ---------------------------------------------------------------------- GPU

struct Gpu {
  ID3D11Device* device = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  IDXGIAdapter* adapter = nullptr;
  IDXGIOutput* output = nullptr;
  IDXGIOutput1* output1 = nullptr;
  IDXGIOutputDuplication* duplication = nullptr;

  /** Desktop-sized copy of the last duplicated frame (BGRA). */
  ID3D11Texture2D* captured = nullptr;
  int desktopW = 0;
  int desktopH = 0;

  /** Scaler, built only when the target geometry differs from the desktop. */
  ID3D11VideoDevice* videoDevice = nullptr;
  ID3D11VideoContext* videoContext = nullptr;
  ID3D11VideoProcessorEnumerator* vpEnum = nullptr;
  ID3D11VideoProcessor* vp = nullptr;
  ID3D11VideoProcessorInputView* vpIn = nullptr;
  ID3D11VideoProcessorOutputView* vpOut = nullptr;

  bool init() {
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
    D3D_FEATURE_LEVEL got{};
    const HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
        (UINT)(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION, &device, &got, &ctx);
    if (FAILED(hr) || !device) {
      log_line("D3D11CreateDevice failed: 0x%08lx", (unsigned long)hr);
      return false;
    }

    IDXGIDevice* dxgiDevice = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice)) || !dxgiDevice) {
      log_line("QueryInterface(IDXGIDevice) failed");
      return false;
    }
    const HRESULT adapterHr = dxgiDevice->GetAdapter(&adapter);
    dxgiDevice->Release();
    if (FAILED(adapterHr) || !adapter) {
      log_line("GetAdapter failed: 0x%08lx", (unsigned long)adapterHr);
      return false;
    }
    if (FAILED(adapter->EnumOutputs(0, &output)) || !output) {
      log_line("EnumOutputs(0) failed: no display to capture");
      return false;
    }
    if (FAILED(output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1)) || !output1) {
      log_line("QueryInterface(IDXGIOutput1) failed");
      return false;
    }
    return true;
  }

  bool start_duplication() {
    if (duplication) {
      duplication->Release();
      duplication = nullptr;
    }
    const HRESULT hr = output1->DuplicateOutput(device, &duplication);
    if (FAILED(hr) || !duplication) {
      log_line("DuplicateOutput failed: 0x%08lx", (unsigned long)hr);
      return false;
    }
    DXGI_OUTDUPL_DESC desc{};
    duplication->GetDesc(&desc);
    desktopW = (int)desc.ModeDesc.Width;
    desktopH = (int)desc.ModeDesc.Height;
    log_line("desktop %dx%d", desktopW, desktopH);
    return true;
  }

  bool ensure_capture_texture() {
    if (captured) return true;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = (UINT)desktopW;
    d.Height = (UINT)desktopH;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    const HRESULT hr = device->CreateTexture2D(&d, nullptr, &captured);
    if (FAILED(hr) || !captured) {
      log_line("CreateTexture2D(capture %dx%d) failed: 0x%08lx", desktopW, desktopH, (unsigned long)hr);
      return false;
    }
    return true;
  }

  /**
   * Pulls one frame out of Desktop Duplication into `captured`.
   * 1 = new frame, 0 = timeout/pointer-only, -1 = ACCESS_LOST.
   */
  int grab(uint32_t timeoutMs) {
    if (!duplication) return -1;
    IDXGIResource* res = nullptr;
    DXGI_OUTDUPL_FRAME_INFO info{};
    const HRESULT hr = duplication->AcquireNextFrame(timeoutMs, &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
    if (hr == DXGI_ERROR_ACCESS_LOST) return -1;
    if (FAILED(hr) || !res) {
      log_line("AcquireNextFrame failed: 0x%08lx", (unsigned long)hr);
      return 0;
    }
    ID3D11Texture2D* tex = nullptr;
    const HRESULT texHr = res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex);
    res->Release();
    if (SUCCEEDED(texHr) && tex && captured) ctx->CopyResource(captured, tex);
    if (tex) tex->Release();
    duplication->ReleaseFrame();
    return SUCCEEDED(texHr) ? 1 : 0;
  }

  /** Builds the scaler for desktopW×desktopH -> dstW×dstH. */
  bool prepare_scaler(int dstW, int dstH) {
    release_scaler();
    if (FAILED(device->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&videoDevice)) || !videoDevice) {
      log_line("ID3D11VideoDevice unavailable; cannot scale");
      return false;
    }
    if (FAILED(ctx->QueryInterface(__uuidof(ID3D11VideoContext), (void**)&videoContext)) || !videoContext) {
      log_line("ID3D11VideoContext unavailable; cannot scale");
      return false;
    }
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = (UINT)desktopW;
    cd.InputHeight = (UINT)desktopH;
    cd.OutputWidth = (UINT)dstW;
    cd.OutputHeight = (UINT)dstH;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&cd, &vpEnum)) || !vpEnum) {
      log_line("CreateVideoProcessorEnumerator failed");
      return false;
    }
    if (FAILED(videoDevice->CreateVideoProcessor(vpEnum, 0, &vp)) || !vp) {
      log_line("CreateVideoProcessor failed");
      return false;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
    iv.FourCC = 0;
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    if (FAILED(videoDevice->CreateVideoProcessorInputView(captured, vpEnum, &iv, &vpIn)) || !vpIn) {
      log_line("CreateVideoProcessorInputView failed");
      return false;
    }
    videoContext->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    videoContext->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);
    return true;
  }

  bool prepare_output(ID3D11Texture2D* dst) {
    if (vpOut) {
      vpOut->Release();
      vpOut = nullptr;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(videoDevice->CreateVideoProcessorOutputView(dst, vpEnum, &ov, &vpOut)) || !vpOut) {
      log_line("CreateVideoProcessorOutputView failed");
      return false;
    }
    return true;
  }

  bool scale_into(ID3D11Texture2D* dst) {
    (void)dst;  // the output view already targets it
    if (!vp || !vpOut || !vpIn) return false;
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = vpIn;
    const HRESULT hr = videoContext->VideoProcessorBlt(vp, vpOut, 0, 1, &stream);
    if (FAILED(hr)) {
      log_line("VideoProcessorBlt failed: 0x%08lx", (unsigned long)hr);
      return false;
    }
    return true;
  }

  void release_scaler() {
    if (vpOut) { vpOut->Release(); vpOut = nullptr; }
    if (vpIn) { vpIn->Release(); vpIn = nullptr; }
    if (vp) { vp->Release(); vp = nullptr; }
    if (vpEnum) { vpEnum->Release(); vpEnum = nullptr; }
    if (videoContext) { videoContext->Release(); videoContext = nullptr; }
    if (videoDevice) { videoDevice->Release(); videoDevice = nullptr; }
  }

  void release() {
    release_scaler();
    if (captured) { captured->Release(); captured = nullptr; }
    if (duplication) { duplication->Release(); duplication = nullptr; }
    if (output1) { output1->Release(); output1 = nullptr; }
    if (output) { output->Release(); output = nullptr; }
    if (adapter) { adapter->Release(); adapter = nullptr; }
    if (ctx) { ctx->Release(); ctx = nullptr; }
    if (device) { device->Release(); device = nullptr; }
  }
};

// -------------------------------------------------------------------- NVENC

using CreateInstanceFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

struct Encoder {
  HMODULE dll = nullptr;
  NV_ENCODE_API_FUNCTION_LIST api{};
  void* session = nullptr;
  GUID codecGuid = NV_ENC_CODEC_H264_GUID;
  NV_ENC_INITIALIZE_PARAMS initParams{};
  NV_ENC_CONFIG config{};
  NV_ENC_REGISTERED_PTR registered = nullptr;
  NV_ENC_MAP_INPUT_RESOURCE mapped{};
  NV_ENC_CREATE_BITSTREAM_BUFFER bitstream{};
  int width = 0;
  int height = 0;
  int kbps = 0;
  int fps = 0;
  bool ready = false;
  bool mappedValid = false;
  uint64_t frameIdx = 0;

  bool load_api() {
    if (api.nvEncEncodePicture) return true;
    dll = LoadLibraryA("nvEncodeAPI64.dll");
    if (!dll) dll = LoadLibraryA("nvEncodeAPI.dll");
    if (!dll) {
      log_line("nvEncodeAPI64.dll not found (NVIDIA driver missing?)");
      return false;
    }
    auto create = (CreateInstanceFn)(void*)GetProcAddress(dll, "NvEncodeAPICreateInstance");
    if (!create) {
      log_line("NvEncodeAPICreateInstance missing from nvEncodeAPI64.dll");
      return false;
    }
    api = {};
    api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    const NVENCSTATUS st = create(&api);
    if (st != NV_ENC_SUCCESS) {
      log_line("NvEncodeAPICreateInstance failed: %d", (int)st);
      return false;
    }
    return true;
  }

  bool start(ID3D11Device* device, ID3D11Texture2D* tex, int w, int h, int fps_, int kbps_,
             const std::string& codec) {
    stop();
    if (!load_api()) return false;
    width = w;
    height = h;
    fps = fps_ > 0 ? fps_ : 60;
    kbps = kbps_ > 0 ? kbps_ : 8000;
    codecGuid = (codec == "hevc") ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.device = device;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.apiVersion = NVENCAPI_VERSION;
    NVENCSTATUS st = api.nvEncOpenEncodeSessionEx(&openParams, &session);
    if (st != NV_ENC_SUCCESS || !session) {
      log_line("nvEncOpenEncodeSessionEx failed: %d", (int)st);
      session = nullptr;
      return false;
    }

    NV_ENC_PRESET_CONFIG preset{};
    preset.version = NV_ENC_PRESET_CONFIG_VER;
    preset.presetCfg.version = NV_ENC_CONFIG_VER;
    st = api.nvEncGetEncodePresetConfigEx(session, codecGuid, NV_ENC_PRESET_P4_GUID,
                                         NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &preset);
    if (st != NV_ENC_SUCCESS && api.nvEncGetEncodePresetConfig) {
      st = api.nvEncGetEncodePresetConfig(session, codecGuid, NV_ENC_PRESET_P4_GUID, &preset);
    }
    if (st != NV_ENC_SUCCESS) {
      log_line("nvEncGetEncodePresetConfig failed: %d", (int)st);
      stop();
      return false;
    }

    config = preset.presetCfg;
    config.version = NV_ENC_CONFIG_VER;
    config.profileGUID = (codecGuid == NV_ENC_CODEC_HEVC_GUID) ? NV_ENC_HEVC_PROFILE_MAIN_GUID
                                                        : NV_ENC_H264_PROFILE_HIGH_GUID;
    config.gopLength = (uint32_t)std::max(1, fps * 2);
    config.frameIntervalP = 1;  // no B frames: latency first
    config.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    config.rcParams.averageBitRate = (uint32_t)kbps * 1000;
    config.rcParams.maxBitRate = (uint32_t)(kbps * 1250);
    config.rcParams.vbvBufferSize = (uint32_t)(kbps * 500);
    config.rcParams.vbvInitialDelay = config.rcParams.vbvBufferSize;
    config.rcParams.enableAQ = 1;
    config.rcParams.aqStrength = 8;
    config.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    config.rcParams.zeroReorderDelay = 1;
    if (codecGuid == NV_ENC_CODEC_HEVC_GUID) {
      config.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
      config.encodeCodecConfig.hevcConfig.idrPeriod = config.gopLength;
      config.encodeCodecConfig.hevcConfig.outputAUD = 0;
    } else {
      config.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
      config.encodeCodecConfig.h264Config.idrPeriod = config.gopLength;
      config.encodeCodecConfig.h264Config.outputAUD = 0;
    }

    initParams = {};
    initParams.version = NV_ENC_INITIALIZE_PARAMS_VER;
    initParams.encodeGUID = codecGuid;
    initParams.presetGUID = NV_ENC_PRESET_P4_GUID;
    initParams.encodeWidth = (uint32_t)w;
    initParams.encodeHeight = (uint32_t)h;
    initParams.darWidth = (uint32_t)w;
    initParams.darHeight = (uint32_t)h;
    initParams.frameRateNum = (uint32_t)fps;
    initParams.frameRateDen = 1;
    initParams.enablePTD = 1;
    initParams.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    initParams.encodeConfig = &config;

    st = api.nvEncInitializeEncoder(session, &initParams);
    if (st != NV_ENC_SUCCESS) {
      log_line("nvEncInitializeEncoder failed: %d (%dx%d %dkbps)", (int)st, w, h, kbps);
      stop();
      return false;
    }

    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg.width = (uint32_t)w;
    reg.height = (uint32_t)h;
    reg.pitch = 0;
    reg.subResourceIndex = 0;
    reg.resourceToRegister = (void*)tex;
    reg.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;
    st = api.nvEncRegisterResource(session, &reg);
    if (st != NV_ENC_SUCCESS) {
      log_line("nvEncRegisterResource failed: %d", (int)st);
      stop();
      return false;
    }
    registered = reg.registeredResource;

    mapped = {};
    mapped.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mapped.registeredResource = registered;
    st = api.nvEncMapInputResource(session, &mapped);
    if (st != NV_ENC_SUCCESS) {
      log_line("nvEncMapInputResource failed: %d", (int)st);
      stop();
      return false;
    }
    mappedValid = true;

    bitstream = {};
    bitstream.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    bitstream.memoryHeap = NV_ENC_MEMORY_HEAP_AUTOSELECT;
    st = api.nvEncCreateBitstreamBuffer(session, &bitstream);
    if (st != NV_ENC_SUCCESS) {
      log_line("nvEncCreateBitstreamBuffer failed: %d", (int)st);
      stop();
      return false;
    }

    ready = true;
    frameIdx = 0;
    log_line("nvenc %s %dx%d@%dfps %dkbps (P4 ULTRA_LOW_LATENCY, CBR, no B frames)",
             codecGuid == NV_ENC_CODEC_HEVC_GUID ? "hevc" : "h264", w, h, fps, kbps);
    return true;
  }

  /** Hot bitrate change: reconfigure rate control; the next picture is an IDR. */
  bool set_bitrate(int newKbps) {
    if (!ready || newKbps <= 0 || newKbps == kbps) return false;
    kbps = newKbps;
    config.rcParams.averageBitRate = (uint32_t)kbps * 1000;
    config.rcParams.maxBitRate = (uint32_t)(kbps * 1250);
    config.rcParams.vbvBufferSize = (uint32_t)(kbps * 500);
    config.rcParams.vbvInitialDelay = config.rcParams.vbvBufferSize;
    initParams.encodeConfig = &config;
    NV_ENC_RECONFIGURE_PARAMS rp{};
    rp.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    rp.reInitEncodeParams = initParams;
    rp.forceIDR = 1;
    const NVENCSTATUS st = api.nvEncReconfigureEncoder(session, &rp);
    if (st != NV_ENC_SUCCESS) {
      log_line("nvEncReconfigureEncoder failed: %d", (int)st);
      return false;
    }
    log_line("nvenc bitrate -> %dkbps", kbps);
    return true;
  }

  /** Encodes the registered texture and writes Annex-B to stdout. */
  bool encode(bool forceKey, int64_t ptsUs) {
    if (!ready || !mappedValid) return false;
    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = (uint32_t)width;
    pic.inputHeight = (uint32_t)height;
    pic.inputPitch = 0;
    pic.inputBuffer = mapped.mappedResource;
    pic.outputBitstream = bitstream.bitstreamBuffer;
    pic.bufferFmt = mapped.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.frameIdx = frameIdx++;
    pic.inputTimeStamp = (uint64_t)ptsUs;
    if (forceKey) {
      pic.pictureType = NV_ENC_PIC_TYPE_IDR;
      pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR;
    }
    NVENCSTATUS st = api.nvEncEncodePicture(session, &pic);
    if (st != NV_ENC_SUCCESS) {
      log_line("nvEncEncodePicture failed: %d", (int)st);
      return false;
    }

    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = bitstream.bitstreamBuffer;
    st = api.nvEncLockBitstream(session, &lock);
    if (st != NV_ENC_SUCCESS) {
      log_line("nvEncLockBitstream failed: %d", (int)st);
      return false;
    }
    const bool ok = lock.bitstreamSizeInBytes > 0;
    if (ok) {
      fwrite(lock.bitstreamBufferPtr, 1, lock.bitstreamSizeInBytes, stdout);
      fflush(stdout);
    }
    api.nvEncUnlockBitstream(session, bitstream.bitstreamBuffer);
    return ok;
  }

  void stop() {
    if (ready) {
      if (mappedValid && api.nvEncUnmapInputResource) api.nvEncUnmapInputResource(session, mapped.mappedResource);
      mappedValid = false;
      if (bitstream.bitstreamBuffer && api.nvEncDestroyBitstreamBuffer) {
        api.nvEncDestroyBitstreamBuffer(session, bitstream.bitstreamBuffer);
      }
      bitstream.bitstreamBuffer = nullptr;
      if (registered && api.nvEncUnregisterResource) api.nvEncUnregisterResource(session, registered);
      registered = nullptr;
    }
    if (session && api.nvEncDestroyEncoder) api.nvEncDestroyEncoder(session);
    session = nullptr;
    ready = false;
  }
};

}  // namespace

int main() {
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
  setvbuf(stdout, nullptr, _IONBF, 0);
  setvbuf(stdin, nullptr, _IONBF, 0);

  Gpu gpu;
  Encoder enc;
  if (!gpu.init()) return 2;

  std::thread control(control_thread);
  control.detach();

  ID3D11Texture2D* inputTex = nullptr;
  int inputW = 0;
  int inputH = 0;
  bool sessionReady = false;
  bool needKey = true;
  int64_t lastEncodeUs = now_us();

  for (;;) {
    int wantW = 0, wantH = 0, wantFps = 60, wantKbps = 0;
    bool doRecreate = false, doReconfigure = false, wantKey = false, stop = false;
    std::string wantCodec;
    {
      std::lock_guard<std::mutex> lock(g_ctl.mu);
      stop = g_ctl.stop;
      wantW = g_ctl.width;
      wantH = g_ctl.height;
      wantFps = g_ctl.fps;
      wantKbps = g_ctl.kbps;
      wantCodec = g_ctl.codec;
      doRecreate = g_ctl.recreate;
      doReconfigure = g_ctl.reconfigure;
      wantKey = g_ctl.forceKey;
      g_ctl.recreate = false;
      g_ctl.reconfigure = false;
      g_ctl.forceKey = false;
    }
    if (stop) break;

    if (doRecreate && wantW > 0 && wantH > 0) {
      sessionReady = false;
      enc.stop();
      if (inputTex) {
        inputTex->Release();
        inputTex = nullptr;
      }
      if (!gpu.duplication && !gpu.start_duplication()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        continue;
      }
      if (!gpu.ensure_capture_texture()) break;

      D3D11_TEXTURE2D_DESC d{};
      d.Width = (UINT)wantW;
      d.Height = (UINT)wantH;
      d.MipLevels = 1;
      d.ArraySize = 1;
      d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      d.SampleDesc.Count = 1;
      d.Usage = D3D11_USAGE_DEFAULT;
      d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      const HRESULT hr = gpu.device->CreateTexture2D(&d, nullptr, &inputTex);
      if (FAILED(hr) || !inputTex) {
        log_line("CreateTexture2D(input %dx%d) failed: 0x%08lx", wantW, wantH, (unsigned long)hr);
        break;
      }
      inputW = wantW;
      inputH = wantH;
      const bool scaled = (inputW != gpu.desktopW || inputH != gpu.desktopH);
      if (scaled && !gpu.prepare_scaler(inputW, inputH)) break;
      if (scaled && !gpu.prepare_output(inputTex)) break;
      sessionReady = enc.start(gpu.device, inputTex, inputW, inputH, wantFps, wantKbps, wantCodec);
      needKey = true;
      lastEncodeUs = now_us();
      continue;
    }

    if (!sessionReady) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }

    if (doReconfigure && wantKbps > 0) enc.set_bitrate(wantKbps);
    if (wantKey) needKey = true;

    const int64_t frameIntervalUs = 1'000'000 / std::max(1, wantFps);
    const int64_t waitUs = frameIntervalUs - (now_us() - lastEncodeUs);
    if (waitUs > 0) std::this_thread::sleep_for(std::chrono::microseconds(waitUs));

    const uint32_t timeoutMs = (uint32_t)std::max<int64_t>(1, frameIntervalUs / 2000);
    const int grabbed = gpu.grab(timeoutMs);
    if (grabbed < 0) {
      // ACCESS_LOST (mode change, secure desktop, …): rebuild everything.
      log_line("desktop duplication lost, reconnecting");
      gpu.release_scaler();
      if (inputTex) {
        inputTex->Release();
        inputTex = nullptr;
      }
      enc.stop();
      sessionReady = false;
      if (gpu.captured) {
        gpu.captured->Release();
        gpu.captured = nullptr;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      {
        std::lock_guard<std::mutex> lock(g_ctl.mu);
        g_ctl.recreate = true;
      }
      continue;
    }
    if (grabbed == 0 && now_us() - lastEncodeUs < 1'000'000) {
      // Nothing changed. Refresh once a second so a static desktop still
      // produces a decodable stream and the controller's stats stay live.
      continue;
    }

    if (inputW != gpu.desktopW || inputH != gpu.desktopH) {
      if (!gpu.scale_into(inputTex)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        continue;
      }
    } else if (grabbed > 0) {
      gpu.ctx->CopyResource(inputTex, gpu.captured);
    }

    const bool key = needKey;
    if (enc.encode(key, now_us())) {
      needKey = false;
      lastEncodeUs = now_us();
    }
  }

  enc.stop();
  if (inputTex) inputTex->Release();
  gpu.release();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  return 0;
}
