#!/usr/bin/env bash
set -euo pipefail

PANVK_DIR="${1:-}"
NDK="${2:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
OUT_DIR="${3:-${GITHUB_WORKSPACE:-$PWD}/out/panvk-api28}"
EXPECTED_COMMIT="${PANVK_EXPECTED_COMMIT:-f43437501d8cd8c0733327adaf87d818d86ce64b}"

die() {
    echo "ERROR: $*" >&2
    exit 1
}

[[ -n "$PANVK_DIR" && -d "$PANVK_DIR/.git" ]] || die "PANVK_DIR must point to a checked-out PanVK Git repository."
[[ -n "$NDK" && -d "$NDK" ]] || die "Pass the Android NDK path as argument 2 or set ANDROID_NDK_HOME."

ACTUAL_COMMIT="$(git -C "$PANVK_DIR" rev-parse HEAD)"
[[ "$ACTUAL_COMMIT" == "$EXPECTED_COMMIT" ]] || die "Unexpected PanVK source commit: $ACTUAL_COMMIT (expected $EXPECTED_COMMIT)."

BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[[ -x "$BIN/aarch64-linux-android28-clang" ]] || die "NDK does not provide the API 28 ARM64 compiler."
[[ -x "$BIN/llvm-strip" && -x "$BIN/llvm-readelf" && -x "$BIN/llvm-nm" ]] || die "NDK LLVM tools are incomplete."

mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

cd "$PANVK_DIR"

# Upstream currently builds its Android package for API 31. For this bring-up
# we make the target explicit and lower the compile/platform metadata to API 28.
# This is an experimental compatibility build; device runtime validation is still required.
sed -i 's/aarch64-linux-android31/aarch64-linux-android28/g' build.sh
sed -i 's/platform-sdk-version=31/platform-sdk-version=28/g' build.sh
sed -i "s/'minApi': 31/'minApi': 28/" android/package.py

grep -q 'aarch64-linux-android28-clang' build.sh || die "API 28 compiler substitution did not apply."
grep -q 'platform-sdk-version=28' build.sh || die "API 28 Meson platform substitution did not apply."
grep -q "'minApi': 28" android/package.py || die "API 28 package metadata substitution did not apply."

# API 28 app-process bring-up: Mesa's android-stub target normally emits private
# libhardware.so/libsync.so DT_NEEDED entries. These are not public NDK libraries
# and cannot be loaded from an ordinary Android app namespace. Fold only those two
# fallback functions into the ICD; they return ENOSYS so WSI/sync-fence paths fail
# explicitly instead of pretending to work. Offscreen Vulkan does not use them.
python3 - "$PANVK_DIR/src/android_stub/meson.build" \
          "$PANVK_DIR/src/android_stub/hardware_stub.cpp" \
          "$PANVK_DIR/src/android_stub/sync_stub.cpp" <<'PY'
import pathlib
import sys

meson_path, hardware_path, sync_path = map(pathlib.Path, sys.argv[1:])
meson = meson_path.read_text(encoding="utf-8")
old = """  foreach lib : lib_names
    stub_libs += shared_library(
      lib,
      files(lib + '_stub.cpp'),
      include_directories : inc_include,
      install : false,
    )
  endforeach
"""
new = """  foreach lib : lib_names
    if lib == 'hardware' or lib == 'sync'
      stub_libs += static_library(
        lib,
        files(lib + '_stub.cpp'),
        include_directories : inc_include,
        install : false,
      )
    else
      stub_libs += shared_library(
        lib,
        files(lib + '_stub.cpp'),
        include_directories : inc_include,
        install : false,
      )
    endif
  endforeach
"""
if old not in meson:
    raise SystemExit("Could not find expected android_stub Meson loop; refusing an ambiguous patch.")
meson_path.write_text(meson.replace(old, new, 1), encoding="utf-8")

hardware = """#include <hardware/hardware.h>
#include <errno.h>

extern "C" {

int hw_get_module(const char *id, const struct hw_module_t **module)
{
   (void)id;
   if (module)
      *module = nullptr;
   errno = ENOSYS;
   return -ENOSYS;
}

}
"""
hardware_path.write_text(hardware, encoding="utf-8")

sync = """#include <sync/sync.h>
#include <errno.h>

extern "C" {

int sync_wait(int fd, int timeout)
{
   (void)fd;
   (void)timeout;
   errno = ENOSYS;
   return -1;
}

int sync_merge(const char *name, int fd, int fd2)
{
   (void)name;
   (void)fd;
   (void)fd2;
   errno = ENOSYS;
   return -1;
}

struct sync_file_info* sync_file_info(int32_t fd)
{
   (void)fd;
   errno = ENOSYS;
   return nullptr;
}

void sync_file_info_free(struct sync_file_info* info)
{
   (void)info;
}

}
"""
sync_path.write_text(sync, encoding="utf-8")
print("Patched android-stub: hardware/sync fallbacks are static and fail closed.")
PY

# The target reports Kbase JM UAPI 11.10. Its base_jd_atom_v2 predates the
# sequence-number atom (introduced in UAPI 11.22), so it can use the 48-byte
# v2 layout. Upstream only probed 64-byte and Huawei 72-byte layouts. Add a
# dependency-only 48-byte probe first; it does not dispatch a hardware job.
python3 - "$PANVK_DIR/src/panfrost/lib/kmod/kbase_kmod.c" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
source = path.read_text(encoding="utf-8")

