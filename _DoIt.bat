@ECHO OFF
SETLOCAL EnableExtensions
CD /D "%~dp0"

REM --- Collect Release builds (same layout as 4Tab / VS defaults) ---
DEL /Q 4Peek32.exe 4Peek64.exe 4PeekA64.exe 2>NUL

IF EXIST "Release\4Peek.exe" (
  COPY /Y "Release\4Peek.exe" 4Peek32.exe >NUL
  ECHO [OK] 4Peek32.exe  ^<- Release\4Peek.exe
) ELSE (
  ECHO [!!] Missing Release\4Peek.exe  ^(build Win32 Release first^)
)

IF EXIST "x64\Release\4Peek.exe" (
  COPY /Y "x64\Release\4Peek.exe" 4Peek64.exe >NUL
  ECHO [OK] 4Peek64.exe  ^<- x64\Release\4Peek.exe
) ELSE (
  ECHO [!!] Missing x64\Release\4Peek.exe  ^(build x64 Release first^)
)

IF EXIST "ARM64\Release\4Peek.exe" (
  COPY /Y "ARM64\Release\4Peek.exe" 4PeekA64.exe >NUL
  ECHO [OK] 4PeekA64.exe ^<- ARM64\Release\4Peek.exe
) ELSE (
  ECHO [!!] Missing ARM64\Release\4Peek.exe  ^(build ARM64 Release first^)
)

REM Need at least one EXE
IF NOT EXIST 4Peek32.exe IF NOT EXIST 4Peek64.exe IF NOT EXIST 4PeekA64.exe (
  ECHO.
  ECHO Nothing to package. Open 4Peek.sln and build Release for Win32 / x64 / ARM64.
  EXIT /B 1
)

REM --- ZIP (prefer 7-Zip like 4Tab; fallback to tar/PowerShell) ---
IF EXIST 4Peek.zip DEL /Q 4Peek.zip

SET "FILES="
IF EXIST 4Peek32.exe  SET "FILES=%FILES% 4Peek32.exe"
IF EXIST 4Peek64.exe  SET "FILES=%FILES% 4Peek64.exe"
IF EXIST 4PeekA64.exe SET "FILES=%FILES% 4PeekA64.exe"
SET "FILES=%FILES% 4Peek.ini README.md LICENSE"
FOR %%F IN (4Peek-*.ini) DO SET "FILES=%FILES% %%F"

WHERE 7z >NUL 2>NUL
IF NOT ERRORLEVEL 1 (
  7z a -tzip -mx=9 -mfb=258 -mm=Deflate 4Peek.zip %FILES% >NUL
  IF ERRORLEVEL 1 (
    ECHO [!!] 7z failed
    EXIT /B 1
  )
  ECHO [OK] 4Peek.zip via 7z
  GOTO :done
)

WHERE tar >NUL 2>NUL
IF NOT ERRORLEVEL 1 (
  tar -a -cf 4Peek.zip %FILES%
  IF ERRORLEVEL 1 (
    ECHO [!!] tar failed
    EXIT /B 1
  )
  ECHO [OK] 4Peek.zip via tar
  GOTO :done
)

powershell -NoProfile -Command ^
  "Compress-Archive -Path ($env:FILES.Trim() -split '\s+') -DestinationPath 4Peek.zip -Force"
IF ERRORLEVEL 1 (
  ECHO [!!] PowerShell Compress-Archive failed
  EXIT /B 1
)
ECHO [OK] 4Peek.zip via PowerShell

:done
ECHO.
DIR 4Peek*.exe 4Peek.zip 2>NUL
ECHO.
ECHO Done.
ENDLOCAL
EXIT /B 0
