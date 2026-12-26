# AMD FSR 3.1.4's upscaler, from source (ZA Recomp)

From AMD's FidelityFX SDK v1.1.4 (github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, tag `v1.1.4`), the last release with
GLSL shaders and a Vulkan backend in source: the upscaler, the backend and the shaders. MIT (`LICENSE.txt`). Built into the
Linux version (`runtime/nvn/vulkan/fsr3.cpp`, its second half); Windows loads AMD's signed DLL instead (`third_party/ffx_api`).

AMD's files are as shipped, but for:

- `src/ffx_vk.cpp`: `ZA_ARRAY_ALIGN` (its arrays were packed at 4 bytes, and clang's aligned SSE crashed on them), and a
  shader that didn't compile is an error (an empty one crashed the driver).
- `src/ffx_fsr3upscaler.cpp`: a context whose shaders failed frees what it had made.
- `FidelityFX/host/ffx_fsr3upscaler.h`: `FFX_FSR3UPSCALER_CONTEXT_SIZE` is twice as large off Windows (`wchar_t` has 4 bytes).

`prefix.h` is ours, included before every file: other names for what FSR 2's library also has, and the Microsoft C library's
names. The shaders are compiled at run time (`runtime/nvn/vulkan/fsr3_shaders.cpp`).