old_enum = """enum kbase_atom_layout {
   KBASE_ATOM_SEQ_NR_FIRST = 0,
   KBASE_ATOM_V2_FRAME_NR,
   KBASE_ATOM_SEQ_NR_72,
};
#define KBASE_ATOM_STRIDE     64
#define KBASE_ATOM_STRIDE_MAX 72

static unsigned
kbase_atom_stride(enum kbase_atom_layout layout)
{
   return layout == KBASE_ATOM_SEQ_NR_72 ? 72 : KBASE_ATOM_STRIDE;
}
"""
new_enum = """enum kbase_atom_layout {
   KBASE_ATOM_V2_LEGACY_48 = 0,
   KBASE_ATOM_SEQ_NR_FIRST,
   KBASE_ATOM_V2_FRAME_NR,
   KBASE_ATOM_SEQ_NR_72,
};
#define KBASE_ATOM_STRIDE     64
#define KBASE_ATOM_STRIDE_MAX 72

static unsigned
kbase_atom_stride(enum kbase_atom_layout layout)
{
   if (layout == KBASE_ATOM_V2_LEGACY_48)
      return 48;
   return layout == KBASE_ATOM_SEQ_NR_72 ? 72 : KBASE_ATOM_STRIDE;
}
"""
if old_enum not in source:
    raise SystemExit("Could not locate expected kbase_atom_layout enum; refusing to patch.")

source = source.replace(old_enum, new_enum, 1)

old_pack = """      /* seq_nr stays 0: the kernel only uses it for its own tracing. */
      uint8_t *dst = out + (size_t)i * stride;
      memcpy(layout == KBASE_ATOM_V2_FRAME_NR ? dst : dst + 8, &in[i], sizeof(in[i]));
"""
new_pack = """      /* The legacy 48-byte v2 and the 64-byte frame_nr layout have no seq_nr prefix. */
      uint8_t *dst = out + (size_t)i * stride;
      const bool has_seq_nr = layout == KBASE_ATOM_SEQ_NR_FIRST ||
                              layout == KBASE_ATOM_SEQ_NR_72;
      memcpy(has_seq_nr ? dst + 8 : dst, &in[i], sizeof(in[i]));
"""
if old_pack not in source:
    raise SystemExit("Could not locate expected kbase_pack_atoms body; refusing to patch.")
source = source.replace(old_pack, new_pack, 1)

start_marker = "static enum kbase_atom_layout\nkbase_probe_atom_layout(int fd)\n{"
end_marker = "\nstatic int\nkbase_probe_atom_layout_fd"
start = source.find(start_marker)
end = source.find(end_marker, start + len(start_marker))
if start < 0 or end < 0:
    raise SystemExit("Could not locate complete kbase atom-layout probe; refusing to patch.")

new_probe = r"""static bool
kbase_probe_try_layout(int fd, enum kbase_atom_layout layout, bool seq_prefix,
                       bool detect_v2_shift, uint64_t tag,
                       enum kbase_atom_layout *detected)
{
   struct kbase_jd_atom a = {
      .udata = {tag, 0},
      .atom_number = 1,
      /* core_req 0: BASE_JD_REQ_DEP, an atom that only orders others. */
   };
   uint8_t packed[KBASE_ATOM_STRIDE_MAX] = {0};
   kbase_pack_atoms(layout, &a, 1, packed);
   struct kbase_ioctl_job_submit req = {
      .addr = (uintptr_t)packed,
      .nr_atoms = 1,
      .stride = kbase_atom_stride(layout),
   };

   if (pan_kmod_ioctl(fd, KBASE_IOCTL_JOB_SUBMIT, &req)) {
      mesa_logi("kbase: atom layout probe %u-byte ioctl rejected (err=%d)",
                req.stride, errno);
      return false;
   }

   for (unsigned tries = 0; tries < 20; tries++) {
      struct pollfd pfd = {.fd = fd, .events = POLLIN};
      const int ready = poll(&pfd, 1, 50);
      if (ready < 0 && (errno == EINTR || errno == EAGAIN))
         continue;
      if (ready <= 0)
         continue;

      struct kbase_jd_event ev[4];
      const ssize_t n = read(fd, ev, sizeof(ev));
      if (n < 0 && (errno == EINTR || errno == EAGAIN))
         continue;
      if (n <= 0 || n % (ssize_t)sizeof(ev[0])) {
         mesa_logw("kbase: atom-layout probe read returned %zd bytes", n);
         continue;
      }

      for (ssize_t i = 0; i < n / (ssize_t)sizeof(ev[0]); i++) {
         if (ev[i].udata[0] == tag) {
            *detected = layout;
            mesa_logi("kbase: selected atom layout %u-byte %s (event=%u)",
                      req.stride, seq_prefix ? "seq_nr-first" : "legacy-v2",
                      ev[i].event_code);
            return true;
         }
         if (detect_v2_shift && ev[i].udata[1] == tag) {
            *detected = KBASE_ATOM_V2_FRAME_NR;
            mesa_logi("kbase: selected atom layout 64-byte v2-frame_nr (event=%u)",
                      ev[i].event_code);
            return true;
         }
      }
   }

   mesa_logw("kbase: %u-byte atom layout probe was accepted but no matching event arrived",
             req.stride);
   return false;
}

/* Probe dependency-only atoms, which do not start a hardware job. UAPI 11.10
 * predates the v3 sequence-number atom (added in 11.22), so test its 48-byte
 * base_jd_atom_v2 first. Newer 64/72-byte variants remain supported. */
static enum kbase_atom_layout
kbase_probe_atom_layout(int fd)
{
   enum kbase_atom_layout detected = KBASE_ATOM_V2_LEGACY_48;

   if (kbase_probe_try_layout(fd, KBASE_ATOM_V2_LEGACY_48, false, false,
                              KBASE_ATOM_PROBE_TAG + 1, &detected))
      return detected;

   if (kbase_probe_try_layout(fd, KBASE_ATOM_SEQ_NR_FIRST, true, true,
                              KBASE_ATOM_PROBE_TAG + 2, &detected))
      return detected;

   if (kbase_probe_try_layout(fd, KBASE_ATOM_SEQ_NR_72, true, false,
                              KBASE_ATOM_PROBE_TAG + 3, &detected))
      return detected;

   mesa_logw("kbase: no atom layout probe completed; falling back to legacy 48-byte v2 for "
             "older JM UAPI compatibility");
   return KBASE_ATOM_V2_LEGACY_48;
}
"""
source = source[:start] + new_probe + source[end:]
path.write_text(source, encoding="utf-8")
print("Patched Kbase JM atom probe: 48-byte legacy v2 is tested before 64/72-byte layouts.")
PY

