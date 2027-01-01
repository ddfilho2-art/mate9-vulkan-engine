# R12 — Texture & Sampling

## Base and isolation
- Base: R11 approved commit `f9d0e0e035040cae54a925decd9d17a7cc1cf06f`.
- Branch: `bringup/mate9-r12-texture-sampling`.
- R10 and R11 remain unchanged and installable.

## Objective
Prove a sampled Vulkan texture in a real graphics pipeline and present the result through the already validated Android WSI path.

## Shader contract
- Vertex shader generates a full-screen quad from `gl_VertexIndex` and exports normalized UVs.
- Fragment shader samples `set=0, binding=0` using `sampler2D`.
- No vertex buffer is needed.

## Required native implementation
1. Resolve and validate image, memory, buffer, descriptor, sampler and barrier entrypoints.
2. Create a small deterministic RGBA8 diagnostic texture (8x8 or 16x16) in host staging memory.
3. Create a sampled optimal-tiled image; select a compatible memory type using the physical-device memory properties.
4. Upload staging buffer to image with explicit UNDEFINED -> TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL transitions.
5. Create image view, sampler, descriptor-set layout/pool/set and update binding 0.
6. Create the R12 pipeline using the new shader modules and descriptor-aware pipeline layout.
7. Bind descriptor set and draw six vertices into each acquired swapchain image; retain R11's serialized fence/present sequence.
8. Destroy all R12 resources in reverse dependency order, after device idle.

## Diagnostic texture
Use four large color quadrants (red, green, blue, yellow) with a high-contrast white/black center marker. This makes UV orientation, channel order, filtering and sampling visible without relying on subtle colors.

## Acceptance criteria
- CI compiles both GLSL shaders to SPIR-V and embeds them.
- Runtime logs PASS separately for texture image allocation/bind, staging upload, layout transitions, view, sampler, descriptor layout/pool/set/update, R12 graphics pipeline, draw, submit and present.
- 500/500 acquire/draw/submit/present with zero failures.
- User visually confirms the four-quadrant texture and center marker.
- Do not label as zero-copy: the validated R9 backend still copies AHardwareBuffer pixels to ANativeWindow on CPU.
- Do not claim game compatibility or FPS gains from this correctness test.

## Failure classification
A missing entrypoint, unsupported format/usage, incompatible memory type or failed Vulkan result must be reported as BLOCKED or FAIL with the exact operation and VkResult. No silent fallback to the R11 solid-color shader.
