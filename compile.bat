@echo off
echo Compiling resources...
windres resource.rc -O coff -o resource.res
if %errorlevel% neq 0 (
    echo Resource compilation FAILED!
    exit /b %errorlevel%
)
echo Compiling C++ background helper...
g++ -O2 -std=c++17 -Iinclude -DASIO_STANDALONE audio_capture.cpp resource.res -o doubt_helper.exe -lws2_32 -lmswsock -lwinhttp -lole32 -lgdi32 -lgdiplus -luser32 -luuid -lshell32
if %errorlevel% neq 0 (
    echo Compilation FAILED!
    exit /b %errorlevel%
)
echo Compilation successful. Created doubt_helper.exe.
