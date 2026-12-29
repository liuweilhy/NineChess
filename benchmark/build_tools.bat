@echo off
rem Build tools: DepthProbe (depth timing), ReplayDebug (dual-model replay), TestMill (mill detection A/B), EvalProbe (evaluate scoring standard verifier)
rem Result exes: bin\DepthProbe.exe bin\ReplayDebug.exe bin\TestMill.exe bin\EvalProbe.exe
setlocal
rem 直接用文件系统目录设置 MSVC/SDK 环境（不调用 vcvars64.bat，避免其内部 reg.exe 在沙箱被拦截导致 SDK 头文件路径缺失）。
set "VCMSVC_ROOT=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC"
if not exist "%VCMSVC_ROOT%" set "VCMSVC_ROOT=C:\Program Files\Microsoft Visual Studio\2019\Community\VC\Tools\MSVC"
set "SDK_ROOT=C:\Program Files (x86)\Windows Kits\10"
for /f "delims=" %%D in ('dir /b /ad /o-n "%VCMSVC_ROOT%" 2^>nul') do if not defined VCTOOLS set "VCTOOLS=%VCMSVC_ROOT%\%%D"
for /f "delims=" %%D in ('dir /b /ad /o-n "%SDK_ROOT%\Include" 2^>nul') do if not defined SDKVER set "SDKVER=%%D"
if not defined VCTOOLS (echo Cannot locate MSVC toolset & exit /b 1)
if not defined SDKVER (echo Cannot locate Windows 10 SDK & exit /b 1)
set "PATH=%VCTOOLS%\bin\Hostx64\x64;%PATH%"
set "INCLUDE=%VCTOOLS%\include;%SDK_ROOT%\Include\%SDKVER%\ucrt;%SDK_ROOT%\Include\%SDKVER%\shared;%SDK_ROOT%\Include\%SDKVER%\um"
set "LIB=%VCTOOLS%\lib\x64;%SDK_ROOT%\Lib\%SDKVER%\ucrt\x64;%SDK_ROOT%\Lib\%SDKVER%\um\x64"
set CFLAGS=/nologo /c /O2 /GL /Oi /EHsc /permissive- /utf-8 /W0 /D_CRT_SECURE_NO_WARNINGS /DNDEBUG
if not exist obj\tools mkdir obj\tools
if not exist obj\old mkdir obj\old
if not exist obj\new mkdir obj\new
if not exist obj\may mkdir obj\may
if not exist obj\head mkdir obj\head
if not exist bin mkdir bin
if not exist obj\old\ninechess.obj (cl %CFLAGS% /Fo:obj\old\ old_engine\ninechess.cpp old_engine\ninechessai_ab.cpp)
rem WORK 与 HEAD 每次强制重编（3+1 个文件仅数秒），避免改 ai_ab 或 CFLAGS 后链接旧 obj。
cl %CFLAGS% /Fo:obj\new\ ..\NineChess\src\ninechess.cpp ..\NineChess\src\ninechess_ai_ab.cpp ..\NineChess\src\ninechess_symmetry.cpp
if errorlevel 1 exit /b 1
if not exist obj\may\ninechess.obj (cl %CFLAGS% /Fo:obj\may\ may_engine\ninechess.cpp may_engine\ninechess_ai_ab.cpp)
rem head_engine = git HEAD 的 AI 快照（namespace nchead）：每次强制重编。
cl %CFLAGS% /I..\NineChess\src /DNINECHESS_BENCHMARK_HEAD_FRIEND /Fo:obj\head\ head_engine\ninechess_ai_ab.cpp
if errorlevel 1 exit /b 1
cl %CFLAGS% /I..\NineChess\src /Fo:obj\tools\ depthprobe.cpp replay_debug.cpp test_oldmill.cpp evalprobe.cpp evalab_row.cpp vs_head.cpp orderprobe.cpp vs_head_engine.cpp searchregression.cpp
if errorlevel 1 exit /b 1
cl %CFLAGS% /I..\NineChess\src /DPROBE_ENGINE_HEAD /Fo:obj\tools\orderprobe_head.obj orderprobe.cpp
if errorlevel 1 exit /b 1
link /nologo /LTCG /OUT:bin\DepthProbe.exe /SUBSYSTEM:CONSOLE obj\tools\depthprobe.obj obj\old\ninechess.obj obj\old\ninechessai_ab.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj
link /nologo /LTCG /OUT:bin\ReplayDebug.exe /SUBSYSTEM:CONSOLE obj\tools\replay_debug.obj obj\old\ninechess.obj obj\old\ninechessai_ab.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj
link /nologo /LTCG /OUT:bin\TestMill.exe /SUBSYSTEM:CONSOLE obj\tools\test_oldmill.obj obj\old\ninechess.obj obj\new\ninechess.obj
link /nologo /LTCG /OUT:bin\EvalProbe.exe /SUBSYSTEM:CONSOLE obj\tools\evalprobe.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj
link /nologo /LTCG /OUT:bin\EvalAbRow.exe /SUBSYSTEM:CONSOLE obj\tools\evalab_row.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj
link /nologo /LTCG /OUT:bin\VsHead.exe /SUBSYSTEM:CONSOLE obj\tools\vs_head.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj
link /nologo /LTCG /OUT:bin\OrderProbe.exe /SUBSYSTEM:CONSOLE obj\tools\orderprobe.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj
link /nologo /LTCG /OUT:bin\VsHeadCode.exe /SUBSYSTEM:CONSOLE obj\tools\vs_head_engine.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj obj\head\ninechess_ai_ab.obj
link /nologo /LTCG /OUT:bin\OrderProbeHead.exe /SUBSYSTEM:CONSOLE obj\tools\orderprobe_head.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj obj\head\ninechess_ai_ab.obj
link /nologo /LTCG /OUT:bin\SearchRegression.exe /SUBSYSTEM:CONSOLE obj\tools\searchregression.obj obj\new\ninechess.obj obj\new\ninechess_ai_ab.obj obj\new\ninechess_symmetry.obj
echo Build OK: bin\DepthProbe.exe bin\ReplayDebug.exe bin\TestMill.exe bin\EvalProbe.exe bin\EvalAbRow.exe bin\VsHead.exe bin\OrderProbe.exe bin\VsHeadCode.exe bin\OrderProbeHead.exe bin\SearchRegression.exe
endlocal
