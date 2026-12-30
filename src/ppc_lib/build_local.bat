@echo off
rem Compiles the translated game code (builds\ppc_local) -> builds\ppc_lib_local\TorchlightPPC.lib
setlocal
call "%~dp0..\..\tools\vcenv.bat" || exit /b 1
set "ROOT=%~dp0..\.."
cmake -S "%~dp0." -B "%ROOT%\builds\ppc_lib_local" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang-cl || exit /b 1
cmake --build "%ROOT%\builds\ppc_lib_local"
exit /b %errorlevel%
