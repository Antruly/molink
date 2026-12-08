// POSIX half of the NVENC device contract: CUDA context + libnvidia-encode.
//
// Linux and macOS open the encode session on a CUDA context. The AV1 encoder
// itself is platform-neutral; this file is where dlopen and the CUDA driver
// API live, so capture/ never includes <dlfcn.h>.

#include "platform/nvenc_api.h"

#if !defined(_WIN32)

#include <dlfcn.h>

#include <string>

namespace molink::platform {
namespace {

constexpr const char* kEncodeLibNames[] = {"libnvidia-encode.so.1",
                                           "libnvidia-encode.so"};

/// NVENC on a CUDA context. The context is bound to the current thread by
/// cuCtxCreate and stays current for the encoding thread's lifetime, which is
/// why the encoder creates and destroys it around the session.
class cuda_device final : public nvenc_device {
 public:
  cuda_device() = default;
  ~cuda_device() override { destroy(); }

  bool create(std::string& error) override {
    if (context_ != nullptr) return true;
    cuda_ = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (cuda_ == nullptr) {
      error = "nvenc: libcuda.so.1 is not available";
      return false;
    }
    using cu_init_fn = int (*)(unsigned int);
    using cu_device_get_fn = int (*)(int*, int);
    using cu_ctx_create_fn = int (*)(void**, unsigned int, int);
    auto cu_init = reinterpret_cast<cu_init_fn>(dlsym(cuda_, "cuInit"));
    auto cu_device_get =
        reinterpret_cast<cu_device_get_fn>(dlsym(cuda_, "cuDeviceGet"));
    auto cu_ctx_create =
        reinterpret_cast<cu_ctx_create_fn>(dlsym(cuda_, "cuCtxCreate_v2"));
    if (cu_init == nullptr || cu_device_get == nullptr ||
        cu_ctx_create == nullptr) {
      error = "nvenc: the CUDA driver API is incomplete";
      return false;
    }
    if (cu_init(0) != 0) {
      error = "nvenc: cuInit failed";
      return false;
    }
    int device = 0;
    if (cu_device_get(&device, 0) != 0 ||
        cu_ctx_create(&context_, 0, device) != 0 || context_ == nullptr) {
      context_ = nullptr;
      error = "nvenc: could not create a CUDA context";
      return false;
    }
    cu_ctx_destroy_ = dlsym(cuda_, "cuCtxDestroy_v2");
    return true;
  }

  void* handle() const override { return context_; }
  NV_ENC_DEVICE_TYPE type() const override { return NV_ENC_DEVICE_TYPE_CUDA; }
  const std::string& name() const override { return name_; }

  void destroy() override {
    using cu_ctx_destroy_fn = int (*)(void*);
    if (context_ != nullptr && cu_ctx_destroy_ != nullptr) {
      reinterpret_cast<cu_ctx_destroy_fn>(cu_ctx_destroy_)(context_);
      context_ = nullptr;
    }
    if (cuda_ != nullptr) {
      dlclose(cuda_);
      cuda_ = nullptr;
    }
  }

 private:
  void* cuda_ = nullptr;
  void* context_ = nullptr;
  void* cu_ctx_destroy_ = nullptr;
  std::string name_ = "NVIDIA NVENC";
};

}  // namespace

nvenc_library::~nvenc_library() {
  if (module_ != nullptr) dlclose(module_);
}

bool nvenc_library::load(std::string& error) {
  if (module_ != nullptr) return true;
  for (const char* name : kEncodeLibNames) {
    module_ = dlopen(name, RTLD_NOW | RTLD_LOCAL);
    if (module_ != nullptr) break;
  }
  if (module_ == nullptr) {
    error = "nvenc: the NVIDIA encode library is not installed";
    return false;
  }
  auto create = reinterpret_cast<NVENCSTATUS (*)(
      NV_ENCODE_API_FUNCTION_LIST*)>(
      dlsym(module_, "NvEncodeAPICreateInstance"));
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
  return std::make_unique<cuda_device>();
}

}  // namespace molink::platform

#endif  // !defined(_WIN32)
