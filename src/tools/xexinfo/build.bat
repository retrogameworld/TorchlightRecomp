@echo off
rem Builds xexinfo.exe against the XenonUtils library from tools\XenonRecomp.
setlocal
call "%~dp0..\..\..\tools\vcenv.bat" || exit /b 1
set "XR=%~dp0..\..\..\tools\XenonRecomp"
set "OUT=%~dp0..\..\..\builds\xexinfo"
if not exist "%OUT%" mkdir "%OUT%"
clang-cl /nologo /std:c++20 /O2 /EHsc /MT -Wno-everything ^
  /I"%XR%\XenonUtils" /I"%XR%\thirdparty\fmt\include" /I"%XR%\thirdparty\disasm" /I"%XR%\thirdparty" ^
  "%~dp0main.cpp" /Fo"%OUT%\\" /Fe"%OUT%\xexinfo.exe" ^
  "%XR%\build\XenonUtils\XenonUtils.lib" "%XR%\build\thirdparty\fmt\fmt.lib" "%XR%\build\thirdparty\disasm\disasm.lib" ^
  "%XR%\build\thirdparty\xxHash\cmake_unofficial\xxhash.lib"
exit /b %errorlevel%
