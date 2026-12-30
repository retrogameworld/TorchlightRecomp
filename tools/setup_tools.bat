@echo off
rem Downloads the projects this port is built on (exact versions), applies our changes (patches\) and builds
rem XenonRecomp and xexinfo. Run once.
setlocal
set "TOOLS=%~dp0"
set "PATCHES=%~dp0..\patches"

call :clone XenonRecomp   https://github.com/hedge-dev/XenonRecomp.git   ddd128bcca99fe8bfbb99bea583c972351fa6ace || exit /b 1
call :clone XenosRecomp   https://github.com/hedge-dev/XenosRecomp.git   990d03b28a27b50277ee5d8d942e1c5f873869d1 || exit /b 1
call :clone UnleashedRecomp https://github.com/hedge-dev/UnleashedRecomp.git cf829a9eca8fb680fba4b0409ddeb6ca92f22e3c || exit /b 1

git -C "%TOOLS%XenonRecomp" submodule update --init --recursive --jobs 8 || exit /b 1
git -C "%TOOLS%XenosRecomp" submodule update --init --recursive --jobs 8 || exit /b 1
rem (only the parts of UnleashedRecomp that are used)
git -C "%TOOLS%UnleashedRecomp" submodule update --init --jobs 8 thirdparty/SDL thirdparty/plume thirdparty/imgui thirdparty/stb thirdparty/ddspp thirdparty/concurrentqueue thirdparty/unordered_dense || exit /b 1
git -C "%TOOLS%UnleashedRecomp\thirdparty\plume" submodule update --init --jobs 8 || exit /b 1

call :patch "%TOOLS%XenonRecomp" "%PATCHES%\XenonRecomp.patch" || exit /b 1
call :patch "%TOOLS%UnleashedRecomp\thirdparty\plume" "%PATCHES%\plume.patch" || exit /b 1

call "%TOOLS%vcenv.bat" || exit /b 1
cmake -S "%TOOLS%XenonRecomp" -B "%TOOLS%XenonRecomp\build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl || exit /b 1
cmake --build "%TOOLS%XenonRecomp\build" || exit /b 1
call "%TOOLS%..\src\tools\xexinfo\build.bat" || exit /b 1
echo Tools ready.
exit /b 0

:clone
if exist "%TOOLS%%1\.git" exit /b 0
git -c core.autocrlf=false clone -c core.autocrlf=false --no-checkout %2 "%TOOLS%%1" || exit /b 1
git -C "%TOOLS%%1" checkout --quiet %3
exit /b %errorlevel%

:patch
git -C %1 apply --reverse --check --ignore-whitespace %2 >nul 2>&1 && (echo Already patched: %~nx2 & exit /b 0)
git -C %1 apply --ignore-whitespace --whitespace=nowarn %2 || (echo Could not apply %~nx2 & exit /b 1)
echo Patched: %~nx2
exit /b 0
