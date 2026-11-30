@echo off
rem USB passthrough in Windows (usb/README.md): usbip-win2 (a virtual USB host controller). The app attaches
rem whatever it exports from the phone, as it is plugged in. Nothing here touches the GPU or display
rem drivers. Run as administrator or SYSTEM. Safe to run again. Undo with remove-usb.cmd.
rem The older ring driver is only for the ring mode and tests; machines made by this app get it from drivers.json.
set G=C:\HyperWin\gpu\usb
if not exist "C:\Program Files\USBip\usbip.exe" if exist %G%\usbip-setup.exe %G%\usbip-setup.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART
rem A PowerShell task asked the phone for devices every two seconds. The app says when one is plugged in now
rem (UsbBridge.kt), so nothing waits in Windows; the task of an older install goes.
schtasks /end /tn HyperWinUsbWatch >nul 2>&1
schtasks /delete /f /tn HyperWinUsbWatch >nul 2>&1
del C:\HyperWin\usbwatch.ps1 >nul 2>&1
exit /b 0
