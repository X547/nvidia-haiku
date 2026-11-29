# Compute shaders

The demos launch these shaders through the compute class directly
([NvCompute.h](../NvCompute.h)), so they need the machine code, not SPIR-V.
`*Shader.h` holds that code, compiled for SM 86 (GA10x: RTX 30x0, RTX A2000 and
others), and `*Sm75Shader.h` the same compiled for SM 75 (TU1xx: RTX 20x0,
GTX 16x0, T400 and others), by NVK and taken out of it by `NvShaderDump`,
which is built when the Vulkan loader is found. `PickComputeShader` chooses
the one for the GPU at hand. To regenerate the headers on Haiku after changing
a shader, with NVK installed:

```
glslangValidator --target-env vulkan1.3 -o /tmp/nv12_to_rgb32.spv nv12_to_rgb32.comp
glslangValidator --target-env vulkan1.3 -DSAMPLE_BYTES=2 -o /tmp/p010_to_rgb32.spv nv12_to_rgb32.comp
glslangValidator --target-env vulkan1.3 -o /tmp/fill.spv fill.comp
NvShaderDump /tmp/nv12_to_rgb32.spv Nv12ToRgb32 Nv12ToRgb32Shader.h
NvShaderDump --sm 75 /tmp/nv12_to_rgb32.spv Nv12ToRgb32Sm75 Nv12ToRgb32Sm75Shader.h
NvShaderDump /tmp/p010_to_rgb32.spv P010ToRgb32 P010ToRgb32Shader.h
NvShaderDump --sm 75 /tmp/p010_to_rgb32.spv P010ToRgb32Sm75 P010ToRgb32Sm75Shader.h
NvShaderDump /tmp/fill.spv Fill FillShader.h
NvShaderDump --sm 75 /tmp/fill.spv FillSm75 FillSm75Shader.h
```

NVK compiles for the shader model of the GPU it runs on; the lines without
`--sm` must therefore run on an SM 86 GPU. `--sm 75` has NVK compile for
Turing on any GPU NVK runs on (here an RTX A2000): `NvShaderDump` changes
resman's answer to NVK's question for the shader model and the warps per SM,
which is all NAK compiles from, and nothing is run. That way no Turing GPU
with NVK is needed: the Turing machine at hand is a riscv64 one, where Mesa
is not built. The SM 75 code differs from the SM 86 code in its scheduling
(NAK's latencies for Turing).

A shader may take its parameters only as push constants (buffers by device
address), and may not need local (scratch) memory or constant data;
`NvShaderDump` refuses anything else. `NvComputeProgram` refuses code for a
shader model other than the GPU's.
