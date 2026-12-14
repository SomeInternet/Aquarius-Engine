# Aquarius Engine

*An open-source implementation of ORCA and SHaRC as presented in SIGGRAPH 2026's Advances in Real-Time Rendering session, using C++, Vulkan RT, and Slang.*

<p align="center">
  <img src="presentation%20materials/demo.gif" alt="Aquarius Engine Real-Time Global Illumination Demo" />
</p>

## Contributors

- **T Fong** (`SomeInternet`) — [Website](https://tzfong.com/) · [LinkedIn](https://www.linkedin.com/in/tzfong/)
- **Jimin Choi** (`saordoe`) — [LinkedIn](https://linkedin.com/in/jiminchoi4)
- **Kevin Du** (`kevinwd2401`) — [Website](https://kevindu.dev/) · [LinkedIn](https://www.linkedin.com/in/kevinwdu/)
- **Yanfu Ou** (`Github username here`) — [Website](https://www.yanfuou.com/) · [LinkedIn](https://www.linkedin.com/in/yanfuou/)

## Table of Contents

- [Project Overview](#project-overview)
  - [A Crash Course on Pathtracing](#a-crash-course-on-pathtracing)
  - [The Challenges of Real-Time GI, and Our Project Motivation](#the-challenges-of-real-time-gi-and-our-project-motivation)
  - [The Theory Behind the Radiance Cache: (Massively Parallel) Path-Space Filtering](#the-theory-behind-the-radiance-cache-massively-parallel-path-space-filtering)
- [Rendering Pipeline](#rendering-pipeline)
  - [Rasterized Passes (Depth Prepass & G-Buffer Pass)](#rasterized-passes-depth-prepass--g-buffer-pass)
- [ORCA](#orca)
  - [Selection Pass & Specular Heuristics](#selection-pass--specular-heuristics)
  - [Sparse Pass](#sparse-pass)
  - [Down-Resolution Pass](#down-resolution-pass)
  - [Reconstruction Pass](#reconstruction-pass)
  - [DLSS Reconstruction](#dlss-reconstruction)
  - [SHaRC](#sharc)
  - [Query Jittering](#query-jittering)
- [Performance Metrics](#performance-metrics)
  - [Profiling and Optimizations](#profiling-and-optimizations)
- [Build Instructions](#build-instructions)
- [Citations](#citations)
- [Other Libraries](#other-libraries)

---

## Project Overview

### A Crash Course on Pathtracing

A quick motivation on pathtracing! It's an incredibly cool topic that merges art and low-level computer science. It also touches on a lot of math and physics that I'm not too well versed in, but find fascinating at a higher level. Since this technique is based upon pathtracing, let's quickly cover what it is, in order to motivate how we'll be building upon it here.

Pathtracing is a popular technique for physically-based rendering, wherein radiance is computed by tracing the paths light takes when bouncing around the scene, computing the way different surfaces absorb, reflect, and refract light. Because most light paths don't make it to the camera, paths are traced in reverse, from camera to (hopefully) light source.

To put it slightly more mathematically: imagine if for every point in the world you could see, you knew exactly how much light was reaching it from all angles, and what proportion of that light was sent towards you—you'd be able to perfectly recreate the lighting of the scene. You can imagine this as integrating over the hemisphere (or sphere) the following equation, referred to as the **rendering equation** or **light transport equation**:

$$
L_o(p, \omega_o) = L_e(p, \omega_o) + \int_{\Omega} f_r(p, \omega_i, \omega_o)\, L_i(p, \omega_i)\, |\cos\theta_i|\, d\omega_i
$$

The equation looks mean, but the principles are quite simple, as outlined earlier. The light sent from a point $`p`$ in a direction $`\omega_o`$ ($`L_o(p, \omega_o)`$) is the light emitted from that point in that direction $`L_e(p, \omega_o)`$ plus, for all directions $`\omega_i`$, the light received at point $`p`$ from $`\omega_i`$, attenuated by the amount of light sent from $`\omega_i`$ to $`\omega_o`$ by point $`p`$. $`|\cos\theta_i|`$, Lambert's Law, expresses the way light is spread over a larger area when it hits at a glancing angle, resulting in less illumination.

Since this isn't able to be computed analytically most of the time, we approximate it using Monte Carlo estimation (hence *Monte Carlo pathtracer*), where the samples are traced paths!

### The Challenges of Real-Time GI, and Our Project Motivation

Path tracing is the gold standard for photorealism, delivering physically accurate global illumination (global illumination being the idea that any object can be a light source, where you get effects like indirect light). However, as you might imagine, tracing paths is expensive, and often you need many samples to get a good-looking image. Thus, pathtracing has traditionally been confined to offline rendering. To reach interactive frame rates, modern real-time pathtracing techniques (like ReSTIR) rely on temporal history, which can produce noticeable lighting latency artifacts.

We aim to achieve real-time global illumination by implementing **ORCA** (Online Radiance Cache Acceleration), a technique presented by EA SEED at [SIGGRAPH 2026's Advances in Real-Time Rendering talk](https://advances.realtimerendering.com/s2026/index.html#orca_ea_seed), which fundamentally works by building a radiance cache. The technique avoids issues with temporal history by rebuilding the cache each frame. ORCA is supplemented by **Spatially Hashed Radiance Cache** ([SHaRC](https://github.com/NVIDIA-RTX/SHARC)), part of NVIDIA's RTXDI SDK, which adds back lost energy from shallow paths to ORCA (more on this later), and the result is denoised via **DLSS Ray Reconstruction**.

### The Theory Behind the Radiance Cache: (Massively Parallel) Path-Space Filtering

*This section is based upon and contains content from [Binder et al. 2021, "Massively Parallel Path Space Filtering"](https://arxiv.org/abs/1902.05942). It's a great read, and I'd highly recommend checking it out.*

Before we get into the implementation details, I'd like to take a second to discuss the theory that underlies this technique. One big problem with pathtracing is that we need quite a few samples to achieve a good-looking outcome. A solution might quickly jump out: what if we re-use samples? Some samples shouldn't contribute to other samples, of course, so this compromises the strict correctness of pathtracing, but if we nail the criteria and attenuate the other samples by some sort of similarity metric, we could probably get a much better-looking image with the same amount of samples.

<p align="center">
  <img src="img/path_space_filtering.png" alt="Path-Space Filtering Diagram" width="520" />
</p>

Essentially, as we compute the radiance at $x$, we can imagine integrating over all surfaces $V$, and for $x'$ on those surfaces, adding the radiance of $x'$ attenuated by similarity metric $w(x, x')$, where we also run $x'$ through a characteristic function $\chi$, which only accepts $x'$ within radius $r(x)$. You can hopefully imagine that, as we evaluate the limit of this new integral as $r(x) \rightarrow 0$, this converges to the standard pathtracing integral we all know and love.

This idea, however nice, does open a few problems though; it implies we need to individually store the radiance of each sample, and the data to compute the similarity metric. The *Massively Parallel Path Space Filtering* paper addresses this by using anisotropic voxels (defined by position, view direction, and level of detail). The characteristic function $\chi$ changes to checking if the samples fall within the same voxel, and within each voxel each sample is weighted equally. We can therefore simplify this whole arrangement to simply store the average radiance of each voxel as an entry in a hash map.

---

## Rendering Pipeline

Our engine uses a hybrid rendering architecture with an 8-stage frame pipeline:

```mermaid
flowchart TD
    A["(R) Depth prepass"] --> B["(R) GBuffer pass"]
    B --> C["(C) Selection pass"]
    C --> D["(RT) Sparse pass"]
    D --> E["(C) Downrez pass"]
    E --> F["(RT) Reconstruction pass"]
    F --> G["DLSS"]
    G --> H["(C) Post pass"]

    classDef box fill:#eeeeee,stroke:#333333,stroke-width:2px,color:#000000
    classDef boldBox fill:#eeeeee,stroke:#333333,stroke-width:2px,color:#000000,font-weight:bold
    class A,B,C,G boldBox
    class D,E,F,H box
```

*(R) Rasterization · (C) Compute · (RT) Ray Tracing*

To give a brief overview, we can roughly divide what we're doing into 4 stages:

1. **Rasterization:** Again, we're trying to achieve global illumination with much less than 1 spp (`<< 1 spp`). You might imagine that specular (mirrorlike) surfaces require much crisper reflections than diffuse or rough surfaces, so we'd want to smartly allocate our samples. This can only be done when we have some information about what we're looking at, so we'll perform some rasterized passes to acquire that information, and along the way, we'll acquire information to rebuild primary hit data (first ray-scene intersections) to accelerate the pathtraced passes, and guide image data for DLSS.
2. **ORCA:** Here, we'll select which pixels we want to actually sample, then we'll perform the sparse and downrez passes (more on this later) to actually build the cache. The SHaRC cache updates are performed relatively in tandem with the ORCA cache construction (with an additional SHaRC resolve pass not depicted in the diagram).
3. **Render:** Here, we'll perform a reconstruction pass. That is, we'll use the primary hit data, compute additional lighting, then bounce and try to draw from our cache at the first indirect hit.
4. **Post:** We'll denoise the rendered output, then post-process the radiance data, tone-mapping and gamma correcting to translate it into the way your eyes actually perceive light.

### Rasterized Passes (Depth Prepass & G-Buffer Pass)

The view is rasterized twice. The depth prepass fills a depth buffer. The G-buffer pass depth-tests against it and writes five targets:

| Target | Format | Contents |
| :--- | :--- | :--- |
| **Albedo / emission** | `R16G16B16A16_SFLOAT` | **RGB:** base color (or emission on emissive surfaces). **A:** emission strength. |
| **Metal / transmission / IOR** | `R8G8B8A8_UNORM` | Packs metallic, transmission, and index of refraction (stored as `IOR - 1` to fit within `[0, 1]`). |
| **Linear depth** | `R32_SFLOAT` | **R:** view-space depth used to reconstruct the primary hit position. |
| **Normal / roughness** | `R16G16B16A16_SFLOAT` | **XYZ:** world-space shading normal. **W:** surface roughness. |
| **Motion vectors** | `R16G16_SFLOAT` | **RG:** clip-space screen velocity derived from previous and current view-projection matrices. |

Those images do 3 jobs:

1. **Selection** uses them to score each pixel for specular heuristics and to sample the first BSDF bounce.
2. The **sparse and reconstruction passes** reconstruct the primary hit from the G-buffer and start their rays there, so the camera ray is never traced.
3. **DLSS** reads the same images, plus the diffuse albedo, specular albedo, and specular hit distance that reconstruction fills in, as its guide buffers.

---

## ORCA

Aquarius Engine implements ORCA across four sequential GPU stages that rebuild the radiance cache every frame. The ORCA passes are **Selection**, **Sparse**, **Down-Resolution**, and **Reconstruction**.

### Selection Pass & Specular Heuristics

Uniformly selecting sparse pixels at random leaves sharp, glossy reflections undersampled and prone to blocky voxel artifacts. Instead, during the Selection pass, Aquarius Engine enforces a **6.25% pixel budget** while using **Specular Heuristics** to bias allocation toward specular surfaces. This is done through a three-step compute pipeline:

1. **Scoring Pass:** Samples each pixel's BSDF from the G-Buffer to compute a per-pixel selection probability, giving smooth/reflective surfaces a higher score than matte diffuse surfaces.
2. **Sum + Balance:** Sums per-pixel probabilities across the screen and rescales them against the target 6.25% budget so the sparse path count remains bounded regardless of camera angle or material density.
3. **Pixel Picking:** Compares each pixel's balanced probability against FAST noise and populates a compact pixel buffer of selected sparse pixels to trace.

| Uniform Random Selection (6.25%) | Specular Heuristic Selection (6.25%) |
| :---: | :---: |
| ![Uniform selection](img/selection_uniform.png) | ![Specular heuristic selection](img/selection_specular.png) |

### Sparse Pass

In our sparse pass, we obtain the 2D pixel coordinates of the selected rays from a buffer and launch ray-traced paths. Each path first loads its primary surface information from the G-buffer, avoiding the need to trace the camera ray again.

All valid sparse paths contribute to the ORCA hash map, while approximately two thirds are also selected to update the SHaRC radiance cache when enabled. With an ORCA sampling budget of 6.25% of full-resolution paths, this allocates approximately 4.17% to SHaRC updates, close to the 4% starting point suggested in NVIDIA’s SHaRC integration guide. Sharing these paths allows both caches to reuse the same traversal and shading work.

Each path launches along the presampled first-bounce direction stored in the first-bounce buffer, tracing up to maxBounces - 1 indirect segments because the primary G-buffer hit already counts as the first bounce. Radiance arriving from beyond the first indirect hit is accumulated and inserted into the finest LOD of the per-frame ORCA GPU hash map, using that hit’s position and incoming ray direction as the key. Direct lighting at the first indirect hit is excluded from this accumulation because it is evaluated separately when rendering.

If SHaRC is enabled, the selected SHaRC paths also update the SHaRC cache independently using per-segment radiance and throughput. All eligible paths that reach the bounce limit query SHaRC, if they were not selected for SHaRC updates. A successful lookup supplies an estimate of the remaining illumination. This contribution can be especially visible at lower bounce limits, where fewer lighting contributions are traced explicitly, adding light that would have been omitted when the path is truncated.


*Image at max bounce of 4, DLSS enabled:*

| SHaRC Disabled (~13.1 ms per frame) | SHaRC Enabled (~13.45 ms per frame) |
| :---: | :---: |
| ![SHaRC Disabled](img/sharc_disabled.png) | ![SHaRC Enabled](img/sharc_enabled.png) |

### Down-Resolution Pass

Once the finest voxels are populated, the Down-Resolution Pass propagates radiance from fine to coarse scales to guarantee broad spatial coverage:

- Runs 1 compute dispatch per LOD step, stepping bottom-up from the finest (`MIN_LOD = -4`) to the coarsest (`MAX_LOD = +3`) level. This folds each active voxel into its coarser parent entry linked via child address buffers.
- After the final dispatch, every coarser LOD holds the combined radiance and sample counts of all finer samples beneath it. This allows the full-resolution reconstruction pass to step up to a coarser level whenever a fine voxel lacks enough samples.

### Reconstruction Pass

For the remaining pixels on screen, the Reconstruction Pass avoids full multi-bounce tracing:

- Reads the primary surface from the G-buffer and importance-samples a single outgoing bounce without tracing a camera ray. Launches a single continuation ray to find the first indirect hit, evaluating the BSDF at that vertex.
- Terminates immediately at the first indirect hit and queries the multi-scale voxel hash map (from finest to coarsest LOD) to approximate incoming indirect radiance.
- Writes the combined direct, first-bounce, and cached indirect radiance to `radianceImage`, along with `diffuseAlbedoImage`, `specularAlbedoImage`, and `specHitDistImage` for DLSS Ray Reconstruction.

### DLSS Reconstruction

Since ORCA traces full paths for only ~6.25% of pixels and reconstructs the rest via single-bounce cache lookups, the raw output still contains a lot of noise. Aquarius Engine feeds the noisy radiance output alongside the rasterized G-Buffer guide images (normals, albedo, depth, motion vectors) into NVIDIA DLSS Ray Reconstruction to produce a temporally stable, clean final image.

<p align="center">
  <img src="img/DLSS-denoising-contrast.gif" alt="DLSS Ray Reconstruction Output" width="760" />
</p>

### SHaRC

[SHaRC](https://github.com/NVIDIA-RTX/SHARC/tree/main) is NVIDIA's radiance caching library for accelerating path-traced global illumination. Similar to ORCA, it stores lighting estimates in a world-space spatial hash grid, but combines samples across frames, allowing paths to reuse cached radiance instead of tracing every remaining bounce. Accuracy depends on the cache's spatial resolution and accumulated history.

In our renderer, SHaRC complements ORCA by estimating the illumination beyond the sparse pass's bounce limit. The existing sparse paths launched for ORCA can easily be used to update the SHaRC cache. This provides an alternative to capturing longer light paths, at the cost of some overhead for updating and querying, as well as an additional resolve pass.

### Query Jittering

Some problems identified in the default ORCA implementation included visible voxel boundaries and flickering on specular materials as samples changed between frames, with the latter being a major issue for us. Following the jittering approach described in *Massively Parallel Path Space Filtering*, we randomly offset each hash map query position within a disk in the surface's tangent plane, perpendicular to its normal.

In our implementation, the disk's radius scales with $2^{\text{LOD}}$, allowing queries to reach neighboring voxels at coarser levels as well. After denoising, query jittering allows these samples to produce smoother transitions between voxels and largely reduce visible flickering, improving consistency between frames.

---

## Performance Metrics

### Profiling and Optimizations

For a technique aimed at real-time applications, we would be amiss not to talk about performance metrics.

In truth, I didn't have as much time as I would have liked to profile and optimize, and plan to work on it more in the future. Still, here are some metrics, observations, and optimizations implemented.

Here's a screenshot from the timeline of an Nsight Graphics GPU trace of our application, where Vulkan debug labels were placed to distinguish different portions of the frame draw. The scene was the Pica Pica mini diorama (contained within the repository, [sourced here](https://sketchfab.com/3d-models/pica-pica-mini-diorama-01-45e26a4ea7874c15b91bd659e656e30d)), which is relatively simple (~76k triangles):

<p align="center">
  <img src="img/nsight_timeline.png" alt="Nsight Graphics GPU Trace Timeline" width="760" />
</p>

DLSS Ray Reconstruction absolutely dominates *(Kevin, don't laugh!)* the frame time, at ~9.76 ms for DLSS compared to ~4.5 ms for the rest of the rendering pipeline. We were using `NVSDK_NGX_PerfQuality_Value_DLAA`, in which the optimal render extent equals the swap chain extent (I didn't think it would be a fair comparison to use `...Quality` or `...Balanced`). Talking around, it seems the main reason for the large performance cost of RR is its reliance on tensor cores (which as a laptop GPU user, I am in want of).

This was unanticipated, and given more time, I would like to shop around for other denoising methods. Nevertheless, let's see what else we can optimize.

<p align="center">
  <img src="img/nsight_occupancy.png" alt="Nsight Graphics Shader Warp Occupancy" width="840" />
</p>

One thing that caught my attention was the number of unallocated warps in Active SMs. It seemed to me a potential problem for performance lay in the occupancy; per-thread register usage for the sparse and pathtraced passes sat at about 90, a little high in my estimations. A piece of low-hanging fruit seemed to be the payloads passed between shader stages:

```hlsl
struct HitPayload {
    float3 throughput = {};

    //TODO: Add weight for RR?
    float3 rayOrigin = {};
    float3 rayDir = {};
    float pdf = 0.f; //BSDF pdf of rayDir, or the light pdf of whatever was hit when the path ends on an emitter or the environment

    float3 directLight = {}; //Light sampling contribution, not yet attenuated

    uint2 seed = 0;
    bool gBufferWritten = false;

    // (review this) sharc adds
    float3 hitNor = {}; // ws normal, facing incoming ray
    float hitLen = 0.f; // length of curr segment
    float roughness = 1.f; // rghness of surface
};
```

By packing some of the fields where less precision seemed acceptable, I got this:

```hlsl
struct HitPayload {
    half3 throughput = {};
    half3 directLight = {};

    uint2 seed = 0;
    half2 norWorld = {};

    half hitLen = 0.h;
    half roughness = 1.h;

    half pdf = 0.h;
};
```

As an aside, unit 3D vectors can be compressed into 2 floats with a technique called **octahedral encoding**, wherein the end is projected onto an octahedral face and unfolded into a square. It preserves the distribution of directions quite well, and is a quite creative method! To give a quick visual representation:

<p align="center">
  <img src="img/octahedral_encoding.png" alt="Octahedral Normal Encoding Diagram" width="600" />
</p>

*Source: [jcgt.org/published/0003/02/01/paper.pdf](https://jcgt.org/published/0003/02/01/paper.pdf)*

I took a similar approach to the payload for the sparse pass, decreasing register usage by about 20 for both. However, this didn't really affect the performance. I currently suspect most of the costs lie in retrieving texture data.

Originally, we had stored the raw scores in the alpha channel of the radiance image, but this didn't seem a good idea, as there wasn't a single point at which radiance and score would both be needed, and the fact that each pixel now occupied 4 bytes would probably interfere with our ability to coalesce writes. Therefore, we separated radiance and score into separate images. Obviously, none of this benefits the sparse reads though, as well, they're sparse. Still, this significantly boosted the performance of the selection pass, from **0.78 ms to 0.25 ms**.

---

## Build Instructions

This project was made in **Vulkan 1.4**, and uses hardware-accelerated ray tracing and DLSS Ray Reconstruction, which require **NVIDIA RTX GPUs**.

1. First, [ensure you have the Vulkan SDK installed](https://vulkan.lunarg.com/).
2. Clone the repository with its submodules:
   ```bash
   git clone --recursive https://github.com/SomeInternet/Aquarius-Engine.git
   ```
   *(If you already cloned without `--recursive`, run `git submodule update --init --recursive`.)*
3. Configure the project using **CMake GUI** (4.4.0 was used, though earlier versions matching the CMake 3.22 minimum should work).
4. Once the project files are generated, open the `.sln` file in Visual Studio and build it.

> [!NOTE]
> The shaders for this project were written in **Slang**. Visual Studio and Visual Studio Code both have extensions for Slang syntax highlighting (though the one in Visual Studio acts a little funny a lot of the time…).

### Linux Specific Commands

1. Run the following command to compile the project
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DAQUARIUS_DLSS=ON && cmake --build build --config RelWithDebInfo
```
2. Run the binary
```bash
./build/bin/Aquarius-Engine 
```

---

## Citations

Here is a list of the resources we used for this project. We're grateful for the immense amount of knowledge and resources available out there, without which our work would not be possible, and highly encourage you to check them out!

- **[SIGGRAPH 2026, Advances in Real-Time Rendering talk — Speeding Up Path Tracing via ORCA (Online Radiance Cache Acceleration), Jon Greenberg, EA SEED](https://advances.realtimerendering.com/s2026/index.html#orca_ea_seed)**
  - Contains a link to the original slides from the talk, containing implementation details, considerations, and reference material.
- **[Massively Parallel Path Space Filtering — Binder et al.](https://arxiv.org/abs/1902.05942)**
  - Discusses the theory behind path space filtering and massively parallel path space filtering using GPU hash maps. An excellent read, as mentioned earlier!
- **[NVIDIA RTXDI SDK — SHaRC Library and Documentation](https://github.com/NVIDIA-RTX/SHARC)**
  - Contains the shader files for SHaRC, as well as an integration guide to integrating it into an existing pathtracer.
- **[Khronos Group — Vulkan Documentation](https://docs.vulkan.org/spec/latest/index.html)**
  - One exciting opportunity presented by this project was experimenting with modern Vulkan features like descriptor heaps. The Vulkan documentation is of course *the* resource for looking things up.
- **[NVIDIA DLSS](https://developer.nvidia.com/rtx/dlss)**
  - Should contain PDFs detailing implementation details.
- **[VkGuide](https://vkguide.dev/)**
  - A very helpful Vulkan resource for starting to think about engine architecture and abstractions. [Mangetsu Engine](https://github.com/SomeInternet/Mangetsu-Engine), the base engine this project was built from, was informed by VkGuide!
- **[Pica Pica Assets](https://github.com/SEED-EA/pica-pica-assets)**
  - Couldn't help but notice the mention of EA SEED's Halcyon engine, and the test scene used in their presentation. We used some of their assets in testing our implementation, linked here.
- **Amazon Bistro Scene**
- **glTF Sample Models**

## Other Libraries

- **SDL3** — For windowing and event handling.
- **GLM** — For linear algebra!
- **VkBootstrap** — An excellent utility for cutting down on Vulkan boilerplate, like picking devices, setting up extensions, etc. Despite the infamous reputation, your first Vulkan program need not be 1,000 lines of code!
- **VMA** — A library that massively simplifies memory management in Vulkan.
- **ImGui** — A lightweight library for GUIs.
- **TinyglTF** — For glTF loading.
- **STB** — For image loading.
