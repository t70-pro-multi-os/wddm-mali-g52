@echo off
setlocal
set "D3D10UMD_VDEC_FAKE="
set "MALIKM_FAKE="
set "MALIKM_FAKE_GPU="
set "LIBGL_ALWAYS_SOFTWARE="
set "GALLIUM_DRIVER="
set "MESA_LOADER_DRIVER_OVERRIDE="
set "GL=1"
set "DX=1"
"%~dp0gltri.exe" system --expect G57 --frames 12
set "GL=%ERRORLEVEL%"
"%~dp0mt6789-media.exe" "%~dp0baseline.mp4"
set "DX=%ERRORLEVEL%"
echo OpenGL G57 pixel test exit %GL%
echo Direct3D and H.264 surface test exit %DX%
if not "%GL%"=="0" exit /b 10
exit /b %DX%
