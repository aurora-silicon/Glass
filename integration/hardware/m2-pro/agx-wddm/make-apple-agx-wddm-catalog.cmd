@echo off
rem SPDX-License-Identifier: MIT
rem Build and sign the AppleAgxWddm catalog from the already-embed-signed .sys.
setlocal EnableExtensions EnableDelayedExpansion

set "MEDIA=%~1"
if "%MEDIA%"=="" exit /b 20
if not exist "%MEDIA%NTASI-APPLE-AGX-WDDM-STAGE.TAG" exit /b 21
if not exist "%MEDIA%package\AppleAgxWddm.inf" exit /b 22
if not exist "%MEDIA%package\AppleAgxWddm.sys" exit /b 23
if not exist "%MEDIA%package\AppleAgxWddm.cdf" exit /b 24
rem The CDF hashes the complete render bundle. MakeCat must see every member,
rem and native AuroraD3D11.dll packages must never fall back to or mix Triton.
set "CDF=%MEDIA%package\AppleAgxWddm.cdf"
set "CDF_NATIVE=0"
set "CDF_TRITON=0"
rem The ARM64 WinPE catalog image has cmd.exe but no findstr.exe.
set "CDF_D3D11=0"
set "CDF_DXGI=0"
for /f "usebackq tokens=1,2 delims==" %%A in ("%CDF%") do (
    set "CDF_LHS=%%A"
    set "CDF_RHS=%%B"
    if /I "!CDF_LHS:~0,6!"=="<HASH>" (
        if "!CDF_RHS!"=="" exit /b 36
        if /I not "!CDF_LHS:~6!"=="!CDF_RHS!" exit /b 36
        if /I "!CDF_RHS!"=="AuroraD3D11.dll" set "CDF_NATIVE=1"
        if /I "!CDF_RHS!"=="AuroraD3D11Triton.dll" set "CDF_TRITON=1"
        if /I "!CDF_RHS!"=="dxvk_d3d11.dll" set "CDF_D3D11=1"
        if /I "!CDF_RHS!"=="dxvk_dxgi.dll" set "CDF_DXGI=1"
        if not exist "%MEDIA%package\!CDF_RHS!" exit /b 36
    )
)
if "!CDF_NATIVE!!CDF_TRITON!"=="10" (
    set "BACKEND=native"
) else if "!CDF_NATIVE!!CDF_TRITON!"=="01" (
    set "BACKEND=triton"
) else (
    exit /b 35
)
if defined AGX_WDDM_D3D11_BACKEND (
    if /I not "%AGX_WDDM_D3D11_BACKEND%"=="native" if /I not "%AGX_WDDM_D3D11_BACKEND%"=="triton" exit /b 35
    if /I not "%AGX_WDDM_D3D11_BACKEND%"=="!BACKEND!" exit /b 35
)
if "!BACKEND!"=="native" (
    if not exist "%MEDIA%package\AuroraD3D11.dll" exit /b 30
    rem Refuse stray Triton/DXVK members in a native package; no accidental fallback.
    if not "!CDF_D3D11!!CDF_DXGI!"=="00" exit /b 37
    if exist "%MEDIA%package\AuroraD3D11Triton.dll" exit /b 37
    if exist "%MEDIA%package\dxvk_d3d11.dll" exit /b 37
    if exist "%MEDIA%package\dxvk_dxgi.dll" exit /b 37
) else (
    if not "!CDF_D3D11!"=="1" exit /b 31
    if not "!CDF_DXGI!"=="1" exit /b 32
    if not exist "%MEDIA%package\AuroraD3D11Triton.dll" exit /b 30
    if not exist "%MEDIA%package\dxvk_d3d11.dll" exit /b 31
    if not exist "%MEDIA%package\dxvk_dxgi.dll" exit /b 32
    if exist "%MEDIA%package\AuroraD3D11.dll" exit /b 37
)
if not exist "%MEDIA%package\vulkan_asahi.dll" exit /b 33
if not exist "%MEDIA%package\asahi_d3dkmt_icd.json" exit /b 34
if not exist "%MEDIA%makecat\makecat.exe" exit /b 25
if not exist "%MEDIA%signing\signtool.exe" exit /b 26
if not exist "%MEDIA%signing\OEM_Test_Cert_2017.pfx" exit /b 27
if not exist "%MEDIA%signing\OEM_Intermediate_Cert_2017.cer" exit /b 28

if not exist "%MEDIA%results" mkdir "%MEDIA%results"
set "LOG=%MEDIA%results\make-catalog.log"
pushd "%MEDIA%package"
"%MEDIA%makecat\makecat.exe" -v AppleAgxWddm.cdf >"%LOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
popd
if not "!RESULT!"=="0" exit /b !RESULT!
if not exist "%MEDIA%package\AppleAgxWddm.cat" exit /b 29

rem Use the WDK SignTool in WinPE so Windows sees the same catalog format and
rem certificate chain as the normal Windows driver-signing workflow.
"%MEDIA%signing\signtool.exe" sign /v /fd SHA256 /f "%MEDIA%signing\OEM_Test_Cert_2017.pfx" /p "" /ac "%MEDIA%signing\OEM_Intermediate_Cert_2017.cer" "%MEDIA%package\AppleAgxWddm.cat" >>"%LOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
if not "!RESULT!"=="0" exit /b !RESULT!
exit /b 0
