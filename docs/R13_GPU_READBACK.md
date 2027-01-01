# R13 — GPU Readback & Numerical Texture Validation

## Base and isolation
- Base: validated R12 texture-sampling implementation.
- Branch: `bringup/mate9-r13-gpu-readback`.
- Package: `com.ddfilho2.mate9vulkan.surfaceprobe.r13readback`.
- R10, R11 and R12 branches/packages remain unchanged.

## Objective
Add an independent numerical proof that the R12 fragment shader sampled the uploaded texture and wrote expected RGBA values to a GPU render target. Keep Android WSI presentation as a separate visual/API check.

## Implementation
1. Reuse the R12 16x16 RGBA8 texture, staging upload, sampler, descriptor set, SPIR-V shaders and graphics pipeline.
2. Create a dedicated offscreen RGBA8 image with `COLOR_ATTACHMENT_BIT | TRANSFER_SRC_BIT`, allocate/bind compatible memory, and create its image view.
3. Create a second render pass with the same attachment format/sample count and compatible color subpass. Its final layout is `TRANSFER_SRC_OPTIMAL`; the existing R12 graphics pipeline is used with this compatible render pass.
4. Create a framebuffer for the offscreen image, using the same extent/viewport as the swapchain.
5. Draw the textured quad once into the offscreen framebuffer.
6. Copy the offscreen image to a `TRANSFER_DST` buffer with `vkCmdCopyImageToBuffer`.
7. Add transfer-write to host-read buffer synchronization, wait for the fence, map memory, and invalidate non-coherent memory before CPU reads.
8. Compare eight known texels: four quadrant interiors and four checker-marker texels. Coordinates are derived from source texel centers and target extent. RGBA channel tolerance is 2/255.
9. Run the existing 1/10/100/500 Android swapchain presentation tiers after numerical readback succeeds.

## Pixel expectations
| Sample | Source texel | Expected RGBA |
|---|---:|---|
| Red quadrant | (2,2) | (255,0,0,255) |
| Green quadrant | (13,2) | (0,255,0,255) |
| Blue quadrant | (2,13) | (0,0,255,255) |
| Yellow quadrant | (13,13) | (255,255,0,255) |
| Marker black A | (6,6) | (0,0,0,255) |
| Marker white A | (7,6) | (255,255,255,255) |
| Marker white B | (6,7) | (255,255,255,255) |
| Marker black B | (7,7) | (0,0,0,255) |

The expected sample coordinates intentionally avoid quadrant boundaries and use interior texel centers. The report logs target pixel coordinates, source texel, expected RGBA, actual RGBA, and per-sample PASS/FAIL.

## Acceptance criteria
- CI compiles and packages a separate R13 APK.
- RGBA8 format supports sampled image, color attachment, transfer source and transfer destination features.
- Offscreen image allocation/bind, compatible render pass/framebuffer, host-visible readback buffer and memory binding PASS.
- GPU draw and image-to-buffer copy complete; non-coherent memory is invalidated when needed.
- All 8 samples match expected RGBA values within tolerance 2.
- Existing 500/500 swapchain acquire/draw/submit/present remains PASS.
- User visually confirms the quadrant image on the SurfaceView.
- Overall R13 PASS requires both numerical readback and swapchain presentation to pass.

## Constraints and interpretation
- Do not read from swapchain images: Mate 9 surface usage does not advertise `TRANSFER_SRC_BIT`.
- Dedicated offscreen image avoids that limitation.
- Render pass compatibility is required because the graphics pipeline was created against the R12 swapchain render pass; attachment format/sample count and subpass color attachment topology are kept compatible, while the offscreen render pass ends in `TRANSFER_SRC_OPTIMAL`.
- Backend presentation still copies AHardwareBuffer pixels to ANativeWindow through the CPU. This is not zero-copy.
- This is a correctness/readback test, not a game compatibility test or FPS benchmark.
- Any failed VkResult, unsupported format feature, memory selection failure, map/invalidate failure, or pixel mismatch must remain visible as FAIL/BLOCKED with exact diagnostics.
