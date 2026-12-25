# View instancing probes

Standalone checks for single-pass quad views. None of them is part of the UEVR build. Build each `.cpp` with
MSVC (`/std:c++20 /O2 /EHsc`) and `DXC_DLL` defined as the wide-string path of `dxcompiler.dll`.

| Probe | What it proves |
| --- | --- |
| `view_instancing_probe` | One draw into four views equals four draws, with every view mask. |
| `magnified_viewport_probe [vertex shaders]` | The inner view is the outer view through a larger viewport cut to the inner rectangle, so vertex shaders need no change. Optionally, that the driver accepts given vertex shaders in such pipelines. |
| `pixel_patch_probe [pixel shaders]` | `DxilViewPatch.hpp` gives a pixel shader the outer view's pixel position in the inner view. Optionally, that given shaders still validate after the patch. |

A shader file is a sequence of `u32 size` + DXBC container. Shaders taken from a game stay on your own machine.
