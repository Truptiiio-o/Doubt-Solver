@echo off
title Doubt Clearing Assistant Runner
echo ========================================
echo     Doubt Clearing Assistant Startup    
echo ========================================
echo.

:: Check for .env file and warn if GEMINI_API_KEY is empty
findstr /C:"GEMINI_API_KEY=" .env >nul
if %errorlevel% neq 0 (
    echo [Warning] .env file not found or corrupted.
    echo Creating .env file from .env.example...
    copy .env.example .env
)

:: Read GEMINI_API_KEY from .env
for /f "tokens=1,2 delims==" %%A in (.env) do (
    if "%%A"=="GEMINI_API_KEY" (
        set API_KEY=%%B
    )
)

if "%API_KEY%"=="" (
    echo [Action Required] GEMINI_API_KEY is not set in your .env file!
    echo Please open the .env file in this directory and paste your Gemini API key, then restart this script.
    echo.
    pause
    exit /b 1
)

:: Start the unified C++ helper & web server
echo Starting Doubt Clearing Assistant...
doubt_helper.exe
if %errorlevel% neq 0 (
    echo Failed to start doubt_helper.exe.
    pause
    exit /b %errorlevel%
)

