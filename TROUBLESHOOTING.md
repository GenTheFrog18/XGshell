# Troubleshooting

Start with `xgshell check DEST` on the client desktop. Use the same user, alias and environment that will launch the application.

| Observation | Next action |
| --- | --- |
| No host key, fingerprint mismatch or changed key | Stop. Verify the current fingerprint with the administrator over a trusted channel. Investigate any change before replacing only a confirmed obsolete entry. Follow [SSH setup](INSTALL.md#ssh-setup). |
| Login denied | Run `ssh-add -l` and check the correct account, agent and public key. Test `ssh -o BatchMode=yes -o StrictHostKeyChecking=yes DEST true`. |
| Alias rejected | Inspect `ssh -G DEST` locally. Use a direct dedicated alias with HostName, User, Port and IdentityFile. Avoid proxy, forwarding, multiplexing and command overrides. Keep unrelated entries. |
| Network or SSH timeout | Verify address resolution, port, service status and existing VPN reachability. Check with the network administrator. Ctrl+C cancels the check. |
| Server missing or probe unsupported | Run `/usr/libexec/xgshell-server --version` on the server. Check permissions and libraries with `ldd /usr/libexec/xgshell-server`. Reinstall the correct package. Keep shell startup output quiet for non-interactive SSH. |
| Protocol or codec mismatch | Check both version strings and install a matched pair. A successful version command alone cannot establish compatibility. |
| No Xvfb, Openbox or xauth | Repair the server package dependencies. Check `command -v Xvfb openbox xauth` on the server. |
| Launch fails after check | Confirm the executable with `command -v inkscape` on the server. Try xterm, then an explicit path. A slow app may need `--startup-timeout 90`. |
| Display, plugin or blank window | Launch as your desktop user. Check DISPLAY and WAYLAND_DISPLAY, the installed Qt platform plugins and graphics drivers. Test an X11 session and `xgshell --renderer=cpu DEST -- xterm`. Try `--size=1280x720` for size issues. |
| No sound | Enable playback explicitly. Inspect the session user's PulseAudio or PipeWire Pulse service on each end, volume, mute and app routing. With an existing pactl installation try `pactl info` as the same user. Missing socket detection is inconclusive on custom routes. Avoid changing the system-wide audio stack. |
| Stale or missing ID | Recheck the same user and XDG_RUNTIME_DIR, then run list and status. Wait for startup or shutdown. Do not delete runtime directories belonging to active sessions. |
| Package or build failure | Check OS and architecture, free space, package indexes and the [dependency lists](packaging/target.sh). On rolling systems finish the supported full update separately. Verify the distro g++ supports C++23 expected and byteswap. Avoid changing global compiler alternatives. |
| Upgrade blocked | Close clients, observers and retained workers on the affected host. Check all users and old manual copies as described in [installation](INSTALL.md). |

For a support report record the OS, version, role, check results and a minimal reproduction. Use `xgshell -v DEST -- xterm` only when needed. Review diagnostics locally. Remove account names, addresses, arguments, tokens, paths and personal data before sharing. Never send keys or private configuration. Follow [SECURITY.md](SECURITY.md) for sensitive reports.
