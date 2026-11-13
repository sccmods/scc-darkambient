@echo off
setlocal
set VCVARS="C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat"
for /d %%E in ("C:\Program Files\Microsoft Visual Studio\18\*") do if exist "%%E\VC\Auxiliary\Build\vcvars32.bat" set VCVARS="%%E\VC\Auxiliary\Build\vcvars32.bat"
call %VCVARS% >nul || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /std:c++17 /O2 /MT /W4 /EHsc pstest.cpp /Fobuild\ /Febuild\pstest.exe /link d3d9.lib d3dcompiler.lib user32.lib || exit /b 1
build\pstest.exe "C:\Games\Splinter Cell Conviction\src\system\LeadD3DRender.dll" build\pstest_out.txt
