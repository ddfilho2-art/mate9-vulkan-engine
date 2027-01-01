# R13 — GPU Readback & Numerical Texture Validation

## Base and isolation
- Base: R12 approved branch `bringup/mate9-r12-texture-sampling`.
- Branch: `bringup/mate9-r13-gpu-readback`.
- Keep R10, R11 and R12 branches/packages unchanged.

## Objective
Add an independent numerical proof that the R12 fragment shader sampled the uploaded texture and wrote the expected colors to a GPU render target. Keep the proven Android WSI presentation path as a separate visual check.

## Proposed execution
1. Reuse R12's texture image, staging upload, sampler, descriptor set, shader modules and graphics pipeline.
2. Create an offscreen RGBA8 image with `COLOR_ATTACHMENT_BIT | TRANSFER_SRC_BIT`, compatible device memory, image view and framebuffer.
3. Use a render pass compatible with the R12 pipeline; its final layout must be `TRANSFER_SRC_OPTIMAL`.
4. Render the same full-screen textured quad into the offscreen image.
5. Add explicit color-attachment-write -> transfer-read synchronization and copy the image into a host-visible readback buffer with `vkCmdCopyImageToBuffer`.
6. Add transfer-write -> host-read synchronization, wait for completion, map the buffer and invalidate mapped memory if it is non-coherent.
7. Compare selected pixels against the known 16x16 source texture. Account for nearest filtering, UV orientation, framebuffer coordinate origin and exact quad interpolation. Log actual RGBA values and tolerance for each sample.
8. Keep swapchain presentation and visual confirmation as an independent check; do not claim readback PASS if any required pixel comparison fails.

## Pixel checks
- Sample interior points of red, green, blue and yellow quadrants (avoid boundaries).
- Sample the center black/white marker at known texel centers.
- Verify alpha and channel ordering.
- Log coordinates, expected RGBA, actual RGBA, absolute error and pass/fail.
- Use a small documented tolerance for UNORM conversion; no broad tolerance that could hide wrong channels or orientation.

## Required diagnostics
- Format feature support for color attachment and transfer source.
- Exact VkResult for image, memory, view, framebuffer, command, submit and map operations.
- Selected memory type flags for offscreen image and readback buffer.
- Non-coherent invalidate result when required.
- Pixel comparison totals and mismatch coordinates.
- Existing 1/10/100/500 present tiers retained, but numerical validation should run once, not once per frame.

## Acceptance criteria
- CI builds the APK and embeds the same R12 shaders.
- Offscreen image allocation and framebuffer creation PASS.
- GPU draw and image-to-buffer copy complete.
- All selected quadrant and marker samples match expected RGBA values.
- Existing 500/500 swapchain acquire/draw/submit/present remains PASS.
- User visually confirms the quadrant image.
- Explicitly state that this is correctness validation, not zero-copy or a game-performance benchmark.

## Important implementation constraints
- Do not assume swapchain images support `TRANSFER_SRC`; the current Mate 9 surface advertises usage `0x12`, which does not include `TRANSFER_SRC_BIT`.
- Read back from the dedicated offscreen image instead.
- Check render-pass/pipeline compatibility rather than assuming handles can be mixed.
- Keep R12 unchanged and report R13 independently.
