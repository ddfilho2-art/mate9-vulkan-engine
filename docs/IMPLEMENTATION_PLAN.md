# R8 — integração de runtime e auditoria WSI Android (01/01/2027)

## Evidência de dispositivo recebida do R7

Relatório consolidado do Mate 9 MHA-AL00, Android 9 / API 28, pacote com.ddfilho2.mate9vulkan.surfaceprobe.r7stress:

- PanVK ICD carregado no UID normal do APK; instância Vulkan e dispositivo gráfico criados.
- AHardwareBuffer RGBA8 alocado, consultado, importado como memória Vulkan, vinculado a VkImage e usado em operações GPU. Os padrões GREEN, RED, BLUE, WHITE e BLACK foram conferidos pixel a pixel pelo staging Vulkan e pela leitura CPU direta.
- Importações AHB BLOB/DMA-BUF documentadas no relatório, incluindo buffers independentes usados nos dois sentidos CPU/GPU.
- R7 PanVK-owned DMA-BUF repeat/size stress: **12/12 ciclos aprovados**, 0 falhas e 0 bloqueios, nos tamanhos 64 KiB, 256 KiB, 1 MiB e 4 MiB.
- O resumo automático informa 71 marcadores PASS, 0 FAIL e 0 BLOCKED. Essa contagem é auxiliar; os critérios funcionais acima são a evidência principal.

Isto confirma o caminho de memória testado. Não marca por si só o gate de apresentação Android como aprovado.

## Objetivo do R8

O APK R8 recebe pacote próprio (com.ddfilho2.mate9vulkan.surfaceprobe.r8wsi) e preserva a possibilidade de manter o R7 instalado lado a lado.

A bateria integrada mantém as verificações existentes de Kbase, PanVK, compute, renderização offscreen, AHB e Surface CPU-copy. Ao final acrescenta uma auditoria WSI independente:

1. Enumerar as extensões de instância anunciadas pelo ICD PanVK importado.
2. Verificar VK_KHR_surface e VK_KHR_android_surface.
3. Quando ambas forem anunciadas, criar uma VkSurfaceKHR real sobre a SurfaceView do próprio APK.
4. Consultar suporte de apresentação das filas gráficas, capacidades da superfície, formatos e modos de apresentação.
5. Verificar VK_KHR_swapchain, criar um VkDevice com a extensão habilitada quando os pré-requisitos estiverem presentes e resolver as funções de criação, destruição, aquisição e apresentação.

O R8 é uma **auditoria de capacidade**, não um teste de apresentação: não cria VkSwapchainKHR, não adquire imagens e não chama vkQueuePresentKHR. Essas operações só serão adicionadas quando o ICD demonstrar que expõe a cadeia de extensões e funções necessária.

## Limitação de build que precisa ser medida

O build atual do PanVK usa GRALLOC=0. O script também transforma os stubs de libhardware e libsync em funções locais que retornam ENOSYS, evitando dependências privadas não acessíveis no namespace comum de um APK. Isso é intencional para o bring-up offscreen, mas pode impedir o backend Android WSI. O R8 mede o que o ICD realmente anuncia no Mate 9, sem presumir suporte com base no fato de a SurfaceView aceitar buffers CPU-copy.

## Critérios do resultado

- PASS da auditoria: VkSurfaceKHR criada, fila de apresentação confirmada, capacidades/formatos/modos consultados e funções de swapchain presentes.
- BLOCKED: falta uma extensão, superfície, fila de apresentação ou função. A saída deve nomear o requisito ausente.
- FAIL: o ICD anuncia suporte, mas uma chamada que deveria funcionar retorna erro ou a função não é resolvida.
- PENDING: criação real da swapchain, aquisição, renderização e apresentação de pelo menos 300 quadros, resize/recreate e sincronização.

Nenhum resultado R8 será descrito como swapchain funcional sem a etapa de criação e apresentação real.

---

## R7 implementation — repeated PanVK-owned DMA-BUF lifecycle stress

Branch: `bringup/mate9-r7-dmabuf-stress`, based on the R6 own-export branch.

R7 preserves the R6 test case implementation and changes the battery driver to a fixed 4 × 3 matrix: 64 KiB, 256 KiB, 1 MiB and 4 MiB, each executed three times. Each case creates a new VkDevice, allocates and exports a PanVK-owned DMA-BUF, verifies GPU write and CPU-to-GPU readback where supported, then destroys all Vulkan objects and closes the FD. The complete matrix is 12 independent lifecycles.

The workload is bounded; no long-running thermal soak is included. The report has an explicit 12-case acceptance summary. This tests allocator/device reinitialization repeatability and FD/resource cleanup, but not cross-device import or WSI.

The R7 APK uses a distinct application ID suffix `.surfaceprobe.r7stress` so the R6 baseline can remain installed and available for comparison. Build and static validation must pass before requesting a handset run. Handset validation remains PENDING until the R7 APK report is returned.

---

# Implementation plan and acceptance gates

## Diagnostic round 4 — handset evidence (2026-12-30, Mate 9 MHA-AL00)