# On older Kbase, MEM_EXEC_INIT may be unsupported. MEM_ALLOC can then return
# a SAME_VA cookie for a GPU_EX request; map that cookie and use its mmap VA.
python3 - "$PANVK_DIR/src/panfrost/lib/kmod/kbase_kmod.c" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
source = path.read_text(encoding="utf-8")
old = """   bo->exec = exec;
   bo->anchor = NULL;

   if (exec) {"""
new = """   bo->anchor = NULL;
   bo->exec = exec && !(req.out.flags & BASE_MEM_SAME_VA);

   if (bo->exec) {"""
if source.count(old) != 1:
    raise SystemExit("Could not locate the unique executable BO allocation branch.")
source = source.replace(old, new, 1)

old = """   } else {
      /* req.out.gpu_va is a cookie. Spend it on the anchor, and the address that comes back is"""
new = """   } else {
      if (exec && !bo->exec)
         mesa_logi("kbase: executable BO uses SAME_VA fallback; mapping allocation cookie");
      /* req.out.gpu_va is a cookie. Spend it on the anchor, and the address that comes back is"""
if source.count(old) != 1:
    raise SystemExit("Could not locate the unique SAME_VA anchor branch.")
source = source.replace(old, new, 1)
path.write_text(source, encoding="utf-8")
print("Patched Kbase executable BO handling: SAME_VA cookies are mapped and released by munmap.")
PY

# R17: log the 4-GiB region used by each GPU-executable BO allocation.
# Observational only: no address relocation and no override of the kernel's SAME_VA response.
python3 - "$PANVK_DIR/src/panfrost/lib/kmod/kbase_kmod.c" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
source = path.read_text(encoding="utf-8")
allocation_marker = "bo->exec = exec && !(req.out.flags & BASE_MEM_SAME_VA);"
if source.count(allocation_marker) != 1:
    raise SystemExit("Could not locate unique R17 Kbase executable-allocation branch.")
branch = source.index(allocation_marker)
call = source.find("pan_kmod_bo_init(&bo->base", branch)
if call < 0:
    raise SystemExit("Could not locate pan_kmod_bo_init after the R17 executable-allocation branch.")
line_start = source.rfind("\n", 0, call) + 1
indent = source[line_start:call]
diagnostic = (
    indent + "if (exec) {\n"
    + indent + "   mesa_logi(\"kbase: Mate9 EXEC_VA path=%s gpu_va=0x%\" PRIx64\n"
    + indent + "             \" size=%\" PRIu64 \" region4g=0x%\" PRIx64,\n"
    + indent + "             bo->exec ? \"EXEC_ZONE\" : \"SAME_VA\",\n"
    + indent + "             bo->gpu_va, pages * 4096, bo->gpu_va >> 32);\n"
    + indent + "}\n"
)
source = source[:line_start] + diagnostic + source[line_start:]
path.write_text(source, encoding="utf-8")
print("Added R17 executable-VA region diagnostics.")
PY

# Mate 9 / Kbase UAPI 11.10: diagnose and temporarily force an external DMA-BUF
# mapping only when MEM_QUERY says the imported region has zero committed pages.
# The query uses the mmap return value (the SAME_VA GPU address), never the cookie.
python3 - "$PANVK_DIR/src/panfrost/lib/kmod/kbase_kmod.c" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
source = path.read_text(encoding="utf-8")

