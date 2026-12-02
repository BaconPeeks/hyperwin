@echo off
rem HyperWin guest setup, copied to C:\HyperWin by machine prep.
rem "firstboot.cmd specialize" runs during Windows setup; with no argument it runs at first logon.

rem Windows setup demotes hwvsinput to demand start (StartOverride). That is fine: it loads on demand.
if "%1"=="specialize" exit /b 0

rem A boot cut short must not divert into the recovery environment, which this VM cannot run.
bcdedit /set {current} recoveryenabled no
bcdedit /set {current} bootstatuspolicy ignoreallfailures

rem A VM has nothing to save by sleeping, and a blanked display looks like a dead desktop.
powercfg /hibernate off
powercfg /change monitor-timeout-ac 0
powercfg /change monitor-timeout-dc 0
powercfg /change standby-timeout-ac 0
powercfg /change standby-timeout-dc 0
powercfg /change hibernate-timeout-ac 0
powercfg /change hibernate-timeout-dc 0

rem Trust the HyperWin package certificate so its driver packages install without a prompt.
certutil -addstore -f Root C:\HyperWin\hyperwin-ca.cer
certutil -addstore -f TrustedPublisher C:\HyperWin\hyperwin-pkg.cer

rem Guest agent: network (Wintun over vsock to the app), commands and file copies.
sc create HyperWinAgent binPath= "C:\HyperWin\hwagent.exe" start= auto DisplayName= "HyperWin guest agent"
sc failure HyperWinAgent reset= 60 actions= restart/2000/restart/2000/restart/2000
sc start HyperWinAgent

rem Debloat: apply the toggles the user chose in the app (debloat.cfg, written by machine prep).
if exist C:\HyperWin\debloat.cmd call C:\HyperWin\debloat.cmd

rem GPU: Vulkan over the shared window, rendered by the phone (gpu/README.md), and the rest of the
rem HyperWin drivers, sound among them.
call C:\HyperWin\gpu-install.cmd

rem The desktop on the phone's GPU: once, make the HyperWin screen the only display, so programs find the
rem HyperWin GPU as the default adapter. Done in this session because it changes the user's display settings.
if exist C:\HyperWin\gpu\hwmanager.exe C:\HyperWin\gpu\hwmanager.exe screen auto

rem The new drivers take over cleanly only after a restart. Windows shows this message while it counts down.
shutdown /r /t 30 /c "HyperWin has installed its drivers. Windows will restart by itself in 30 seconds."
