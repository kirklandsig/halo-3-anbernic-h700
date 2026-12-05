# Devlog: Halo 3 on the Allwinner H700

Dated progress updates, newest first. Numbers are from the Anbernic RG CubeXX (Allwinner H700, Mali-G31) in the
Sierra 117 jungle at the same spot, unless stated. How they are measured: [PERFORMANCE.md](PERFORMANCE.md).

---

## 2026-12-05: from 0.6 to 10.5 fps

![Halo 3 Sierra 117 on the Anbernic RG CubeXX at 10.5 fps, 480x270](screenshots/jungle-rg-cubexx-2026-12-05.png)

Today's work, in order, with the frame rate after each step.

| Step | fps | Frame time (worst) |
| --- | --- | --- |
| The new OpenGL ES 3.2 renderer with the PC's settings | 0.6 | ~1.7 s |
| The game's 4-player split-screen detail row (fewer decorators, lower LODs, no dynamic shadows), no motion blur or particles | 0.8 | |
| Internal resolution 480x270 (Halo CE's port renders 480x360 on the same chip) | 1.2 | |
| Leaner translated shaders: the opaque variant without alpha test, degamma only where a texture needs it | 2.3 | 440 ms |
| Vertex shaders specialised per vertex layout | 4.8 | 210 ms |
| The exposure readback no longer waits for the GPU; distant detail at half distance | 5.8 | 172 ms (178) |
| Resolve copies as render passes, framebuffers cached per texture | 6.4 | 157 ms (160) |
| Half-precision (mediump) fragment shaders | 7.2 | 139 ms (145) |
| The Xbox zero rule only in post-processing, NaN guard | 8.8 | 114 ms (118) |
| Distant detail at a quarter of its distance | **10.5** | **95 ms (98)** |

What each step taught us:

- **The GPU has one core.** "Mali-G31 MP2" suggests two, but the driver and its core mask report a single shader core
  (as on other G31 chips). The Mali's hardware counters now drive the work: early on, vertex shading took 56% of
  the GPU's cycles.
- **Vertex specialisation.** The translated Xbox 360 vertex shaders decoded every vertex element at run time: format,
  endianness, stride. Compiling each vertex shader against the draw's vertex layout lets the compiler fold that away,
  making vertex work about 3x cheaper (Mali Offline Compiler: 23 → 11 cycles for the most common shader).
- **The measurement trap.** Early numbers came from a profiler that calls glFinish at every pass, which itself
  serialises the CPU and GPU. Clean runs were faster than they looked, so every number since is profiler-free.
- **Two CPU stalls in the Mali driver.**
  - The auto-exposure read a 1x1 texture back every frame and waited for the frame to finish. It now reads the
    previous frame's value.
  - Copying into a texture the GPU was still reading (glCopyImageSubData, glBlitFramebuffer, even glInvalidateFramebuffer)
    made the CPU wait 5 ms per copy, 18 copies a frame. The copies are now small render passes.
- **Half precision is safe and fast on the hardware.** The compiler's estimate promised little, but the hardware
  gained 12%. Frame dumps from the handheld show no texture or lighting artifacts.
- **The Xbox's zero rule.** On the Xbox 360, 0 times infinity is 0. The translated shaders imitated that on every
  multiply, which is slow. Material shaders do fine with normal IEEE maths; post-processing keeps the rule, because a
  single NaN pixel spreads through the bloom.
- **Half precision plus no zero rule** produced the garbage below: tiny values flush to zero in half precision,
  1/0 is infinity, and 0 × infinity is NaN. A one-line guard at the end of the affected shaders fixed it.

  | Before the guard | After |
  | --- | --- |
  | ![NaN garbage band at the screen edges on the Mali-G31](screenshots/bug-nan-band-2026-12-05.png) | ![The same view after the NaN guard](screenshots/jungle-nan-guard-2026-12-05.png) |

- **Measured and dropped:**
  - Occlusion culling: only 0.9% of draws are fully hidden, because the game's own culling is already tight.
  - A selective albedo pass: drawing most objects once instead of twice saved only 9% at best, and broke some
    surfaces.
  - Smaller textures and anisotropic filtering off: no gain.

Where a frame goes now: the albedo pass (every surface's colour and normal) about 30% of GPU time, the lighting
pass 46%, post-processing and copies most of the rest. By content, foliage is the largest single item (about 14%),
then terrain, the most common material shader and one vertex shader (about 8% each).

Next: the lighting and foliage shaders, and a look at how the frame rate holds up when walking through the level.