anchor = "#define KBASE_IOCTL_MEM_FREE      _IOW(KBASE_IOCTL_TYPE, 7, struct kbase_ioctl_mem_free)"
insert = """#define KBASE_IOCTL_MEM_FREE      _IOW(KBASE_IOCTL_TYPE, 7, struct kbase_ioctl_mem_free)

union kbase_ioctl_mem_query {
   struct {
      uint64_t gpu_addr;
      uint64_t query;
   } in;
   struct {
      uint64_t value;
   } out;
};
#define KBASE_IOCTL_MEM_QUERY _IOWR(KBASE_IOCTL_TYPE, 6, union kbase_ioctl_mem_query)
#define KBASE_MEM_QUERY_COMMIT_SIZE 1ull

struct kbase_ioctl_sticky_resource {
   uint64_t count;
   uint64_t address;
};
#define KBASE_IOCTL_STICKY_RESOURCE_MAP _IOW(KBASE_IOCTL_TYPE, 29, struct kbase_ioctl_sticky_resource)
#define KBASE_IOCTL_STICKY_RESOURCE_UNMAP _IOW(KBASE_IOCTL_TYPE, 30, struct kbase_ioctl_sticky_resource)"""
if source.count(anchor) != 1:
    raise SystemExit("Could not locate KBASE_IOCTL_MEM_FREE definition.")
source = source.replace(anchor, insert, 1)

old_bo = """   bool placeable;
   int dmabuf_fd;
};"""
new_bo = """   bool placeable;
   bool sticky_mapped;
   int dmabuf_fd;
};"""
if source.count(old_bo) != 1:
    raise SystemExit("Could not locate kbase_kmod_bo fields.")
source = source.replace(old_bo, new_bo, 1)

old_decl = """static void *kbase_import_dmabuf(struct pan_kmod_dev *dev, int fd, uint64_t size, bool own,
                                 uint64_t *pages);"""
new_decl = """static void *kbase_import_dmabuf(struct pan_kmod_dev *dev, int fd, uint64_t size, bool own,
                                 uint64_t *pages, bool *sticky_mapped);"""
if source.count(old_decl) != 1:
    raise SystemExit("Could not locate kbase_import_dmabuf forward declaration.")
source = source.replace(old_decl, new_decl, 1)

old_alloc = """      const int fd = kbase_dmabuf_alloc(pages * 4096);
      uint64_t imported_pages = 0;
      void *anchor =
         fd >= 0 ? kbase_import_dmabuf(dev, fd, pages * 4096, true, &imported_pages) : NULL;
      if (anchor) {
         bo->exec = false;
         bo->anchor = anchor;
         bo->gpu_va = (uint64_t)(uintptr_t)anchor;
         bo->placeable = true;
         bo->dmabuf_fd = fd;"""
new_alloc = """      const int fd = kbase_dmabuf_alloc(pages * 4096);
      uint64_t imported_pages = 0;
      bool sticky_mapped = false;
      void *anchor = fd >= 0 ? kbase_import_dmabuf(dev, fd, pages * 4096, true,
                                                    &imported_pages, &sticky_mapped) : NULL;
      if (anchor) {
         bo->exec = false;
         bo->anchor = anchor;
         bo->gpu_va = (uint64_t)(uintptr_t)anchor;
         bo->placeable = true;
         bo->sticky_mapped = sticky_mapped;
         bo->dmabuf_fd = fd;"""
if source.count(old_alloc) != 1:
    raise SystemExit("Could not locate placeable BO import call.")
source = source.replace(old_alloc, new_alloc, 1)

old_free = """static void
kbase_kmod_bo_free(struct pan_kmod_bo *bo)
{
   struct kbase_kmod_bo *kbase_bo = container_of(bo, struct kbase_kmod_bo, base);

   if (kbase_bo->exec) {"""
new_free = """static void
kbase_kmod_bo_free(struct pan_kmod_bo *bo)
{
   struct kbase_kmod_bo *kbase_bo = container_of(bo, struct kbase_kmod_bo, base);

   /* STICKY_RESOURCE_MAP holds the imported region mapped until this explicit
    * unmap. Do it before dropping the SAME_VA anchor, which is the allocation's
    * lifetime boundary on this Kbase backend. */
   if (kbase_bo->sticky_mapped) {
      uint64_t address = kbase_bo->gpu_va;
      struct kbase_ioctl_sticky_resource req = {
         .count = 1,
         .address = (uint64_t)(uintptr_t)&address,
      };
      if (pan_kmod_ioctl(bo->dev->fd, KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &req)) {
         const int err = errno;
         mesa_loge("kbase: STICKY_RESOURCE_UNMAP gpu_va=0x%" PRIx64
                   " failed (err=%d)", address, err);
      } else {
         mesa_logi("kbase: STICKY_RESOURCE_UNMAP gpu_va=0x%" PRIx64 " PASS", address);
      }
      kbase_bo->sticky_mapped = false;
   }

   if (kbase_bo->exec) {"""
if source.count(old_free) != 1:
    raise SystemExit("Could not locate kbase_kmod_bo_free.")
source = source.replace(old_free, new_free, 1)

old_sig = """static void *
kbase_import_dmabuf(struct pan_kmod_dev *dev, int fd, uint64_t size, bool own,
                    uint64_t *pages_out)"""
new_sig = """static void *
kbase_import_dmabuf(struct pan_kmod_dev *dev, int fd, uint64_t size, bool own,
                    uint64_t *pages_out, bool *sticky_mapped_out)"""
if source.count(old_sig) != 1:
    raise SystemExit("Could not locate kbase_import_dmabuf definition.")
source = source.replace(old_sig, new_sig, 1)