Package: `com.ddfilho2.mate9vulkan.surfaceprobe.round4`, app UID 10213, Android 9 / API 28. The imported ICD remained pinned at SHA-256 `30c5c5df37c14125bd790515af83ff5710db7a12a6f18f32ed1c8e71cb3b2b22`.

- **Kbase and normal PanVK path: PASS.** JM UAPI 11.10 and GET_GPUPROPS pass; GPU ID `0x60a00002`. Both PanVK initialization cycles pass 300/300 compute dispatches with exact `0x12345678` readback, 100/100 offscreen draws, expected center/background pixels, and ordinary-image clear controls.
- **RGBA8/AHB capability queries: PASS.** Five queried external usage combinations report importable/compatible AHB support. RGBA8 optimal features are `0xdd83`; required color/transfer mask `0xc080` is present. The LINEAR DRM modifier is advertised with the required features.
- **AHB RGBA8 import/bind: PASS; GPU access: FAIL 0/3.** Android allocates the requested 64x64 RGBA8 AHB with all recommended usage bits. PanVK queries allocationSize 16384 / memoryTypeBits `0x3`, creates the external VkImage, imports the AHB, and binds it. Five colors fail full-image Vulkan-staging and Android CPU-mapping readback. Mesa logs unknown Huawei gralloc handle layout and assumes linear; Kbase reports event `0x4002` and `0x42`.
- **AHB BLOB / GPU_DATA_BUFFER import/bind: PASS; GPU access: FAIL 0/9.** Valid 64 KiB, 256 KiB and 1 MiB BLOB objects import and bind as VkBuffers in all three cycles, using separate AHB allocations for GPU-write and GPU-read directions. CPU pattern preflight passes 9/9, but GPU FillBuffer and GPU buffer-copy results fail 9/9 in both directions. All BLOB cases report importable/compatible external buffer properties, correct allocation sizes, and compatible memory type bits. Mesa logs `unsupported native buffer format 0x21`.
- **Kbase event interpretation:** `0x42` is `BASE_JD_EVENT_JOB_READ_FAULT`; `0x4002` is `BASE_JD_EVENT_JOB_CANCELLED`. The latter may be a follow-on cancellation. These event codes identify a GPU job read fault/cancellation, but do not by themselves identify the faulty address or root cause.
- **Android Surface CPU-copy bridge: PASS 300/300.** 300 GPU-rendered offscreen frames are copied to the ANativeWindow BufferQueue; average 16.974 ms per posted buffer. This is not `VK_KHR_swapchain` or native Vulkan WSI.

**Diagnosis:** failure is no longer isolated to the Huawei RGBA8 gralloc/modifier path. A valid AHB BLOB VkBuffer reproduces the GPU-side read fault while CPU read/write, PanVK compute, ordinary images, and offscreen graphics remain functional. The root cause is not yet proven; the current evidence points at the PanVK/Kbase imported DMA-BUF GPU mapping/access path rather than merely an RGBA tiling interpretation.

## Next diagnostic driver build — synchronous Kbase job-header reporting

The source already has `panvk_kbase_report_faults()`, which reads back each job header's status, job type/index/dependencies and fault pointer. The Mate 9 JM path uses the synchronous `panvk_queue_submit_batch()` branch; that branch previously logged only “the kbase submission did not complete” and did not call the detailed reporter. The async submit callback did call it, but the failed handset workload is on the synchronous path.

A small local patch is therefore applied to the pinned PanVK source commit `f43437501d8cd8c0733327adaf87d818d86ce64b` during the API 28 build:
1. On synchronous Kbase submission failure, pass the affected command buffer to the existing job-header reporter.
2. Include the JC pointer and six raw header words alongside decoded status/type/index/dependency fields and the 64-bit fault address.
3. Keep the upstream source commit pinned; archive the complete local source diff and its SHA-256 in the driver build artifact/manifest.

This is instrumentation only, not a driver fix. The next handset run should use the newly built ICD with the existing round4 diagnostic APK. The report must capture the per-job status and nonzero/zero fault address before choosing whether to change DMA-BUF import, VA mapping, synchronization, or memory-type selection.

---


## Diagnostic round 3 — raw DMA-BUF buffer path isolation

Handset evidence from `Mate 9 Vulkan - Diagnóstico 2` (2026-12-30 11:22–11:23 -03:00):

- Kbase JM UAPI 11.10 / GET_GPUPROPS PASS; GPU product 0x60a0, raw GPU ID 0x60a00002.
- PanVK baseline PASS twice: 600/600 compute submits/fences, exact 0x12345678 readback, 200/200 offscreen draw/fence cycles, and ordinary-image `vkCmdClearColorImage` readback 2/2.
- AHB image allocation, queried usage (0x20000a00 required / 0x20000a22 actual), image creation, DMA-BUF memory import and bind PASS in all 3 cycles.
- AHB image GPU writes FAIL in 3/3 cycles: first green clear did not change CPU-visible bytes. Mesa logged ARM unknown handle layout -> linear fallback, Kbase event 0x4002 / atom not DONE, and incomplete PanVK submission. Fence success alone is not accepted as job-completion proof.
- Native handle: 2 FDs / 61 ints; largest FD 16,384 bytes, auxiliary FD 4,096 bytes; magic 0x03141592 at native-handle data index 2. Known Exynos/MediaTek parser offsets do not match this Huawei layout.

