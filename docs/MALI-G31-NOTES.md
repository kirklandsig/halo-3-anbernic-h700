# Mali-G31 (Allwinner H700) notes, measured

These are observations from porting Halo 3 to the H700 with Arm's Mali driver (libmali r20p0, OpenGL ES 3.2) on
Knulli. They may help anyone writing or porting a 3D renderer for H700 handhelds (Anbernic RG35XX, RG40XX, RG34XX,
RG28XX, RG CubeXX).

## The GPU

- **One shader core.** The driver's `gpuinfo` reports "Mali-G31 1 cores" with core mask 0x1, despite the "MP2"
  name. Other G31 chips report the same.
- **696 MHz**, governed by devfreq `simple_ondemand`. Writing the top frequency to `min_freq` pins it; a game launcher
  should do so, then restore it on exit.
- **No Vulkan:** the ICD file names Vulkan 1.0.108, but the library exports no Vulkan entry points.
- **Limits:**
  - no storage buffers or images in vertex shaders;
  - `GL_MAX_TEXTURE_BUFFER_SIZE = 65536` texels (**262,144 bytes** for `GL_R32UI` texture buffers): any vertex fetch from a larger upload ring buffer past byte 262,144 reads back as `0`! Dynamic `usamplerBuffer` vertex streams (such as CPU-simulated particles) must use a dedicated `<= 256 KB` upload buffer rather than sharing a multi-megabyte ring buffer;
  - 64 vertex output components, 60 fragment input components;
  - 16 KB uniform blocks, 12 per stage;
  - 4 colour attachments;
  - RGBA16F, R11G11B10F and RGB10A2 are renderable.

## Hardware counters

The kbase driver's hardware counters are readable from user space through the `/dev/mali0` ioctls
(`tools/device/mali_hwcnt.c`). The G31 has four blocks:
- job manager: GPU active, fragment and vertex/compute job slots;
- tiler: triangles;
- L2;
- shader core: fragment active, compute active, warps, quads rasterised, early-ZS tests and kills.

They answer "is it vertex or fragment bound?" without guessing.

## Driver behaviour that costs time

- **Write-after-read waits on the CPU.** Writing a texture that GPU work still in flight reads makes the driver wait
  on the CPU until that work is done. This held for glCopyImageSubData, glBlitFramebuffer, attaching the texture to a
  framebuffer, and glInvalidateFramebuffer. A full-screen pass that samples the source keeps the dependency on the
  GPU instead; keeping several textures per target avoids the hazard entirely.
- **Readbacks:** mapping a buffer that a just-submitted frame writes waits for that frame. Read the previous frame's
  copy instead.
- **glFinish-based profiling serialises the CPU and the GPU**, and per-draw timing misleads on a tiler, because each
  draw becomes its own pass. Time whole passes, or leave content out for a few frames and see what it saves.
- **Program compilation is slow and memory-hungry:** 1-3 s per program, and very large shaders can need hundreds of
  MB. Cache program binaries (glGetProgramBinary) and compile ahead of play.
- **In-flight FBO queue depth (~12–13 passes/frame):** Exceeding ~12–13 `begin_rendering` FBO passes in a frame causes
  `glBindFramebuffer` around pass 13 to synchronously block the CPU thread for 3–7 ms waiting for earlier passes to
  drain, even when every target is renamed to a fresh texture and zero new FBOs are created. Keep multi-draw bloom
  passes combined (using `glCopyTexSubImage2D` for mid-pass copies) and only hand off pass-ending resolves.
- **Cached program binaries support full introspection:** `glGetActiveUniform`, `glGetActiveAttrib`, and
  `glGetActiveUniformBlockiv` work accurately after `glProgramBinary`, allowing the backend to skip dead texture units,
  unused vertex attributes, and dead UBO slots (cutting per-draw GL traffic by ~35–50%).

## Shader costs

- **mediump pays.** Making fragment shaders' temporaries half precision gained 12% on the hardware, more than the
  Mali Offline Compiler's estimate. Watch for small values flushing to zero (1/x becomes infinity).
- **`discard` disables early depth writes** (forward pixel kill): compile it out where the draw does not alpha-test.
- **Run-time decoding is expensive.** Specialising vertex shaders on their vertex layout as compile-time constants
  cut vertex cycles about 3x.
- **Hardware sRGB beats software degamma decisively.** Uploading sRGB textures as `GL_SRGB8_ALPHA8` /
  `GL_COMPRESSED_SRGB8_ETC2` and stripping software PWL degamma saves cycles across both materials and post-processing
  (in `malioc`, bloom downsample/blur passes drop 4x–10x in cycles and halve register count, doubling warp occupancy).
- Emulating the Xbox's "0 × anything = 0" with `min(abs(a), abs(b)) == 0 ? 0 : a * b` costs 15-25% of a heavy
  shader's cycles; use it only where NaN would show.