old_tail = """   *pages_out = pages;
   mesa_logi("kbase: R3 dma-buf import mapped fd=%d anchor=%p gpu_va=0x%" PRIx64
             " pages=%" PRIu64 " mapped_bytes=%" PRIu64 " requested_bytes=%" PRIu64,
             fd, anchor, (uint64_t)(uintptr_t)anchor, pages, pages * 4096, size);
   return anchor;
}"""
new_tail = """   bool sticky_mapped = false;

   {
      /* Query with the GPU VA returned by mmap, never the MEM_IMPORT cookie. */
      union kbase_ioctl_mem_query query = {
         .in = {
            .gpu_addr = (uint64_t)(uintptr_t)anchor,
            .query = KBASE_MEM_QUERY_COMMIT_SIZE,
         },
      };
      if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_QUERY, &query)) {
         const int err = errno;
         mesa_loge("kbase: DMA-BUF MEM_QUERY_COMMIT_SIZE own=%u gpu_va=0x%" PRIx64
                   " failed (err=%d); aborting import", own,
                   (uint64_t)(uintptr_t)anchor, err);
         munmap(anchor, pages * 4096);
         return NULL;
      }

      mesa_logi("kbase: DMA-BUF MEM_QUERY_COMMIT_SIZE after mmap own=%u gpu_va=0x%" PRIx64
                " committed_pages=%" PRIu64 " import_pages=%" PRIu64,
                own, (uint64_t)(uintptr_t)anchor, query.out.value, pages);

      if (query.out.value == 0) {
         uint64_t address = (uint64_t)(uintptr_t)anchor;
         struct kbase_ioctl_sticky_resource map = {
            .count = 1,
            .address = (uint64_t)(uintptr_t)&address,
         };
         if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_STICKY_RESOURCE_MAP, &map)) {
            const int err = errno;
            mesa_loge("kbase: STICKY_RESOURCE_MAP gpu_va=0x%" PRIx64
                      " failed (err=%d); aborting zero-page import", address, err);
            munmap(anchor, pages * 4096);
            return NULL;
         }

         sticky_mapped = true;
         mesa_logi("kbase: STICKY_RESOURCE_MAP gpu_va=0x%" PRIx64 " PASS", address);

         union kbase_ioctl_mem_query after = {
            .in = {
               .gpu_addr = address,
               .query = KBASE_MEM_QUERY_COMMIT_SIZE,
            },
         };
         if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_MEM_QUERY, &after) ||
             after.out.value == 0) {
            const int err = errno;
            mesa_loge("kbase: DMA-BUF sticky verification failed gpu_va=0x%" PRIx64
                      " committed_pages=%" PRIu64 " errno=%d; aborting import",
                      address, after.out.value, err);
            struct kbase_ioctl_sticky_resource unmap = {
               .count = 1,
               .address = (uint64_t)(uintptr_t)&address,
            };
            if (pan_kmod_ioctl(dev->fd, KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &unmap))
               mesa_loge("kbase: STICKY_RESOURCE_UNMAP after failed verification also failed (err=%d)",
                         errno);
            munmap(anchor, pages * 4096);
            return NULL;
         }
         mesa_logi("kbase: DMA-BUF sticky verification PASS gpu_va=0x%" PRIx64
                   " committed_pages=%" PRIu64 " import_pages=%" PRIu64,
                   address, after.out.value, pages);
      } else {
         mesa_logi("kbase: DMA-BUF already has committed pages; sticky map not required");
      }
   }

   if (sticky_mapped_out)
      *sticky_mapped_out = sticky_mapped;
   *pages_out = pages;
   mesa_logi("kbase: R16 dma-buf import mapped fd=%d anchor=%p gpu_va=0x%" PRIx64
             " pages=%" PRIu64 " mapped_bytes=%" PRIu64 " requested_bytes=%" PRIu64
             " sticky_mapped=%u",
             fd, anchor, (uint64_t)(uintptr_t)anchor, pages, pages * 4096, size,
             sticky_mapped);
   return anchor;
}"""
if source.count(old_tail) != 1:
    raise SystemExit("Could not locate kbase_import_dmabuf return block.")
source = source.replace(old_tail, new_tail, 1)

old_import_call = """   uint64_t pages = 0;
   void *anchor = kbase_import_dmabuf(dev, fd, size, false, &pages);
   if (!anchor) {"""
new_import_call = """   uint64_t pages = 0;
   bool sticky_mapped = false;
   void *anchor = kbase_import_dmabuf(dev, fd, size, false, &pages, &sticky_mapped);
   if (!anchor) {"""
if source.count(old_import_call) != 1:
    raise SystemExit("Could not locate external BO import call.")
source = source.replace(old_import_call, new_import_call, 1)

old_set = """   bo->exec = false;
   bo->anchor = anchor;
   bo->gpu_va = (uint64_t)(uintptr_t)anchor;
   pan_kmod_bo_init(&bo->base, dev, NULL, pages * 4096, PAN_KMOD_BO_FLAG_IMPORTED,"""
new_set = """   bo->exec = false;
   bo->anchor = anchor;
   bo->gpu_va = (uint64_t)(uintptr_t)anchor;
   bo->sticky_mapped = sticky_mapped;
   pan_kmod_bo_init(&bo->base, dev, NULL, pages * 4096, PAN_KMOD_BO_FLAG_IMPORTED,"""
