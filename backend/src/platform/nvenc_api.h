#pragma once

// NVENC device selection is the one part of the encoder that differs per
// platform: Windows opens the session on a D3D11 device, Linux and macOS use a
// CUDA context. Both halves live here so capture/ never has to know which
// platform it was compiled for, and never sees <windows.h>, <d3d11.h> or
// <dlfcn.h>.

#include <memory>
#include <string>

// nvEncodeAPI.h pulls <windows.h> itself on Windows, and its min()/max()
// macros turn every std::min/std::max into a syntax error. Set the guards
// before the include so every user of this header compiles the same way.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <ffnvcodec/nvEncodeAPI.h>

namespace molink::platform {

/// A short name for an NVENC status code, used in every error string so the
/// logs do not carry bare numbers.
inline const char* nvenc_status_name(NVENCSTATUS status) {
  switch (status) {
    case NV_ENC_SUCCESS:
      return "success";
    case NV_ENC_ERR_NO_ENCODE_DEVICE:
      return "no encode device";
    case NV_ENC_ERR_UNSUPPORTED_DEVICE:
      return "unsupported device";
    case NV_ENC_ERR_INVALID_ENCODERDEVICE:
      return "invalid encoder device";
    case NV_ENC_ERR_INVALID_DEVICE:
      return "invalid device";
    case NV_ENC_ERR_DEVICE_NOT_EXIST:
      return "device does not exist";
    case NV_ENC_ERR_INVALID_PTR:
      return "invalid pointer";
    case NV_ENC_ERR_INVALID_CALL:
      return "invalid call";
    case NV_ENC_ERR_OUT_OF_MEMORY:
      return "out of memory";
    case NV_ENC_ERR_ENCODER_NOT_INITIALIZED:
      return "encoder not initialized";
    case NV_ENC_ERR_UNSUPPORTED_PARAM:
      return "unsupported parameter";
    default:
      return "NVENC error";
  }
}

/// The dynamically loaded driver entry points (nvEncodeAPI64.dll on Windows,
/// libnvidia-encode.so.1 elsewhere). Nothing links against the vendor library:
/// NVENC is optional at runtime and missing drivers must degrade to the
/// software encoder, not fail the build.
class nvenc_library {
 public:
  nvenc_library() = default;
  ~nvenc_library();
  nvenc_library(const nvenc_library&) = delete;
  nvenc_library& operator=(const nvenc_library&) = delete;

  /// Load the library and fill `fn`. False with `error` set when the driver is
  /// absent or too old to expose the session API.
  bool load(std::string& error);
  bool loaded() const { return module_ != nullptr; }

  /// Entry points; only valid after a successful load().
  NV_ENCODE_API_FUNCTION_LIST fn{};

 private:
  /// HMODULE on Windows, a dlopen handle elsewhere: an opaque pointer keeps
  /// the OS type out of this header.
  void* module_ = nullptr;
};

/// The device an encode session is opened on.
class nvenc_device {
 public:
  virtual ~nvenc_device() = default;

  /// Create the underlying graphics device. False with `error` when there is
  /// no usable GPU in this session (no desktop, headless service, no driver).
  virtual bool create(std::string& error) = 0;
  /// Handle passed to nvEncOpenEncodeSessionEx.
  virtual void* handle() const = 0;
  virtual NV_ENC_DEVICE_TYPE type() const = 0;
  /// Adapter name, for the diagnostic line and the encoder picker.
  virtual const std::string& name() const = 0;
  /// Idempotent release of the device.
  virtual void destroy() = 0;
};

/// A D3D11 device on Windows, a CUDA context elsewhere.
std::unique_ptr<nvenc_device> make_nvenc_device();

}  // namespace molink::platform
