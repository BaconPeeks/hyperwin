@echo off
rem Installs or updates the HyperWin GPU in Windows (gpu/README.md): the ring driver hwgpu.sys and
rem the direct-channel Vulkan driver vulkan_hwvk.dll; also the input driver hwvsinput.sys, the phone storage
rem service hwfiles.exe, the sound driver hwaudio.sys and the touch driver hwhid.sys. Run as administrator or SYSTEM, by firstboot.cmd on new machines and by
rem the app on older ones. Safe to run again.
set G=C:\HyperWin\gpu
set "ERR=0"
set "IFCHG=-IfChanged"
if /i "%1"=="force" set "IFCHG="
rem Only when the ring driver changed: the screen driver holds it open, so stopping it for nothing leaves it
rem stopping until the next restart and the screen black.
fc /b %G%\hwgpu.sys %SystemRoot%\System32\drivers\hwgpu.sys >nul 2>&1 || (
rem If the screen driver still holds hwgpu.sys open, move the old file aside so the new one loads at the next start.
sc stop hwgpu >nul 2>&1
del %SystemRoot%\System32\drivers\hwgpu.old >nul 2>&1
move /y %SystemRoot%\System32\drivers\hwgpu.sys %SystemRoot%\System32\drivers\hwgpu.old >nul 2>&1 && echo 1> %G%\reboot.needed
copy /y %G%\hwgpu.sys %SystemRoot%\System32\drivers\hwgpu.sys || set "ERR=1"
)
sc query hwgpu >nul 2>&1 || sc create hwgpu type= kernel start= auto binPath= System32\drivers\hwgpu.sys DisplayName= "HyperWin GPU ring"
sc config hwgpu start= auto
sc start hwgpu >nul 2>&1
rem Apps link to the Vulkan loader, which Windows does not ship. Keep one something else installed,
rem and update ours (the marker says System32's copy came from here).
if not exist %SystemRoot%\System32\vulkan-1.dll echo.> %G%\vulkan-1.ours
if exist %G%\vulkan-1.ours copy /y %G%\vulkan-1.dll %SystemRoot%\System32\vulkan-1.dll
rem The same for 32-bit programs, which look in SysWOW64.
if not exist %SystemRoot%\SysWOW64\vulkan-1.dll echo.> %G%\vulkan-1-x86.ours
if exist %G%\vulkan-1-x86.ours copy /y %G%\vulkan-1_x86.dll %SystemRoot%\SysWOW64\vulkan-1.dll
rem The keyboard, mouse and gamepad driver: Windows keeps a loaded driver's file open, so the old
rem one is moved aside, and the new one loads at the next start.
set D=%SystemRoot%\System32\drivers
fc /b %G%\hwvsinput.sys %D%\hwvsinput.sys >nul 2>&1 || (
  del %D%\hwvsinput.old >nul 2>&1
  move /y %D%\hwvsinput.sys %D%\hwvsinput.old >nul && echo 1> %G%\reboot.needed
  copy /y %G%\hwvsinput.sys %D%\hwvsinput.sys || set "ERR=1"
)
rem Repair ROOT\HWVSINPUT\0000 (the gamepad bus PDO) if Windows PnP marked it FAILEDINSTALL (ConfigFlags=64).
reg query HKLM\SYSTEM\CurrentControlSet\Enum\ROOT\HWVSINPUT\0000 >nul 2>&1 && (
  reg add HKLM\SYSTEM\CurrentControlSet\Enum\ROOT\HWVSINPUT\0000 /v ConfigFlags /t REG_DWORD /d 0 /f >nul 2>&1
  reg add HKLM\SYSTEM\CurrentControlSet\Enum\ROOT\HWVSINPUT\0000 /v ClassGUID /t REG_SZ /d "{4d36e97d-e325-11ce-bfc1-08002be10318}" /f >nul 2>&1
  reg add HKLM\SYSTEM\CurrentControlSet\Enum\ROOT\HWVSINPUT\0000 /v Class /t REG_SZ /d System /f >nul 2>&1
  reg add HKLM\SYSTEM\CurrentControlSet\Enum\ROOT\HWVSINPUT\0000 /v DeviceDesc /t REG_SZ /d "HyperWin gamepad bus" /f >nul 2>&1
  reg add HKLM\SYSTEM\CurrentControlSet\Enum\ROOT\HWVSINPUT\0000 /v Mfg /t REG_SZ /d HyperWin /f >nul 2>&1
  reg delete HKLM\SYSTEM\CurrentControlSet\Enum\ROOT\HWVSINPUT\0000 /v DeviceReported /f >nul 2>&1
  pnputil /restart-device ROOT\HWVSINPUT\0000 >nul 2>&1
)
rem Phone storage as drives: its own kernel mapper (hwfiles.sys), WinFsp, and the HyperWinFiles service.
fc /b %G%\hwfiles.sys %SystemRoot%\System32\drivers\hwfiles.sys >nul 2>&1 || (
  sc stop HyperWinFiles >nul 2>&1 && ping -n 3 127.0.0.1 >nul
  sc stop hwfiles >nul 2>&1
  del %SystemRoot%\System32\drivers\hwfiles.old >nul 2>&1
  move /y %SystemRoot%\System32\drivers\hwfiles.sys %SystemRoot%\System32\drivers\hwfiles.old >nul 2>&1 && echo 1> %G%\reboot.needed
  copy /y %G%\hwfiles.sys %SystemRoot%\System32\drivers\hwfiles.sys || set "ERR=1"
)
sc query hwfiles >nul 2>&1 || sc create hwfiles type= kernel start= auto binPath= System32\drivers\hwfiles.sys DisplayName= "HyperWin phone storage driver"
sc config hwfiles start= auto
sc start hwfiles >nul 2>&1
reg query HKLM\SOFTWARE\WOW6432Node\WinFsp /v InstallDir >nul 2>&1 || msiexec /i %G%\winfsp.msi /qn /norestart
if not exist C:\HyperWin\files mkdir C:\HyperWin\files
fc /b %G%\hwfiles.exe C:\HyperWin\files\hwfiles.exe >nul 2>&1 || (
  sc stop HyperWinFiles >nul 2>&1 && ping -n 3 127.0.0.1 >nul
  copy /y %G%\hwfiles.exe C:\HyperWin\files\hwfiles.exe || set "ERR=1"
)
sc query HyperWinFiles >nul 2>&1 || sc create HyperWinFiles type= own start= auto binPath= C:\HyperWin\files\hwfiles.exe DisplayName= "HyperWin phone storage"
sc failure HyperWinFiles reset= 60 actions= restart/2000 >nul
sc start HyperWinFiles
rem Speakers and microphone, touch screen and touchpad, the ACPI render-only GPU adapter, and phone-screen driver.
rem install-driver.ps1 hashes all files in each package folder and skips unchanged healthy packages unless forced.
rem Older installs also created a synthetic ROOT adapter. Remove it so the single-instance miniport has only ACPI\HWGP0001.
"%G%\hwdev.exe" remove Root\HwGpuAdapter >nul 2>&1
set "GPUID=ACPI\HWGP0001"
powershell -NoProfile -ExecutionPolicy Bypass -File %G%\install-driver.ps1 hwaudio Root\HwAudio %IFCHG% || set "ERR=1"
powershell -NoProfile -ExecutionPolicy Bypass -File %G%\install-driver.ps1 hwhid Root\HwHid %IFCHG% || set "ERR=1"
rem The display driver: Triton (gpu/guest/triton) when this app carries it, the older hwgpuw otherwise. Both serve
rem ACPI\HWGP0001, and -Service makes a Windows that went back to the other one count as changed.
set "GPUPKG=hwgpuw"
if exist %G%\hwtriton\hwtriton.inf set "GPUPKG=hwtriton"
rem Remove retired guest-side OpenGL ICDs (hwgladio*, libgallium_wgl*, dx\zink*) left by older app versions.
del /f /q %G%\hwtriton\hwgladio.dll %G%\hwtriton\hwgladio_x86.dll %G%\hwtriton\libgallium_wgl.dll %G%\hwtriton\libgallium_wgl_x86.dll >nul 2>&1
if exist %G%\dx\zink rd /s /q %G%\dx\zink
if exist %G%\dx\zink-x86 rd /s /q %G%\dx\zink-x86
reg delete HKLM\SOFTWARE\HyperWin\Gpu /v OpenGLBackend /f >nul 2>&1
powershell -NoProfile -ExecutionPolicy Bypass -File %G%\install-driver.ps1 %GPUPKG% %GPUID% %IFCHG% -Service %GPUPKG% || set "ERR=1"
rem With hwtriton that adapter is the screen, so hwidd must add no monitor of its own: with two, both draw on the
rem phone's one screen and it flickers between them. hwidd.dll asks this key, named for the older driver. It reads
rem the key when it starts, so set it before the screen driver goes in.
if "%GPUPKG%"=="hwtriton" reg add HKLM\SYSTEM\CurrentControlSet\Services\hwgpuw\Parameters /v Display /t REG_DWORD /d 1 /f >nul
powershell -NoProfile -ExecutionPolicy Bypass -File %G%\install-driver.ps1 hwidd Root\HwIdd %IFCHG% || set "ERR=1"
rem The desktop on the phone's GPU (wddm/README.md): DWM and the screen driver use the HyperWin GPU, and the
rem screen driver asks for it. Set once; a value someone changed is left alone.
reg query HKLM\SOFTWARE\HyperWin\Gpu /v HWD3D_SYSTEM >nul 2>&1 || reg add HKLM\SOFTWARE\HyperWin\Gpu /v HWD3D_SYSTEM /t REG_SZ /d dwm.exe,WUDFHost.exe /f >nul
reg query HKLM\SOFTWARE\HyperWin\Gpu /v IddRender >nul 2>&1 || reg add HKLM\SOFTWARE\HyperWin\Gpu /v IddRender /t REG_DWORD /d 1 /f >nul
rem The HyperWin screen is the display at every logon, not just the first: Windows can lose its display settings,
rem and the phone's screen then stays black. Setting the mode again also starts the picture: a screen that is already
rem right stays black after a boot until this runs.
rem HyperWin Manager does that at sign-in now, from the notification area; the older entry and program go.
taskkill /f /im dispset.exe >nul 2>&1
del %G%\dispset.exe >nul 2>&1
reg delete HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Run /v HyperWinScreen /f >nul 2>&1
reg add HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Run /v HyperWinManager /t REG_SZ /d "%G%\hwmanager.exe" /f >nul
rem The Vulkan loader finds drivers through this key: value name = the driver's manifest, data 0.
rem Vulkan finds the driver through the adapter's VulkanDriverName. The global key is only for a
rem machine that has no adapter (wddm/README.md).
set HWAD=0
powershell -NoProfile -Command "if (Get-PnpDevice | ? HardwareID -contains '%GPUID%') { exit 0 } else { exit 1 }" && set HWAD=1
rem With the adapter, Vulkan is found through its own VulkanDriverName: the global key goes. Without it the key is added.
if "%HWAD%"=="1" (reg delete HKLM\SOFTWARE\Khronos\Vulkan\Drivers /v %G%\vulkan_hwvk.json /f >nul 2>&1) else (reg add HKLM\SOFTWARE\Khronos\Vulkan\Drivers /v %G%\vulkan_hwvk.json /t REG_DWORD /d 0 /f)
rem Remove the retired Gfxstream guest ICD and global registrations left by older app versions.
reg delete HKLM\SOFTWARE\Khronos\Vulkan\Drivers /v %G%\vulkan_hwgpu.json /f >nul 2>&1
reg delete HKLM\SOFTWARE\Khronos\Vulkan\Drivers /v C:\HyperWin\vulkan_gfxstream.json /f >nul 2>&1
del /f /q C:\HyperWin\vulkan_gfxstream.json %G%\vulkan_hwgpu* >nul 2>&1
for /r "%G%" %%f in (vulkan_hwgpu*) do del /f /q "%%f" >nul 2>&1
rem The DXVK and DXVK-Sarek layers are no longer sent, so their old folders go (the sync only adds and replaces).
if exist %G%\dx\dxvk rd /s /q %G%\dx\dxvk
if exist %G%\dx\sarek rd /s /q %G%\dx\sarek
rem Send To entries for vkd3d-proton and HwD3D (gpu\dx\use.cmd), and GPU PhysX's.
for /d %%u in (C:\Users\*) do if exist "%%u\AppData\Roaming\Microsoft\Windows\SendTo" call :sendto "%%u\AppData\Roaming\Microsoft\Windows\SendTo"
call :sendto "C:\Users\Default\AppData\Roaming\Microsoft\Windows\SendTo"
rem USB passthrough has its own installer, kept apart so a USB failure never touches the display.
if exist %G%\usb\install-usb.cmd call %G%\usb\install-usb.cmd
exit /b %ERR%

:sendto
if not exist "%~1" mkdir "%~1"
rem DXVK and DXVK-Sarek in Windows are gone (Direct3D is translated on the phone): their old entries go too.
del /f /q "%~1\GPU - DXVK, Direct3D 8 to 11.cmd" "%~1\GPU - DXVK-Sarek, Direct3D 8 to 11.cmd" 2>nul
rem OpenGL is selected in HyperWin Manager through the WDDM ICD; no per-game Zink DLL copy action.
del /f /q "%~1\GPU - Zink, OpenGL.cmd" 2>nul
(echo @call %G%\dx\use.cmd vkd3d %%*^& timeout /t 3 ^>nul)> "%~1\GPU - vkd3d-proton, Direct3D 12.cmd"
(echo @call %G%\dx\use.cmd hwd3d %%*^& timeout /t 3 ^>nul)> "%~1\GPU - HwD3D, Direct3D 11 on the phone.cmd"
(echo @call %G%\dx\use.cmd off %%*^& timeout /t 3 ^>nul)> "%~1\GPU - Windows default.cmd"
rem GPU PhysX (physx\use.cmd): our stand-in DLLs beside a 32-bit PhysX game, or taken away again.
(echo @call %G%\physx\use.cmd on %%*^& timeout /t 5 ^>nul)> "%~1\GPU - PhysX effects (pxvk).cmd"
(echo @call %G%\physx\use.cmd off %%*^& timeout /t 5 ^>nul)> "%~1\GPU - PhysX effects off.cmd"
exit /b 0