Round 3 adds two diagnostics without modifying the pinned PanVK ICD:

1. Enumerate RGBA8 DRM modifiers and report whether LINEAR is advertised with color-attachment/transfer features.
2. After the AHB image/device context is fully torn down, create a fresh Vulkan device and import the same largest AHB DMA-BUF FD as a `VkBuffer` using `VK_EXT_external_memory_dma_buf` + `VK_KHR_external_memory_fd`. The probe queries both native-handle FDs, performs a GPU fill, releases ownership to FOREIGN, then checks four CPU-visible byte samples.

This raw DMA-BUF-to-`VkBuffer` test deliberately bypasses Android AHB image-import/gralloc-modifier parsing. It is not a BLOB/GPU_DATA_BUFFER AHB-conformance test and does not claim an image-layout fix. Its outcome is reported separately from the AHB image battery.

New side-by-side package: `com.ddfilho2.mate9vulkan.surfaceprobe.round3`; app label: `Mate 9 Vulkan - Diagnóstico 3`. The round2 APK/data remain untouched; import the same pinned `libvulkan_panfrost.so` into round3 once.

**Build validation — PASS.** Final source commit: `b8bfbe11572026d4bfcc442b2b90b5c5248653c5`. GitHub Actions run 191 / job 163340860696 completed successfully (`BUILD SUCCESSFUL`; PowerShell validation also passed). Package: `com.ddfilho2.mate9vulkan.surfaceprobe.round3`; app label: `Mate 9 Vulkan - Diagnóstico 3`. APK size: 357,842 bytes. APK SHA-256: `6e0eb61d23b012bc5e27933749f55358a698dc1dcc1de24bfa605db178c50b90`. Workflow artifact ID: `18249248521`. ZIP integrity passed; embedded `libmate9vk.so` is ELF64/AArch64 for Android API 28, NDK r29, with Kbase, AHB and PanVK JNI entrypoints.

**Handset validation — PENDING.** Install the side-by-side round3 APK, import the unchanged pinned ICD into this app's private storage, run the full battery, and inspect the report's RGBA8 modifier list plus independent raw DMA-BUF-to-`VkBuffer` GPU-fill/readback result. The raw-buffer probe is diagnostic only; no AHB image GPU-access fix or WSI pass is claimed.

## Diagnostic round 2 — build and handset validation pending

This round changes only the diagnostic APK; it does not replace the known-good PanVK ICD binary.

- Adds a control that executes the same `vkCmdClearColorImage` meta path on an ordinary PanVK-owned RGBA8 image, then copies the pixels back and checks five magenta sample positions. It has no Android external-memory import or FOREIGN queue-family ownership.
- Queries `VkAndroidHardwareBufferUsageANDROID` through `vkGetPhysicalDeviceImageFormatProperties2` for the exact external RGBA8 image format/usage and AHB handle type before allocating the buffer. Allocation uses the returned GPU/vendor flags plus CPU read/write; the actual Android descriptor is checked against the queried flags.
- Avoids querying DRM modifier properties or subresource layout on the app-created OPTIMAL-tiling image, because those queries are restricted to images created with DRM modifier tiling. Instead, it logs the AHB descriptor stride, native-handle FD sizes and raw integer payload for offline layout decoding.
- Optionally inspects the AHB native handle through a dynamically resolved VNDK accessor, logging FD count/sizes, the largest-FD fallback candidate and integer payload. It adds no new private link-time dependency.
- AHB diagnostics use `PANVK_DEBUG=startup,trace,dump` and a larger log capture. AHB PASS classification rejects Mesa/Kbase incomplete-submission messages even when the fence wait reports success.
- The normal-image clear result is reported independently. A clear-path error does not suppress the second compute/offscreen initialization cycle or the AHB cycles.
- New package: `com.ddfilho2.mate9vulkan.surfaceprobe.round2`, app label `Mate 9 Vulkan - Diagnóstico 2`. It installs alongside the existing fullsuite APK; its private storage is separate, so the pinned ICD must be imported into this app once.

**Build validation — PASS.** Final source commit: `f0ec422cb957a9419706ca12b88f83c05e982003`. GitHub Actions run 185 / job 163324119342 completed successfully (`BUILD SUCCESSFUL`). APK package: `com.ddfilho2.mate9vulkan.surfaceprobe.round2`; app label: `Mate 9 Vulkan - Diagnóstico 2`. APK size: 314,850 bytes. APK SHA-256: `8756e4131e38ab1c1af570b0deba549cc84d6e32795bfec68dbd5223cb60614f`. Workflow artifact ID: `18248006493`. Archive and APK ZIP integrity checks passed; embedded `libmate9vk.so` is ELF64/AArch64 for Android API 28, NDK r29, with Kbase, AHB and PanVK JNI entrypoints.

