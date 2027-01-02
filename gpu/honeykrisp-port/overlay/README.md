# drm-uapi Windows overlay

*(Originally from the archived pre-Glass plan `honeykrisp-h1-execution.md` §5.3.)* Three files:

- `drm-uapi/asahi_drm.h` — 3-line shadow: defines `_DRM_H_` via
  `ntagx_drm_compat.h` first, then `#include_next`s the real, unmodified MIT
  `asahi_drm.h` from the mesa worktree.
- `drm-uapi/drm.h` — 1-line shadow, for any other file that
  `#include "drm-uapi/drm.h"` with the prefix (`vk_drm_syncobj.c:29`,
  `hk_queue.c`).
- `ntagx_drm_compat.h` — the shim proper: `drm.h`'s non-Linux-branch
  typedefs, the `_IOC`/`DRM_IO*` macro family (re-expressed in terms of
  `drivers/AppleAgxWddm/core/kmd_uapi.h`'s already-pinned `NTASI_KMD_UAPI_IOC*`,
  formerly `src/kmd-uapi-core/kmd_uapi.h`, so there is exactly one bit-math
  implementation), and the `drm_syncobj_*` struct/flag/ioctl-number mirrors.

## Verified cross-syntax-check

`overlay_smoke_test.c` `#include`s the real upstream `asahi_drm.h` through
this overlay and `_Static_assert`s the resulting `DRM_IOCTL_ASAHI_*` values
against the same 11 pinned literals `kmd_uapi.h` itself asserts, plus two
`DRM_IOCTL_SYNCOBJ_*` values against `kmd_uapi.h`'s independently-computed
`NTASI_KMD_UAPI_IOCTL_SYNCOBJ_*` mirrors.

No llvm-mingw toolchain is installed on this host
(`aarch64-w64-mingw32-clang`/`-gcc` not found, checked via `which`); Apple
clang 21 (`/usr/bin/clang`, `Target: arm64-apple-darwin27.0.0`) does accept
`--target=aarch64-w64-mingw32` for `-fsyntax-only` on this narrow TU because
nothing here reaches past clang's own bundled freestanding `<stdint.h>`/
`<stddef.h>` into real Windows SDK/mingw headers.

Run from this directory or with `-I` pointing here:

```sh
clang --target=aarch64-w64-mingw32 -std=c11 -fsyntax-only \
  -I . \
  -I ../../../drivers/AppleAgxWddm/core \
  -I $ASAHI/worktrees/mesa-agx-failclosed-g15-g17/include \
  overlay_smoke_test.c
```

**Result: PASSES** (exit 0; one harmless `-Winclude-next-absolute-path`
note about how `#include_next` resolved the search start, not an error).

The plan's stricter "Done when" bullet in SS6 item 2 additionally asks for
`-std=c11 -Wpedantic -Werror`. Run literally, that combination **does not
pass** — for two specific, well-understood reasons that are properties of
the *real, unmodified* upstream header and of `#include_next` itself, not
shim defects:

1. `#include_next` is flagged as a GNU extension (`-Wgnu-include-next`).
2. The real `asahi_drm.h`'s own anonymous `enum { DRM_IOCTL_ASAHI_* = ... }`
   (asahi_drm.h:1176-1188, VERIFIED, copied byte-for-byte via
   `#include_next` — this overlay never edits it) has six values whose
   `DRM_IOWR` (dir=READWRITE) encoding exceeds `INT_MAX`, which strict C11
   `-Wpedantic` flags as a C23 extension. This is the *exact* reason
   `drivers/AppleAgxWddm/core/kmd_uapi.h`'s own header comment gives for using
   `#define` macros instead of an enum for its 11-ioctl mirror — the real
   upstream header made the other choice, and this overlay compiles it
   verbatim, by design.

With those two specific, expected diagnostics suppressed
(`-Wno-gnu-include-next -Wno-c23-extensions`), `-Wpedantic -Werror`
otherwise passes clean. Also verified clean with plain native host clang
(no `--target` override at all).
