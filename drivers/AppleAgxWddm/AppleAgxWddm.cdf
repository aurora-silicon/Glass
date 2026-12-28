; SPDX-License-Identifier: MIT
;
; Every file the INF's [SourceDisksFiles]/CopyFiles ships MUST be covered
; here: an INF that copies a file the catalogue does not cover fails package
; validation at install time. The D3D11 Triton UMD, its renamed DXVK backend,
; the ARM64X D3D12 UMD triad (forwarder + ARM64 + ARM64EC), and the D3DKMT
; Honeykrisp Vulkan ICD/manifest form the full DriverStore bundle.
; AuroraD3D11_x86.dll does not exist yet and remains deliberately absent.
[CatalogHeader]
Name=AppleAgxWddm.cat
ResultDir=.\
PublicVersion=0x00000001
CatalogVersion=2
HashAlgorithms=SHA256
EncodingType=0x00010001
CATATTR1=0x10010001:OSAttr:2:10.0_ARM64

[CatalogFiles]
<HASH>AppleAgxWddm.inf=AppleAgxWddm.inf
<HASH>AppleAgxWddm.sys=AppleAgxWddm.sys
<HASH>AuroraD3D11Triton.dll=AuroraD3D11Triton.dll
<HASH>AuroraD3D12.dll=AuroraD3D12.dll
<HASH>AuroraD3D12_arm64.dll=AuroraD3D12_arm64.dll
<HASH>AuroraD3D12_ec.dll=AuroraD3D12_ec.dll
<HASH>dxvk_d3d11.dll=dxvk_d3d11.dll
<HASH>dxvk_dxgi.dll=dxvk_dxgi.dll
<HASH>vulkan_asahi.dll=vulkan_asahi.dll
<HASH>asahi_d3dkmt_icd.json=asahi_d3dkmt_icd.json