if source.count(old_set) != 1:
    raise SystemExit("Could not locate imported BO initialization.")
source = source.replace(old_set, new_set, 1)

# Ensure ordinary MEM_ALLOC BOs start with no sticky-map lifetime attached.
old_init = """   struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(dev, sizeof(*bo));
   if (!bo)
      return NULL;

   const uint64_t pages = DIV_ROUND_UP(size, 4096);"""
new_init = """   struct kbase_kmod_bo *bo = pan_kmod_dev_alloc(dev, sizeof(*bo));
   if (!bo)
      return NULL;
   bo->sticky_mapped = false;

   const uint64_t pages = DIV_ROUND_UP(size, 4096);"""
if source.count(old_init) != 1:
    raise SystemExit("Could not locate kbase_kmod_bo_alloc initialization.")
source = source.replace(old_init, new_init, 1)

path.write_text(source, encoding="utf-8")
print("Patched Kbase imported DMA-BUFs: MEM_QUERY after mmap, conditional sticky map/re-query, and unmap before release.")
PY

# R6 follow-up: expose the actual allocator path before relying on own=true tests.
# This is diagnostic only: no heap IDs, flags, or allocation policies are changed.
python3 - "$PANVK_DIR/src/panfrost/lib/kmod/kbase_kmod.c" <<'PY'
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
source = path.read_text(encoding="utf-8")

state_anchor = """static struct {
   pthread_once_t once;
   enum kbase_dmabuf_source source;
   int fd;
   uint32_t ion_mask;
} kbase_dmabuf = {.once = PTHREAD_ONCE_INIT, .fd = -1};
"""
state_new = state_anchor + """
static const char *
kbase_dmabuf_source_name(enum kbase_dmabuf_source source)
{
   switch (source) {
   case KBASE_DMABUF_HEAP: return "dma_heap";
   case KBASE_DMABUF_ION: return "ion_query";
   case KBASE_DMABUF_ION_LEGACY: return "ion_legacy";
   default: return "none";
   }
}
"""
if source.count(state_anchor) != 1:
    raise SystemExit("Could not locate unique Kbase DMA-BUF allocator state.")
source = source.replace(state_anchor, state_new, 1)

old_try = """static bool
kbase_dmabuf_try(enum kbase_dmabuf_source source, int fd, uint32_t ion_mask)
{
   const int buf = kbase_dmabuf_alloc_from(source, fd, ion_mask, 4096);
   if (buf < 0)
      return false;
   close(buf);
   kbase_dmabuf.source = source;
   kbase_dmabuf.fd = fd;
   kbase_dmabuf.ion_mask = ion_mask;
   return true;
}
"""
new_try = """static bool
kbase_dmabuf_try(enum kbase_dmabuf_source source, int fd, uint32_t ion_mask)
{
   const int buf = kbase_dmabuf_alloc_from(source, fd, ion_mask, 4096);
   const int alloc_errno = buf < 0 ? errno : 0;
   mesa_logi("kbase: Mate9 allocator probe source=%s allocator_fd=%d ion_mask=0x%x "
             "probe_size=4096 result_fd=%d errno=%d",
             kbase_dmabuf_source_name(source), fd, ion_mask, buf, alloc_errno);
   if (buf < 0)
      return false;
   close(buf);
   kbase_dmabuf.source = source;
   kbase_dmabuf.fd = fd;
   kbase_dmabuf.ion_mask = ion_mask;
   mesa_logi("kbase: Mate9 allocator selected source=%s allocator_fd=%d ion_mask=0x%x",
             kbase_dmabuf_source_name(source), fd, ion_mask);
   return true;
}
"""
if source.count(old_try) != 1:
    raise SystemExit("Could not locate unique kbase_dmabuf_try.")
source = source.replace(old_try, new_try, 1)

init_start = source.find("static void" + chr(10) + "kbase_dmabuf_init(void)")
init_end = source.find(chr(10) + "static bool" + chr(10) + "kbase_dmabuf_available(void)", init_start)
if init_start < 0 or init_end < 0:
    raise SystemExit("Could not locate kbase_dmabuf_init function.")
init = source[init_start:init_end]

old = '   int fd = open("/dev/dma_heap/system-uncached", O_RDONLY | O_CLOEXEC);'
new = old + """
   mesa_logi("kbase: Mate9 allocator open /dev/dma_heap/system-uncached fd=%d errno=%d",
             fd, fd < 0 ? errno : 0);"""
if init.count(old) != 1: raise SystemExit("Missing uncached dma_heap open.")
init = init.replace(old, new, 1)

old = '   fd = open("/dev/ion", O_RDONLY | O_CLOEXEC);'
new = old + """
   mesa_logi("kbase: Mate9 allocator open /dev/ion fd=%d errno=%d",
             fd, fd < 0 ? errno : 0);"""
if init.count(old) != 1: raise SystemExit("Missing ION open.")
init = init.replace(old, new, 1)

