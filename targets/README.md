# Aurora targets

Glass separates **board bring-up directories** from the **declarative Mac SKU
profile catalog**:

1. **`targets/<board>/` (3 board bring-up directories):** Board-specific boot
   runners, WinPE/disk-prep helpers, qualification records, and per-board
   `target.json` descriptors for [`j414s`](j414s/), [`j514s`](j514s/), and
   [`j714s`](j714s/).
2. **`tools/profiles/{families,skus}.json` (60 Apple Silicon Mac SKUs across
   21 SoC families, M1–M6 + A18 Pro):** Declarative driver build and signing
   profiles consumed by `tools/driver profile {list,show,build,sign}`. See
   [`docs/mac-sku-profiles.md`](../docs/mac-sku-profiles.md) for the full
   profile catalog and cross-build workflow.

## `target.json` schemas and `abg` compatibility

| Target directory | `target.json` schema | Read by `abg`? | Purpose |
| --- | --- | :---: | --- |
| [`targets/j414s/`](j414s/) | `aurora.target.v2` | Yes | Full `abg` orchestration manifest (boot runner, Aura/Mu builders, default profile, USB/MMIO aliases, USB4 router topology, hash-pinned acceptance candidate) |
| [`targets/j514s/`](j514s/) | `aurora.target.j514s.v1` | No | Board hardware metadata, Mu/Aura profile hints, and 24-driver bring-up baseline alongside disk/WinPE bring-up scripts |
| [`targets/j714s/`](j714s/) | `aurora.target.j714s.v1` | No | Board hardware metadata, Mu/Aura profile hints, and baseline driver list alongside `windows/build.sh` and N1 qualification receipts |

Currently **only `j414s`** uses the generic `aurora.target.v2` schema that
`auroradbg` (`TargetSpec.load`) accepts. Passing `j514s` or `j714s` to `abg`
raises `RuntimeError` until a board adopts `aurora.target.v2`.

## Selecting an `abg` target

`AURORADBG_TARGET` selects the active `abg` target; there is no implicit board
fallback in `abg`. Workspace-local development may set the selection in the
ignored root `.env`:

```text
AURORADBG_TARGET=j414s
```

`aurora.target.v2` keeps board data out of reusable orchestration code. A
`v2` target manifest owns:

- boot runner and artifact roots;
- generic Aura and Mu builder paths and firmware filename;
- default Mu profile and required features;
- USB port numbers and Windows MMIO aliases;
- MTP staging alias geometry;
- USB4 router adapter topology; and
- optional hash-pinned acceptance candidates.

Builders receive the selected target explicitly and seal it into their
manifests. Target names are allowed in target directories, measured fixtures,
hardware support tables, and compatibility entry points; generic APIs, feature
flags, and manifest schemas should describe capability rather than a board name.