**Handset validation — PENDING.** This is a diagnostic build, not an AHB GPU-access fix. Keep Gate 5B-2 in FAIL until the new TXT report demonstrates the ordinary-image clear result, the queried-vs-actual AHB usage, the native-handle FD metadata and repeated GPU-write/readback evidence.

The project advances by evidence gates. A later gate cannot be marked passed because an earlier one merely compiled. Testing is performed by the APK itself, not by games or emulators.

## Latest device retest — 2026-12-29 (22:23–22:24, -03:00)

Device: Huawei Mate 9 MHA-AL00 / hi3660 / Mali-G71 MC8, Android 9 API 28, app UID 10209, package `com.ddfilho2.mate9vulkan.surfaceprobe.fullsuite`. ICD SHA-256 remains `30c5c5df37c14125bd790515af83ff5710db7a12a6f18f32ed1c8e71cb3b2b22`.

- **Gate 0 / Kbase: PASS.** APK opened `/dev/mali0` O_RDONLY and O_RDWR. JM UAPI 11.10 negotiated; GET_GPUPROPS returned and parsed 711 bytes. GPU product ID `0x60a0`, raw ID `0x60a00002`, shader mask `0xff`.
- **Gate 2 / direct ICD: PASS.** PanVK loaded in the app process and identified `PanVK-G71 MC8`, Vulkan API 1.3.370.
- **Gate 3 / compute: PASS.** Two independent initialization/cleanup cycles, 300/300 submissions/fences each (600 total); exact readback `0x12345678` in both.
- **Gate 4 / offscreen graphics: PASS.** Two cycles, 100/100 draws each (200 total); expected center `(26,204,51,255)` and background `(0,0,0,255)` matched.
- **Gate 5B-1 / AHB allocation-import-bind: PASS.** Three independent cycles allocated 64x64 RGBA8 buffers (stride 64, usage `0x322`), verified initial CPU write/readback, obtained allocationSize 16384 and memoryTypeBits `0x3`, created the external VkImage, imported AHB memory and bound it.
- **Gate 5B-2 / GPU write into imported AHB: FAIL, 0/3 cycles.** In all three independent cycles the first GPU GREEN clear did not change the center pixel: CPU readback remained `(26,204,51,255)` instead of `(0,255,0,255)`. Each cycle logs `AHB GPU WRITE/CPU READBACK RESULT: FAIL`.
- Kbase/Mesa log: `atom 1 finished with event code 16386, not DONE`; `panvk: the kbase submission did not complete`; job diagnostic `status 0x0 type 9 index 1 deps 0,0 fault 0x0`. Decimal 16386 is `0x4002`, the Kbase `BASE_JD_EVENT_JOB_CANCELLED` software event. PanVK's queue callback reports the incomplete submission but this source revision still signals the associated synchronization objects; therefore a successful fence wait alone is not proof that the GPU command wrote the image. Job status 0 is consistent with a job that did not start, and fault address 0 does not establish an MMU/bus fault.
- Mesa continues to report `ARM gralloc: unknown handle layout (2 fds, 61 ints, magic at 2, request format 0x1 stride 64); taken as linear`. The fallback parser could not identify this Huawei native-handle layout and selected a linear interpretation; that interpretation must be validated, not assumed. Reported allocation size (16384) equals 64x64x4 and is consistent with linear RGBA8, but is not by itself proof of the physical layout.
- Stability suite elapsed 1327 ms; PSS delta +439 kB; native heap delta +6320 bytes. These memory deltas are informational only.
- **Gate 5A / Surface CPU-copy and real VkSwapchainKHR: NOT RUN in this battery.** The report records Surface create/destroy lifecycle callbacks only. No Vulkan swapchain is claimed.

### Gate 5B-2 diagnosis work before the next handset build

The current failure is isolated to GPU execution/access against the imported AHB; Kbase identity, ICD/device creation, compute and ordinary offscreen drawing remain passing. Do not classify this as a confirmed Mali hardware fault or as a proven gralloc-layout fault yet.

Next diagnostic build should:
1. Add a control test that runs the same `vkCmdClearColorImage` meta path on an ordinary PanVK-owned image, so a general clear/fragment-job problem is separated from AHB-specific import/layout/ownership.
2. Enable PanVK's supported `PANVK_DEBUG=trace,dump` (the driver parser supports `trace`, `dump`, `cs`, and `sync`); capture a substantially larger Mesa log. Keep `sync` optional because its fault path can abort.
3. Query `VkAndroidHardwareBufferUsageANDROID` in the output pNext of `vkGetPhysicalDeviceImageFormatProperties2`, and compare required Android usage bits against the actual AHB descriptor before allocation/import.
4. Record the dma-buf fd selected from the two-fd native handle, fd size, imported DRM modifier, stride/offset and `vkGetImageSubresourceLayout` results. The current ARM gralloc fallback does not recognize the handle and assumes linear.
5. Separate queue ownership acquire, command execution, queue completion, foreign release and CPU lock/readback outcomes in the report. Do not treat fence signaling as proof of successful GPU execution when the Kbase submission callback reports `ok=false`.

Do not proceed to Android Surface WSI or swapchain implementation until this GPU-write gate is explained and passes.