old = """      if (!ioctl(fd, KBASE_ION_IOC_HEAP_QUERY, &q)) {
         for (unsigned i = 0; i < MIN2(q.cnt, ARRAY_SIZE(heaps)); i++) {
            if (heaps[i].type == KBASE_ION_HEAP_TYPE_SYSTEM && heaps[i].heap_id < 32 &&
"""
new = """      const int query_ret = ioctl(fd, KBASE_ION_IOC_HEAP_QUERY, &q);
      mesa_logi("kbase: Mate9 ION_HEAP_QUERY ret=%d errno=%d reported_count=%u buffer_capacity=%u",
                query_ret, query_ret ? errno : 0, q.cnt, (unsigned)ARRAY_SIZE(heaps));
      if (!query_ret) {
         for (unsigned i = 0; i < MIN2(q.cnt, ARRAY_SIZE(heaps)); i++) {
            mesa_logi("kbase: Mate9 ION heap[%u] name=%s type=%u heap_id=%u",
                      i, heaps[i].name, heaps[i].type, heaps[i].heap_id);
            if (heaps[i].type == KBASE_ION_HEAP_TYPE_SYSTEM && heaps[i].heap_id < 32 &&
"""
if init.count(old) != 1: raise SystemExit("Could not instrument ION_HEAP_QUERY loop.")
init = init.replace(old, new, 1)

old = '   fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);'
new = old + """
   mesa_logi("kbase: Mate9 allocator open /dev/dma_heap/system fd=%d errno=%d",
             fd, fd < 0 ? errno : 0);"""
if init.count(old) != 1: raise SystemExit("Missing cached dma_heap open.")
init = init.replace(old, new, 1)

ending = """      close(fd);
   }
}"""
if init.count(ending) != 1:
    raise SystemExit("Could not locate the final allocator fallback block.")
init = init.replace(ending, """      close(fd);
   }
   mesa_loge("kbase: Mate9 allocator found no usable dma-buf heap; KBASE_PLACEABLE will remain disabled");
}""", 1)
source = source[:init_start] + init + source[init_end:]

old = """   if (kbase_dmabuf_available())
      props->supported_bo_flags |= PAN_KMOD_BO_FLAG_KBASE_PLACEABLE;"""
new = """   const bool mate9_placeable_available = kbase_dmabuf_available();
   if (mate9_placeable_available)
      props->supported_bo_flags |= PAN_KMOD_BO_FLAG_KBASE_PLACEABLE;
   mesa_logi("kbase: Mate9 KBASE_PLACEABLE available=%u supported_bo_flags=0x%x",
             mate9_placeable_available, props->supported_bo_flags);"""
if source.count(old) != 1:
    raise SystemExit("Could not locate KBASE_PLACEABLE device-property assignment.")
source = source.replace(old, new, 1)

old = """   if ((flags & PAN_KMOD_BO_FLAG_KBASE_PLACEABLE) && !exec && !grow) {
      const int fd = kbase_dmabuf_alloc(pages * 4096);
      uint64_t imported_pages = 0;
      bool sticky_mapped = false;
      void *anchor = fd >= 0 ? kbase_import_dmabuf(dev, fd, pages * 4096, true,
                                                    &imported_pages, &sticky_mapped) : NULL;
      if (anchor) {"""
new = """   if ((flags & PAN_KMOD_BO_FLAG_KBASE_PLACEABLE) && !exec && !grow) {
      mesa_logi("kbase: Mate9 placeable BO allocation requested size=%" PRIu64 " pages=%" PRIu64,
                size, pages);
      const int fd = kbase_dmabuf_alloc(pages * 4096);
      const int alloc_errno = fd < 0 ? errno : 0;
      mesa_logi("kbase: Mate9 own=1 dma-buf allocator result fd=%d errno=%d bytes=%" PRIu64,
                fd, alloc_errno, pages * 4096);
      uint64_t imported_pages = 0;
      bool sticky_mapped = false;
      void *anchor = fd >= 0 ? kbase_import_dmabuf(dev, fd, pages * 4096, true,
                                                    &imported_pages, &sticky_mapped) : NULL;
      const int import_errno = anchor ? 0 : errno;
      mesa_logi("kbase: Mate9 own=1 MEM_IMPORT result=%s anchor=%p pages=%" PRIu64
                " sticky_mapped=%u errno=%d",
                anchor ? "PASS" : "FAIL", anchor, imported_pages, sticky_mapped, import_errno);
      if (anchor) {"""
if source.count(old) != 1:
    raise SystemExit("Could not locate own=true placeable BO allocation branch.")
source = source.replace(old, new, 1)

old = """      if (fd >= 0)
         close(fd);
      /* An ordinary BO then: it works for everything but a placed mapping. */"""
new = """      if (fd >= 0)
         close(fd);
      mesa_logw("kbase: Mate9 placeable BO path unavailable; falling back to ordinary MEM_ALLOC "
                "(own=1 DMA-BUF and sticky mapping were not used)");
      /* An ordinary BO then: it works for everything but a placed mapping. */"""
if source.count(old) != 1:
    raise SystemExit("Could not locate placeable BO fallback.")
source = source.replace(old, new, 1)

path.write_text(source, encoding="utf-8")
print("Added Mate9 Kbase DMA-BUF allocator/own=1 diagnostics; allocation behavior is unchanged.")
PY

export PATH="/usr/lib/llvm-20/bin:$PATH"
export BUILD_DIR="build-android-api28"

