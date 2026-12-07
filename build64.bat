@echo off
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1
cd /d "%~dp0"

if not exist obj64 mkdir obj64
if not exist obj64\smoke mkdir obj64\smoke

cl /nologo /O2 /W3 /MT /EHs- /GS- /D BGM_SMOKE ^
  /Foobj64\smoke\ /Fe:bgm_smoke.exe ^
  bgm.cpp ^
  /link /OPT:REF /OPT:ICF /INCREMENTAL:NO || exit /b 1

cl /nologo /O2 /W3 /MT /EHs- /GS- /I ..\minhook\include ^
  /Foobj64\ /Fdobj64\bgm_64bit.pdb ^
  bgm.cpp ^
  ..\minhook\src\buffer.c ..\minhook\src\hook.c ^
  ..\minhook\src\trampoline.c ..\minhook\src\hde\hde64.c ^
  /link /DLL /MACHINE:X64 /OUT:bgm_64bit.dll /PDB:bgm_64bit.pdb ^
  kernel32.lib bcrypt.lib /OPT:REF /OPT:ICF /INCREMENTAL:NO || exit /b 1

echo Built bgm_64bit.dll
endlocal