## Latest device evidence — 2026-12-29 (21:57, -03:00)

Device: Huawei Mate 9 MHA-AL00, Kirin 960 / Mali-G71 MC8, Android 9 / API 28, app UID 10208. Candidate ICD SHA-256: `30c5c5df37c14125bd790515af83ff5710db7a12a6f18f32ed1c8e71cb3b2b22`.

- **Kbase / GPU identity: PASS.** JM UAPI 11.10 and GET_GPUPROPS succeeded; product ID `0x60a0`, raw GPU ID `0x60a00002`, shader/core mask `0xff`.
- **Direct ICD / device creation: PASS.** PanVK identifies `PanVK-G71 MC8`, creates a Vulkan 1.3.370 instance/device and compute queue.
- **Compute / offscreen graphics: PASS.** Two initialization/cleanup cycles each completed 300/300 compute fence submissions and 100/100 offscreen draws; exact compute readback and expected RGBA pixels matched.
- **Android AHardwareBuffer allocation/import/bind: PASS.** The APK allocated a 64x64, one-layer RGBA8 AHB with stride 64 and usage `0x322`; CPU write/readback matched `(26,204,51,255)`. PanVK returned allocationSize 16384 and memoryTypeBits `0x3`, created an external RGBA8 VkImage, imported the AHB with a dedicated allocation, and `vkBindImageMemory` returned success. The report contains two identical successful AHB probe sections. This proves allocation/import/bind, not GPU execution against the imported image.
- **AHB gralloc-layout caveat:** Mesa logged `ARM gralloc: unknown handle layout (2 fds, 61 ints, magic at 2, request format 0x1 stride 64); taken as linear`. This fallback is not an independent proof of the Huawei buffer's physical layout. The next gate must have PanVK write a known pattern into the imported AHB and verify it through CPU lock/readback, after explicit queue-family ownership and synchronization. Also query `VkAndroidHardwareBufferFormatPropertiesANDROID` and validate the returned Vulkan format/features before image use.
- **AHB image memory requirements observation:** `vkGetImageMemoryRequirements` reported size 0, alignment 4096, reqBits `0x7`; the test selected the intersection with AHB memoryTypeBits (`0x3`) and allocated using the AHB-reported allocationSize. Record this for follow-up; do not substitute this zero for the AHB allocationSize.
- **Android Surface CPU-copy bridge: INTERMITTENT / INCOMPLETE.** A run in the preceding 21:49 report posted 300/300 buffers, but a second run on the same screen failed on frame 208: `ANativeWindow_unlockAndPost` returned `-22` (`EINVAL`) after 207 posts, and Java subsequently reported the Surface invalid with the lifecycle callback marking it destroyed. This is a Surface/BufferQueue lifecycle failure, not a PanVK compute or offscreen-render failure. A Surface-destruction cancellation/join path is still required.
- **WSI / real Vulkan swapchain: NOT TESTED.** Neither the CPU-copy bridge nor the AHB import/bind probe implements `VkSwapchainKHR`.

The AHB probe was run in the side-by-side package `com.ddfilho2.mate9vulkan.surfaceprobe.scrollfix`; the original app and its private imported ICD were not removed.

Mesa log warnings remain: `MEM_EXEC_INIT failed (err=25)` uses the driver's SAME_VA fallback; PanVK says it is not well-tested on v6; and no gralloc hardware module is detected. These have not prevented the observed compute/offscreen tests, but native gralloc/WSI remains an independent task.

## Gate 0 — Android identity and app-UID access

The APK records build/firmware, Android API, ABI, kernel release, CPU, memory summary, EGL/GLES baseline and system graphics library paths.

It attempts O_RDONLY and O_RDWR open/close of /dev/mali0 as its own UID.

**Pass criteria:** Mate 9 MHA-AL00 / arm64 / Android API 28 is confirmed from runtime data and the APK UID can open the Kbase node. The factory graphics renderer is only a baseline.

## Gate 1 — Kbase UAPI and exact GPU identity

The native probe opens a fresh /dev/mali0 descriptor as the APK UID, negotiates the JM UAPI by requesting userspace version 0.0 (the kernel returns the version it implements), sends the documented context-flags handshake, asks GET_GPUPROPS for the serialized blob length with size=0, then allocates and reads the property blob. It records raw product ID, version status, major/minor GPU revision and the negotiated UAPI. The query path does not submit GPU jobs.

**Pass criteria:** the JM handshake and GPU-properties query both succeed, the property blob is structurally valid and identifying properties are present. Use the returned values to build the exact profile key. A shell-UID result is not a substitute.

If the JM handshake fails, do not try arbitrary ioctl numbers or CSF fallback on this expected G71 device. Preserve errno and investigate the exact vendor kernel/API. Do not chmod the node or weaken SELinux.

## Gate 2 — Import and load the candidate PanVK ICD

Import a pinned ARM64 Android/Bionic libvulkan_panfrost.so or a release ZIP containing it. The APK verifies ELF64/AArch64, file size and SHA-256 and stores it in private app storage. It then uses dlopen and the ICD entrypoints in the APK process, without changing Android's system loader or Vulkan HAL.

