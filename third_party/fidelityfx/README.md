# AMD FSR SDK (FidelityFX), v2.4.0

The headers of AMD's FSR API (https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, tag v2.4.0), unchanged, for
`src/rhi/fsr.cpp`: FSR 3.1 and FSR 4.1 upscaling. AMD's signed DLLs are not in this repository: `fidelityfx.cmake` names the
ones the build downloads (by SHA-256) and puts beside `vcs.exe`. On x86-64 Linux that is the Vulkan upscaler alone, the same Windows file, run by `src/rhi/pe_loader.cpp`. The SDK's `docs/license.md` lists both the headers and
`signedbin/` under the MIT licence in `LICENSE.txt`.