# Preserve an exact reviewable record of every local build patch, including the
# synchronous Kbase fault-report instrumentation applied by the workflow above.
git -C "$PANVK_DIR" diff --check || die "PanVK source patch set contains whitespace errors."
git -C "$PANVK_DIR" diff --binary > "$OUT_DIR/panvk-source-patches.diff"
[[ -s "$OUT_DIR/panvk-source-patches.diff" ]] || die "Expected PanVK diagnostic patch set is empty."
PANVK_PATCHSET_SHA256="$(sha256sum "$OUT_DIR/panvk-source-patches.diff" | awk '{print $1}')"
export PANVK_PATCHSET_SHA256
echo "PanVK source patch-set SHA-256: $PANVK_PATCHSET_SHA256"
echo "Building PanVK source $ACTUAL_COMMIT plus recorded local patches for Android API 28 / arm64-v8a."
ANDROID_NDK_HOME="$NDK" BUILD_DIR="$BUILD_DIR" GRALLOC=0 sh ./build.sh "$NDK"

shopt -s nullglob
packages=(dist/mali-panvk-*.zip)
[[ ${#packages[@]} -gt 0 ]] || die "PanVK build produced no package ZIP."
package="${packages[-1]}"
unzip -t "$package"

driver="$OUT_DIR/libvulkan_panfrost.so"
unzip -p "$package" libvulkan_panfrost.so > "$driver"
[[ -s "$driver" ]] || die "Packaged Vulkan driver is empty."

"$BIN/llvm-readelf" -h "$driver" > "$OUT_DIR/elf-header.txt"
grep -q 'ELF64' "$OUT_DIR/elf-header.txt" || die "Driver is not ELF64."
grep -q 'AArch64' "$OUT_DIR/elf-header.txt" || die "Driver is not AArch64."

"$BIN/llvm-readelf" -d "$driver" > "$OUT_DIR/dynamic-dependencies.txt"
if grep -q 'libc.so.6' "$OUT_DIR/dynamic-dependencies.txt"; then
    die "Android driver unexpectedly depends on glibc."
fi
if grep -qi 'libX11' "$OUT_DIR/dynamic-dependencies.txt"; then
    die "Android driver unexpectedly depends on X11."
fi
if grep -Eq 'Shared library: \[(libhardware|libsync)\.so\]' "$OUT_DIR/dynamic-dependencies.txt"; then
    die "Android app-process driver still has private libhardware/libsync DT_NEEDED dependencies."
fi

"$BIN/llvm-nm" -D --defined-only "$driver" > "$OUT_DIR/exports.txt"
grep -q 'vk_icdGetInstanceProcAddr' "$OUT_DIR/exports.txt" || die "Missing vk_icdGetInstanceProcAddr."
if ! grep -q 'vk_icdNegotiateLoaderICDInterfaceVersion' "$OUT_DIR/exports.txt"; then
    echo "WARNING: ICD negotiation export was not found; APK harness can still test direct ICD entrypoints."
fi

unzip -p "$package" meta.json > "$OUT_DIR/driver-meta.json"
python3 - "$OUT_DIR/driver-meta.json" <<'PY'
import json
import sys
with open(sys.argv[1], encoding="utf-8") as stream:
    metadata = json.load(stream)
if metadata.get("minApi") != 28:
    raise SystemExit(f"metadata minApi is {metadata.get('minApi')!r}, expected 28")
if metadata.get("libraryName") != "libvulkan_panfrost.so":
    raise SystemExit("unexpected libraryName in PanVK package metadata")
print("Package metadata: minApi 28, ARM64 Vulkan driver")
PY

cp "$package" "$OUT_DIR/$(basename "$package")"
sha256sum "$driver" "$OUT_DIR/$(basename "$package")" > "$OUT_DIR/SHA256SUMS.txt"

MESA_VERSION="$(cat VERSION)"
NDK_VERSION="$(basename "$NDK")"
export ACTUAL_COMMIT MESA_VERSION NDK_VERSION
export DRIVER_PACKAGE="$(basename "$package")"
DRIVER_SHA256="$(sha256sum "$driver" | awk '{print $1}')"
export DRIVER_SHA256

python3 - "$OUT_DIR/build-manifest.json" <<'PY'
import json
import os
import sys
from datetime import datetime, timezone
manifest = {
    "project": "Mate 9 Vulkan Engine",
    "driver": "Mesa PanVK for Mali kbase",
    "sourceRepository": "https://github.com/JimVulkan/mali-panvk",
    "sourceCommit": os.environ["ACTUAL_COMMIT"],
    "localPatchSetSha256": os.environ["PANVK_PATCHSET_SHA256"],
    "localPatchFile": "panvk-source-patches.diff",
    "mesaVersion": os.environ["MESA_VERSION"],
    "androidApiTarget": 28,
    "abi": "arm64-v8a",
    "ndk": os.environ["NDK_VERSION"],
    "package": os.environ["DRIVER_PACKAGE"],
    "driverSha256": os.environ["DRIVER_SHA256"],
    "buildTimestampUtc": datetime.now(timezone.utc).isoformat(),
    "status": "compiled and statically checked; handset runtime not yet validated"
}
with open(sys.argv[1], "w", encoding="utf-8") as stream:
    json.dump(manifest, stream, indent=2)
    stream.write("\n")
PY

echo "PanVK API 28 build and static checks completed."
echo "Output: $OUT_DIR"
