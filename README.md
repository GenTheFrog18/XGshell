# XGshell

XGshell runs an X11 application on a remote Linux computer and displays its windows on your Linux desktop over SSH.

**M8 release candidate for internal testing.** Physical deployment and independent onboarding are pending. See [installation and target support](INSTALL.md) and [release notes](RELEASE-NOTES.md). Use the package index supplied in the release ZIP for exact filenames. No public package repository is required.

## First launch

1. The **server** runs your application. The **client** is your desktop. On each computer, extract the release ZIP, verify its checksums and enter the folder matching its OS. Use only one release at a time. Close old sessions and check for manual installations before upgrading.
2. Install the role for that computer. On Linux Mint 22.3, Ubuntu 24.04 and Debian 13 use the corresponding APT package.

```sh
# Server
sudo apt install --no-install-recommends ./xgshell-server_*.deb
# Client
sudo apt install --no-install-recommends ./xgshell-client_*.deb
```

On Arch or CachyOS, use the corresponding rolling-release package on an up-to-date system. The client requires OpenSSH, which also provides the SSH server executable on this family.

```sh
# Server
sudo pacman -U ./xgshell-server-*.pkg.tar.zst
# Client
sudo pacman -U ./xgshell-client-*.pkg.tar.zst
```

3. Use an existing SSH account on the server. If needed, follow [SSH setup](INSTALL.md#ssh-setup) first. Verify the host fingerprint through a trusted channel. From a terminal on the client desktop, replace `user@server` with your account and host or SSH alias.

```sh
ssh -o BatchMode=yes -o StrictHostKeyChecking=yes user@server true
xgshell check user@server
xgshell user@server -- xterm
```

Install the optional test application on the server first with `sudo apt install xterm` or `sudo pacman -S xterm`. Run XGshell as your ordinary user. Close the remote window or press Ctrl+C in the launching terminal to stop. For another installed application, use its server executable name.

```sh
xgshell user@server -- inkscape
xgshell --sound=opus user@server -- feishin
xgshell --size=1280x720 user@server -- inkscape
```

Graphics default to lossless. Sound, microphone forwarding and automatic reconnect start off. For a running session, open a second terminal on the client and run `xgshell list` or open the graphical monitor with `xgshell stats`.

- [Install from source, update, roll back or uninstall](INSTALL.md)
- [Commands, controls, audio and session monitoring](USAGE.md)
- [Troubleshooting](TROUBLESHOOTING.md) and [security policy](SECURITY.md)
- [Development](DEVELOPMENT.md), [architecture](ARCHITECTURE.md) and [measurement evidence](BENCHMARKS.md)
