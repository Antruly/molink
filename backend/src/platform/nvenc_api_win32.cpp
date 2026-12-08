// Windows half of the NVENC device contract: D3D11 device + nvEncodeAPI64.dll.
//
// The AV1 encoder itself is platform-neutral; this file is where the Windows
// runtime details live. Nothing here is visible to capture/.

#include "platform/nvenc_api.h"

#if defined(_WIN32)

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <string>

namespace molink::platform {
namespace {

constexpr const char* kEncodeLibNames[] = {"nvEncodeAPI64.dll",
                                           "nvEncodeAPI.dll"};

/// NVENC on a D3D11 device: the same device the screen capture copies from,
/// so frames stay on the GPU.
class d3d11_device final : public nvenc_device {
 public:
  d3d11_device() = default;
  ~d3d11_device() override { destroy(); }

  bool create(std::string& error) override {
    if (d3d_ != nullptr) return true;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    const HRESULT result = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
        D3D11_SDK_VERSION, &d3d_, nullptr, nullptr);
    if (FAILED(result) || d3d_ == nullptr) {
      d3d_ = nullptr;
      error = "nvenc: could not create a D3D11 device";
      return false;
    }
    IDXGIDevice* dxgi = nullptr;
    if (SUCCEEDED(d3d_->QueryInterface(IID_IDXGIDevice,
                                       reinterpret_cast<void**>(&dxgi))) &&
        dxgi != nullptr) {
      IDXGIAdapter* adapter = nullptr;
      if (SUCCEEDED(dxgi->GetAdapter(&adapter)) && adapter != nullptr) {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
          char utf8[256] = {};
          WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8,
                              sizeof(utf8) - 1, nullptr, nullptr);
          name_ = utf8;
        }
        adapter->Release();
      }
      dxgi->Release();
    }
    if (name_.empty()) name_ = "NVIDIA NVENC";
    return true;
  }

  void* handle() const override { return d3d_; }
  NV_ENC_DEVICE_TYPE type() const override {
    return NV_ENC_DEVICE_TYPE_DIRECTX;
  }
  const std::string& name() const override { return name_; }

  void destroy() override {
    if (d3d_ != nullptr) {
      d3d_->Release();
      d3d_ = nullptr;
    }
  }

 private:
  ID3D11Device* d3d_ = nullptr;
  std::string name_;
};

}  // namespace

nvenc_library::~nvenc_library() {
  if (module_ != nullptr) FreeLibrary(static_cast<HMODULE>(module_));
}

bool nvenc_library::load(std::string& error) {
  if (module_ != nullptr) return true;
  for (const char* name : kEncodeLibNames) {
    module_ = LoadLibraryA(name);
    if (module_ != nullptr) break;
  }
  if (module_ == nullptr) {
    error = "nvenc: the NVIDIA encode library is not installed";
    return false;
  }
  auto create = reinterpret_cast<NVENCSTATUS(NVENCAPI*)(
      NV_ENCODE_API_FUNCTION_LIST*)>(GetProcAddress
      (static_cast<HMODULE>(module_), "NvEncodeAPICreateInstance"));
  if (create == nullptr) {
    error = "nvenc: NvEncodeAPICreateInstance is missing";
    return false;
  }
  fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
  const NVENCSTATUS status = create(&fn);
  if (status != NV_ENC_SUCCESS) {
    error = std::string("nvenc: NvEncodeAPICreateInstance failed (") +
            nvenc_status_name(status) + ")";
    return false;
  }
  if (fn.nvEncOpenEncodeSessionEx == nullptr ||
      fn.nvEncGetEncodeGUIDs == nullptr ||
      fn.nvEncInitializeEncoder == nullptr) {
    error = "nvenc: the driver is too old (missing session API)";
    return false;
  }
  return true;
}

std::unique_ptr<nvenc_device> make_nvenc_device() {
  return std::make_unique<d3d11_device>();
}

}  // namespace molink::platform

#endif  // defined(_WIN32)
