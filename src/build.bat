@echo off
rem Builds TorchlightRecomp.exe + Settings.exe into builds\runtime. See BUILDING.md for the steps before this one.
setlocal
call "%~dp0..\tools\vcenv.bat" || exit /b 1
set "OUT=%~dp0..\builds\runtime"
cmake -S "%~dp0." -B "%OUT%" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl || exit /b 1
cmake --build "%OUT%" --target TorchlightRecomp Settings
exit /b %errorlevel%
