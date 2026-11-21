@echo off
rem build_test.bat [LeadD3DRender.dll]   (retail or Ubisoft Connect; both have the same 599 ps_3_0)
setlocal
call "%~dp0..\..\..\common\msvc.bat" || exit /b 1
set "DLL=%~1"
if not defined DLL set "DLL=C:\Games\Splinter Cell Conviction\src\system\LeadD3DRender.dll"
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /std:c++17 /O2 /MT /W4 /EHsc pstest.cpp /Fobuild\ /Febuild\pstest.exe /link d3d9.lib d3dcompiler.lib user32.lib || exit /b 1
build\pstest.exe "%DLL%" build\pstest_out.txt