**Pass criteria:** the library loads, exports the ICD functions, creates an instance, enumerates the physical GPU and reports the expected G71 identity. Native dependencies and Android API 28 compatibility must be checked separately.

## Gate 3 — Vulkan compute and memory test

The built-in deterministic compute test creates a Vulkan device and compute queue, allocates/maps a host-visible storage buffer, builds a SPIR-V compute pipeline and dispatches a 1x1x1 workgroup 300 times, resetting and waiting on a fence for each submission. It waits for fences and reads the buffer back.

**Pass criteria:** all 300 submissions and fence waits succeed and the returned value is exactly 0x12345678. A Vulkan version string is not a pass.

## Gate 4 — Offscreen graphics pixel test

The built-in graphics test creates a 32x32 RGBA8 image, render pass, framebuffer and vertex/fragment pipeline. It draws a green triangle 100 times using sequential submissions of the completed command buffer, copies the final image to host-visible memory and checks a center pixel and a background pixel against known expected colors.

**Pass criteria:** center and outside pixels match within the defined tolerance. This confirms graphics pipeline execution without a window, game or emulator.

## Gate 5A — Android Surface presentation bridge (diagnostic only)

The APK includes an app-owned Android SurfaceView. It runs the PanVK offscreen render test, reads back the GPU-produced RGBA image, scales/copies those pixels into an ANativeWindow buffer with ANativeWindow_lock, and posts the buffer with ANativeWindow_unlockAndPost.

**Pass criteria:** the Surface belongs to the APK process, its dimensions/format are validated, and 300 lock/copy/post cycles complete without an error. The report must label this as CPU-copy presentation. This gate proves that a real PanVK image can be made visible through the app's Android BufferQueue, but it does not prove Vulkan WSI, VK_KHR_android_surface, VK_KHR_swapchain, or GPU-native swapchain-buffer import.

## Latest device retest — 2026-12-29 20:05 (-03:00)

Corrected Surface Probe build (package `com.ddfilho2.mate9vulkan.surfaceprobe`, app UID 10206) completed one further presentation run:

- Kbase and PanVK identity remained unchanged: Mali-G71 / PanVK-G71 MC8, JM UAPI 11.10, same imported ICD SHA-256.
- Compute: 300/300 submissions and exact readback `0x12345678`.
- Offscreen graphics: 100/100 draws and exact center/background pixel checks.
- Surface geometry was not renegotiated because the window already reported RGBA8888.
- Progress checkpoints 30 through 300 all completed; final result **300/300**, 7.380 s total / 24.601 ms per posted buffer.
- Java reported the Surface remained valid after native execution and remained 996x444.
- The consolidated report contains three distinct post-fix presentation invocations: 300/300 each, with wall times 7.380 s, 7.941 s and 7.492 s (900/900 buffers total).
- The Surface lifecycle records show destruction/recreation between invocations; each run used a valid 996x444 RGBA8888 Surface, and Java confirmed validity after native completion.
- **Gate 5A: PASS for repeated CPU-copy presentation and Surface recreation.** This does not pass the real WSI/swapchain gate.

## Android API 28 WSI feasibility findings

