@echo off
set HWD3D_UMDLOG=C:\HyperWin\gpu\probe\edge-video-umd-live.log
set HWD3D_UMDCALLS=1
start "" C:\Progra~2\Microsoft\Edge\Application\msedge.exe --user-data-dir=C:\HyperWin\gpu\probe\edge-instrumented-profile --no-first-run --autoplay-policy=no-user-gesture-required --enable-logging --v=1 --log-file=C:\HyperWin\gpu\probe\edge-video-live.log --app=file:///C:/HyperWin/gpu/probe/video_browser_test.html
