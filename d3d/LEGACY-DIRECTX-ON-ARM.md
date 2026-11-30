# Installing legacy DirectX components on Windows on Arm

This guide covers optional DirectX libraries required by some older games,
such as `d3dx9_43.dll`, `XAudio2_7.dll`, XACT, and XInput 1.3. These are
separate from Windows' built-in Direct3D runtime. Installing the June 2010
package does not upgrade or replace the DirectX version reported by Windows.

Windows 11 on Arm can run x86 and x64 applications under emulation, and
Microsoft lists x86 DirectX 9, 10, 11, and 12 apps as supported. The June 2010
redistributable page does not list Windows 10/11 or Arm as supported operating
systems, and Microsoft does not publish a separate ARM64 package for these
legacy libraries. Treat an installer result on Arm as something to verify,
especially on a custom or virtualized Windows image.

## Recommended installation

1. **Use the game's prerequisite installer first.** Look in the game's
   `_Redist`, `DirectX`, or `Support` folder for `DXSETUP.exe` or
   `dxwebsetup.exe`. Run it as administrator and let it complete.
2. **If the game has no DirectX prerequisite, download the official**
   [DirectX End-User Runtimes (June 2010)](https://www.microsoft.com/en-us/download/details.aspx?id=8109).
   Run the downloaded self-extractor, choose a temporary folder, then run the
   extracted `DXSETUP.exe` as administrator. For an unattended install, open
   an elevated Command Prompt in that folder and run:

   ```bat
   DXSETUP.exe /silent
   ```

   This is Microsoft's documented DirectSetup installation path. The
   redistributable contains optional components from the legacy DirectX SDK;
   it does not replace Windows' core DirectX runtime.
3. **Install other prerequisites separately.** The DirectX package does not
   install Visual C++ runtimes. If the game asks for `msvcr100.dll`, for
   example, install the game's Visual C++ 2010 prerequisite for the game's
   architecture.

Microsoft recommends that game installers run DirectSetup instead of deciding
from a DirectX version number or a DLL file-existence check whether the
optional components are installed. `dxdiag` can show the core runtime version;
it does not prove that a particular legacy side-by-side DLL is present.

## Verify the architecture and missing component

Use the game's error message or dependency report to identify the exact DLL,
then check the executable's architecture. An x86 game needs x86 DLLs; an x64
game needs x64 DLLs. On Windows on Arm, x86 file-system access to
`%windir%\System32` is redirected to `%windir%\SysWOW64`. A DLL for the wrong
architecture cannot satisfy the dependency.

Check the specific file in the game's directory and the appropriate Windows
system directory after setup. A successful installer exit code by itself is
not proof that the needed architecture's files were installed. If setup fails,
inspect `DXError.log` and `DirectX.log` in the Windows directory and retry the
game-provided prerequisite before trying manual repair.

## HyperWin ARM64 guest fallback

On the Pixel 6 Pro Windows 11 ARM64 guest tested for HyperWin, the official
June 2010 package was extracted and `DXSETUP.exe /silent` returned exit code
`0`, but its log showed x64 INF processing only. The required x86 DLLs remained
absent from `SysWOW64`, so Borderlands still could not pass its missing-DLL
startup stage.

For that guest only, extracting the needed x86 CABs from the same signed
Microsoft redistributable and copying the specific x86 DLLs into
`C:\Windows\SysWOW64` allowed Borderlands to get past the missing-DLL error.
The tested files were:

- `d3dx9_43.dll`
- `D3DCompiler_43.dll`
- `xactengine3_7.dll`
- `XAudio2_7.dll`
- `XAPOFX1_5.dll`
- `X3DAudio1_7.dll`

`xinput1_3.dll` was already present. This manual CAB extraction is a tested
HyperWin workaround, not Microsoft's documented installation method or a
verified general Windows-on-Arm fix. Use only files from the official signed
Microsoft package; do not download individual DLLs from third-party sites.
Install only components the game actually requires.

After the DLL error was resolved, Borderlands reported that the video device
did not support alpha blending with `D3DFMT_A16B16G16R16F`. That is a separate
GPU capability issue; installing DirectX optional components does not resolve
it. Use the game's log/error to continue diagnosis rather than repeating the
DirectX installation.

## References

- [Microsoft: DirectX Installation for Game Developers](https://learn.microsoft.com/en-us/windows/win32/dxtecharts/directx-setup-for-game-developers)
- [Microsoft: DirectX End-User Runtimes (June 2010)](https://www.microsoft.com/en-us/download/details.aspx?id=8109)
- [Microsoft: Troubleshooting x86 desktop apps on Arm](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-troubleshooting-x86)
- [Microsoft: How emulation works on Arm](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-x86-emulation)
- [Microsoft: File System Redirector](https://learn.microsoft.com/en-us/windows/win32/winprog64/file-system-redirector)