The current app-owned ICD path deliberately calls the PanVK ICD directly via `dlopen`, bypassing Android's platform Vulkan loader. Android's standard `VK_KHR_surface`, `VK_KHR_android_surface` and `VK_KHR_swapchain` objects are normally provided by platform `libvulkan.so`; the platform then communicates with the driver through Android native-buffer support. See the [AOSP Vulkan implementation contract](https://source.android.com/docs/core/graphics/implement-vulkan).

Therefore, the present direct-ICD build cannot get a working Android VkSurfaceKHR/swapchain merely by using the Java SurfaceView or by advertising another extension. We need a deliberate driver-side Android WSI implementation, or a different loader integration.

Source/build review of the currently validated ICD revision:

- Source commit: `JimVulkan/mali-panvk@f43437501d8cd8c0733327adaf87d818d86ce64b`.
- The driver source has Android AHardwareBuffer / native-buffer import helpers in `panvk_android.c`, but its `panvk_instance.h` WSI platform macro does not include `VK_USE_PLATFORM_ANDROID_KHR`, and `panvk_wsi.c` has no Android Surface interface.
- The current API 28 packaging script builds with `GRALLOC=0`. It also turns `libhardware` and `libsync` fallbacks into static stubs returning `ENOSYS`. This was intentional for the already-proven offscreen path; it is not an acceptable final configuration for Android AHB/Gralloc WSI.
- The candidate Android WSI work in [zenithblue-oss/panvk-kbase-android](https://github.com/zenithblue-oss/panvk-kbase-android) has a dedicated Android Surface interface and AHB-backed swapchain patch series. Its `wsi/016` patch is documented as tested on a Mali-G615 / CSF 1.21, not on this Mate 9 / Mali-G71 / JM 11.10. It must not be imported as a proven fix.
- That codebase also documents a driver-owned-AHB linear-layout probe for app processes whose linker namespace cannot load the vendor mapper. This may be relevant to Android 9 but has not been tested on this Huawei firmware.

### Gate 5B — app-owned Android Vulkan WSI experiment

### Gate 5B-1 — AHardwareBuffer allocation and Vulkan import probe

The experimental APK now has a separate `Testar AHardwareBuffer + importação PanVK` action. It does not replace the known-good Surface CPU-copy test.

Probe sequence:
- Load the pinned PanVK ICD in the APK process and create a Vulkan 1.1 device with `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_EXT_queue_family_foreign` enabled.
- Allocate a 64x64 RGBA8 Android `AHardwareBuffer` with GPU color-output, GPU sampled-image and CPU read/write usage.
- Verify the returned Android descriptor and a CPU write/readback pattern; `AHardwareBuffer_unlock(..., NULL)` forces completion before the next CPU lock.
- Call `vkGetAndroidHardwareBufferPropertiesANDROID`, create an external-memory RGBA8 `VkImage`, import the same AHB through a dedicated allocation, and bind the memory.
- Record all failing Vulkan/Android results and the Mesa log tail; release Vulkan and AHB objects on every path.

**Pass criteria:** Android allocation and CPU readback pass; PanVK reports nonzero allocation size and memory type bits; external VkImage creation, AHB memory import, and bind all pass. This is still not Android Surface WSI and does not submit a graphics command to the imported image.

### Gate 5B-2 — GPU write into imported AHardwareBuffer

Before implementing WSI, prove that the GPU and CPU observe the same contents of the imported AHB.

Required sequence:
- Chain `VkAndroidHardwareBufferFormatPropertiesANDROID` into `vkGetAndroidHardwareBufferPropertiesANDROID`; record the Vulkan format, externalFormat and formatFeatures. Check the image format/usage combination rather than assuming it from the Android numeric format alone.
- Allocate a fresh AHB with GPU color-output and CPU read usage, create a matching external `VkImage`, import it with a dedicated allocation, and bind it.
- Record the memory requirement result, AHB allocationSize, memoryTypeBits and selected intersection. Continue to use the AHB-reported allocationSize for import allocation.
- Acquire ownership from `VK_QUEUE_FAMILY_FOREIGN_EXT` to the PanVK graphics queue, execute a deterministic GPU clear/render into the imported image, then release ownership back to FOREIGN.
- Wait for GPU completion before CPU-locking the AHB. Read back selected pixels and compare exact/toleranced RGBA values; unlock cleanly.
- Run several repetitions and capture any device-lost, queue, fence, format, layout, or CPU-lock errors.

**Pass criteria:** the known GPU-written pattern is visible through AHardwareBuffer CPU readback in repeated runs, with explicit ownership transfer and synchronization. A successful bind alone is not sufficient. This gate still does not prove presentation to an Android Surface or a Vulkan swapchain.


**Device status — PASS (2026-12-29 21:57, -03:00):** the Mate 9 app UID 10208 completed the allocation, CPU read/write, PanVK properties query, external VkImage creation, dedicated AHB import, and image-memory bind. The consolidated report contains two successful AHB probe sections. A caveat remains: Mesa's ARM gralloc fallback did not recognize the Huawei native-handle layout and assumed linear. The next gate must prove actual GPU access by writing a known pattern into the imported image and checking CPU readback. No rendering command was submitted to the imported image in this gate.


Do not merge WSI code into the known-good offscreen branch until it is independently built and tested. Make a separate experimental branch and keep the validated ICD artifact pinned.

Required sub-gates:

1. Build-time audit: enable Android platform headers/entrypoints and AHB support while keeping API 28 ABI compatibility; no private `libhardware.so` / `libsync.so` unresolved runtime dependencies.
2. Loader/API audit: direct ICD must explicitly expose the Android surface creation function and the required instance/device WSI functions. Test function lookup before trying swapchain creation.
3. AHB/gralloc proof: allocate a driver-owned RGBA AHB with GPU render + CPU read usage; obtain/import its dma-buf and prove a known linear layout. Do not guess offsets, stride or modifiers. Reject allocation/layouts that cannot be verified.
4. First present: create one swapchain image, render a test triangle into the AHB, synchronize GPU completion, copy/present to the Android Surface, and verify the visible/readback pixels.
5. Lifecycle: run 300 acquire/render/present cycles, a second run without destroying the Surface, then resize/recreate and clean up. Treat native fence and queue ordering explicitly for the older JM UAPI.
6. Only after the above passes, benchmark frame pacing and decide whether a CPU-copy present path is useful enough for games. This WSI approach may use a CPU copy even though the scene itself is GPU-rendered; it is not zero-copy scanout.

Device-specific risk: the actual board reports `ro.hardware=hi3660`, not a `kirin*` string. Do not assume existing Kirin-specific gralloc usage heuristics will select the right layout for this phone. Measure and validate on-device.
## Consolidated diagnostic battery — source/build validation pending, device validation pending

The "BATERIA COMPLETA: Kbase + PanVK + AHB (3 ciclos)" action now runs the non-Surface gates in one sequential pass and writes one TXT report. A failure in one AHB cycle does not suppress the later AHB cycles or the unrelated compute/offscreen gates.

Sequence:
1. Record Android identity and app UID; open Kbase read/write and query JM UAPI / GET_GPUPROPS.
2. Run the existing PanVK initialization cycle: 300 compute submissions/fences and 100 offscreen draws with exact readbacks.
3. Recreate the instance/device and repeat the compute/offscreen cycle (600 dispatches and 200 draws across both successful cycles).
4. Run three independent AHB allocation/import/image-bind/GPU-access cycles. Each cycle queries `VkAndroidHardwareBufferFormatPropertiesANDROID`, the correct RGBA8 optimal format features via `vkGetPhysicalDeviceFormatProperties2`, and importability/compatibility via `vkGetPhysicalDeviceImageFormatProperties2` with `VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID`.
5. In each AHB cycle, perform five GPU color clears (green/red/blue/white/black), explicitly transfer image ownership from `VK_QUEUE_FAMILY_FOREIGN_EXT` to the PanVK graphics queue and back, wait for a fence, and verify five CPU-readback sample pixels after each clear. This yields 25 sample-pixel comparisons per AHB cycle, 75 across three cycles if all pass.
6. Record process PSS/native-heap deltas and a per-cycle AHB summary. Continue later AHB cycles after a previous AHB cycle fails so recovery/repeatability is visible.

The Surface CPU-copy test remains a separate button for now. It has an intermittent BufferQueue teardown / `EINVAL` problem and must not terminate or contaminate the deterministic compute/AHB suite. A lifecycle-safe cancel/join fix and repeat-present matrix will be a separate stage before adding it to the automatic suite. The suite does not claim a Vulkan swapchain.

**Current status:** consolidated battery source/build commit `7ea3e20c5dda058a790905018fdbe9f3abf5cbb1`; GitHub Actions APK build **PASS** (run 177, job completed successfully). APK SHA-256: `d65290cff2cd1e57142057ae6480222f95f58a3e175b4ed75f672e7cedb7f5b9`. Package ID: `com.ddfilho2.mate9vulkan.surfaceprobe.fullsuite`; app label: `Mate 9 Vulkan - Bateria completa`. Native library is ELF64/AArch64 for Android API 28 (NDK r29); JNI exports Kbase, AHB and PanVK self-test entrypoints. **Mate 9 execution of the new GPU-write/readback suite — FAIL (2026-12-29 22:24, app UID 10209):** all three AHB allocation/import/bind cycles passed, but the first GPU clear was cancelled and the CPU readback retained the initial CPU-written pixel in all three cycles. See the latest device retest section above. Gate 5B-2 remains blocked pending the control/trace/gralloc diagnosis.

## Gate 5 — Native Android Vulkan WSI / swapchain

Android's platform Vulkan loader owns VK_KHR_surface, VK_KHR_android_surface and VK_KHR_swapchain, and discovers the system ICD through the Vulkan HAL. An ordinary APK cannot replace that HAL discovery. Our existing direct dlopen path intentionally bypasses the platform loader, so it cannot inherit the platform's Android Surface/Swapchain wrappers.

The driver-side Android native-buffer support and gralloc metadata backend must be validated separately. A future app-private WSI implementation would need to bridge ANativeWindow buffer dequeue/queue, gralloc layout/usage, PanVK's VK_ANDROID_native_buffer operations, and acquire/release synchronization. Do not advertise the CPU-copy bridge as a Vulkan swapchain.

**Pass criteria:** a real VkSurfaceKHR and VkSwapchainKHR path is used, at least 300 images are acquired, rendered and presented, resize/recreate works, and synchronization/cleanup complete without device loss or stuck fences. If the app-private driver path cannot safely implement this without the system HAL, record the limitation rather than modifying the system Vulkan HAL or requiring root.

## Gate 7 — Stability and performance

Run 300 compute dispatches and 100 offscreen draws per cycle, then recreate the Vulkan instance/device and repeat the full test. Record process PSS/native-heap deltas and CPU+GPU wall timings. Record thermal/frequency information when available. Long thermal soak tests remain opt-in.

**Pass criteria:** no hang, GPU reset or app crash across both complete initialization/cleanup cycles; memory deltas are recorded for trend analysis and do not use a single-sample pass threshold.

## Gate 8 — Game runtime integration

Only after compute, offscreen graphics, real Android Vulkan WSI/swapchain presentation and stability pass:
- integrate PanVK into an isolated runtime;
- test DXVK/D3D9 then D3D10/11;
- investigate Wine/FEX compatibility separately;
- choose lightweight games only as supplemental compatibility tests.

Games and emulators are not acceptance tests for the driver. D3D12 is not an initial target.

## Build/release discipline

Every artifact must have:
- exact source revision and dirty-state record;
- Mesa revision / patch-set hash where applicable;
- NDK version, Android API target, compiler and build flags;
- output SHA-256 and ELF validation;
- device test matrix with PASS/FAIL/BLOCKED/SKIP/PENDING and raw TXT logs.

Never use "works" to describe an untested target. Use "builds", "loads", "enumerates", "computes", "renders offscreen", "presents" or "runs a game" according to the gate actually passed.
