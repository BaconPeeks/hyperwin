Always clean up scratch files and temporary files after running your code to avoid clutter and wasting storage space. This practice helps maintain an organized workspace and ensures that your system runs efficiently.


# T3 Code device commands

- `agent-device` is not guaranteed to be on `PATH`. Always give and run the full executable path returned by `device_open`.
- To release a device owned by another T3 Code session, use that owning session's bound `agent-device` executable path; do not use a bare `agent-device` command.
- Use `<full-agent-device-path> session list` to identify active device sessions. Use the owning session's full path with `close` to end that session and release its device claim; omit `--shutdown` to leave the device powered on.

## Windows guest interaction

- Do things in Windows with the command line, not by driving the phone screen. A command is exact, repeatable and gives output and an exit code. Taps and screenshots depend on layout, focus and timing.
- Use the command bridge to launch programs, open URLs, read files and logs, change settings, install things and shut Windows down.
- Use `agent-device` only for what has no command: HyperWin's own Android screens, screenshots, and a tap in the guest display that nothing else can do.

### The command bridge

Debug builds of the app take commands over ADB and pass them to the guest agent (`GuestAgent.kt`, `guest/agent/hwagent.c`). The app and Windows must both be running. Replace `<serial>` with the device from `adb devices`, or leave out `-s <serial>` when there is only one.

```sh
adb -s <serial> logcat -c
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "ipconfig /all"'
adb -s <serial> logcat -d -s HyperWinAgent
```

The result is in the log, not in the output of `am`. `Broadcast completed` only means the phone delivered the request.

```text
command 7: ipconfig /all
out| Windows IP Configuration
exit 0 (command 7)
```

- Wait for the `exit` line of your command before reading the result. A long command has not finished just because output stopped.
- Blank lines are left out of the output.

There are two modes:

| Mode | Runs as | Output | Use for |
| --- | --- | --- | --- |
| default | the agent service (`SYSTEM`), hidden, in `C:\HyperWin` | captured in the log | queries, files, registry, drivers, shutdown |
| `--ez desktop true` | the signed-in user, on the visible desktop | none; `exit` only says whether it started | apps, games, URLs, anything with a window or that sends input |

To get output from a desktop command, redirect it to a file and read the file with a second, default-mode command.

The command is started directly, without a shell. Wrap built-ins (`dir`, `type`, `copy`, `echo`, `start`), pipes and redirects in `cmd /c`.

### Examples

```sh
# List a folder
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "cmd /c dir C:\HyperWin"'

# Read a text log
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "cmd /c type C:\HyperWin\agent.log"'

# Find a process
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "cmd /c tasklist | findstr /i notepad"'

# Open a program, then close it
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "notepad.exe" --ez desktop true'
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "taskkill /im notepad.exe"'

# Open a URL
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "cmd /c start https://example.com" --ez desktop true'

# A path with spaces (note the different outer quotes)
adb -s <serial> shell "am broadcast -a dev.hyperwin.app.EXEC --es cmd '\"C:\Program Files\App Folder\app.exe\" --flag' --ez desktop true"

# Shut Windows down cleanly
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "shutdown /s /t 0"'
```

Shut Windows down cleanly before installing an APK. Do not force-stop the app while Windows is running.

To start Windows from ADB:

```sh
adb -s <serial> shell am start -n dev.hyperwin.app/.MainActivity --ez windows true
```

### Quoting

The command passes through your shell, then the phone's shell, then Windows. The usual form is single quotes outside for your shell, double quotes inside for the phone's shell. Single backslashes in Windows paths survive it.

For PowerShell with `$`, quotes or several lines, encode the script so no shell touches it:

```sh
ps='Get-Process | Sort-Object CPU -Descending | Select-Object -First 5 Name, CPU'
enc=$(printf '%s' "$ps" | iconv -t UTF-16LE | base64 | tr -d '\n')
adb -s <serial> shell "am broadcast -a dev.hyperwin.app.EXEC --es cmd 'powershell -NoProfile -EncodedCommand $enc'"
```

For anything longer, write a script file and push it.

### Sending files

`PUSH` copies a file from the phone into Windows. The log says `file written` or `file write failed`.

```sh
adb -s <serial> push script.ps1 /data/local/tmp/script.ps1
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.PUSH --es src /data/local/tmp/script.ps1 --es dst "C:\HyperWin\script.ps1"'
adb -s <serial> logcat -d -s HyperWinAgent
adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "powershell -NoProfile -ExecutionPolicy Bypass -File C:\HyperWin\script.ps1"'
```

Remove scripts you pushed once you are done.

## Windows guest text input

- Enter text and commands through the command bridge above. Do not use `agent-device type`, Android IME, or `adb shell input text`; those target the phone keyboard and can put text in the wrong place.
- First check whether typing is needed at all. Pass arguments on the command line, open the file or URL directly, or write the file or registry value instead of typing into a window.
- To save text, write it to a file from a script. Do not type it into an editor.
- When a window really needs key presses, send them from Windows itself, in desktop mode. Push a script such as `keys.ps1`:

  ```powershell
  Add-Type -AssemblyName System.Windows.Forms
  Start-Sleep -Milliseconds 500
  [System.Windows.Forms.SendKeys]::SendWait('hello{ENTER}')   # also {DOWN}, {ESC}, %{F4} (Alt+F4)
  ```

  ```sh
  adb -s <serial> shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "powershell -WindowStyle Hidden -NoProfile -ExecutionPolicy Bypass -File C:\HyperWin\keys.ps1" --ez desktop true'
  ```

- Keys go to whichever window has focus. Check the result, because delivery is not guaranteed: some games read input in a way `SendKeys` does not reach, and a window running as administrator ignores it.
- For relative mouse movement, debug builds also take `am broadcast -a dev.hyperwin.app.MOUSE --ei dx 10 --ei dy 0` (also `buttons`, `wheel`, `n` repeats).
