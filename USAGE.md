# Using XGshell

Use a terminal on your desktop. Replace DEST with a verified SSH alias, host or user@host. Put XGshell options before DEST and the server program and its arguments after the separator. Shell quoting happens locally. For an absolute executable path use the second form.

```sh
xgshell [options] DEST -- PROGRAM [ARG ...]
xgshell [options] --exec-path /absolute/path DEST -- [ARG ...]
xgshell check DEST
xgshell list
xgshell status SESSION_ID
xgshell attach SESSION_ID
xgshell stats
xgshell stats SESSION_ID [--once] [--jsonl] [--no-color]
xgshell --help
xgshell --version
/usr/libexec/xgshell-server --version
```

For example, `xgshell --exec-path /usr/bin/inkscape lab -- 'drawing one.svg'` opens a file on the server. The app must be installed there. Aliases named check and list remain usable, such as `xgshell check -- xterm`.

## Before launching

`check` uses a 12-second SSH budget, the normal destination checks and strict trust policy, public-key login and a fixed server probe. It checks environment variables and Qt plugin files without opening a window. It validates the server's protocol greeting with the client's selection logic and checks tool presence. It does not start the display, launch an app or prove that the actual desktop will work. The optional audio checks load libraries and try connecting to the standard user Pulse socket without opening any audio stream. Custom audio routes may be unavailable to this test.

Exit 0 means all required checks passed, 1 indicates a required failure or unknown result, and 2 signals invalid usage. WARN for optional sound alone permits graphics. If a check stops early, subsequent checks are untested. Old servers may still launch apps but lack the diagnostic probe.

## Options

| Option | Meaning |
| --- | --- |
| `--quality=lossless` | Default. Automatic lossless coding within negotiated limits. Intermediate frames may be skipped. Use `auto` or `video` to allow JPEG. `--video` selects video. |
| `--size=1280x720` | Set virtual display dimensions. Default follows the client display within negotiated bounds. Alias `--geometry`. |
| `--resize=auto` | Reflow by default. Use `stretch` or `zoom` to scale. Alias `--scale`. |
| `--renderer=auto` | Default selection. Alternatives `cpu` and `gpu`. |
| `--sound=off` | Default. Select `opus` (also `fast`) or `lossless` for application playback. Alias `--audio`. |
| `--mic` | Independently requests forwarding of local microphone audio, even with playback off. Only use with consent and a trusted server. |
| `--reconnect=off` | Default. Use 1–3600 seconds for automatic reconnection. Zero disables it. Aliases `--reconnect-timeout` and `--no-reconnect`. |
| `--startup-timeout SECONDS` | First image wait, normally 45 seconds. Use 1–86400 or choose `--wait-forever` instead. Other connection deadlines still apply. |
| `--detach` | Print the local session ID once ready and return to the shell. |
| `--no-tray` | Suppress the tray icon. |
| `--damage-overlay` | Highlight committed rectangles. Alias `--show-damage`. |
| `--hud` | Show the live corner display. |
| `--verbose` | Diagnostics. Aliases `-v` and `--debug`. `--app-output` requests remote program output. Both can include private data. |
| `--no-color` | Disable terminal color. Also honors NO_COLOR. |
| `-h`, `-V` | Help and version. |

Sound, mic, automatic reconnect, highlights, HUD and debug logging require explicit opt-in. Both users need working PulseAudio-compatible services for sound. Use `xgshell --sound=opus lab -- feishin` or `xgshell --sound=lossless lab -- feishin` after verifying the server executable. The virtual routing shares the server user's audio environment. Avoid sensitive streams and verify routing before use.

## Manage a session

```sh
xgshell --detach lab -- xterm
xgshell list
xgshell status SESSION_ID
xgshell attach SESSION_ID
```

Replace SESSION_ID with the 32 lowercase hex digits printed on launch or listed for the same user. List checks up to 256 registry entries and 32 candidate sockets within 1.2 seconds. A responding socket confirms a status reply. It does not guarantee the app responds to input. A limited scan returns 1. An empty registry is successful. A detached app can be attached once at a time. Close the app normally or interrupt its attached terminal with Ctrl+C to stop. Save work first.

Ctrl+Alt+M opens the window menu, Ctrl+Shift+F5 requests a refresh and Ctrl+Alt+D toggles the HUD. Run `xgshell stats` for the graphical monitor. Select a session, reset the measurement, pause plots or export up to 300 samples as CSV. Show damage sets the selected worker's overlay until changed. Closing the monitor leaves the application running. Older workers may only support reading counters.

```sh
xgshell stats SESSION_ID --once
xgshell stats SESSION_ID --jsonl > session.jsonl
```

Ctrl+C in the statistics terminal ends observation only. See [measurement definitions](docs/performance.md).
