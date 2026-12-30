# Installation and removal

## Choose the matching build

Use the XGshell 1.0.0 release ZIP on x86-64. Extract to a new folder and run `sha256sum -c SHA256SUMS` there before installing. Checksums verify integrity against the release manifest. Use the exact package from the included index. Do not mix target builds.

| System | Release folder | Format | Target notes |
| --- | --- | --- | --- |
| Mint 22.x | mint22 | deb | 22.3 userland target. Other minors unverified |
| Ubuntu 24.04 | ubuntu2404 | deb | Noble userland |
| Debian 13 | debian13 | deb | Trixie userland |
| Arch Linux | arch | pkg.tar.zst | Rolling snapshot only |
| CachyOS | cachyos | pkg.tar.zst | Rolling snapshot only |

None of these entries guarantees a desktop, audio device or network configuration. Check `cat /etc/os-release` and `uname -m`. Other distributions and architectures are outside this release.

## Native installation

Run the [role-specific commands](README.md#first-launch) from the matching folder. Install the server on the host that has the app and the client on the desktop. Both can coexist. Review the proposed transaction and cancel any unexpected removals or service changes. On rolling distributions perform any required full system update separately before starting. Avoid partial upgrades.

The package manager owns `/usr/bin/xgshell` and `/usr/libexec/xgshell-server` on their respective hosts. There is no XGshell daemon. The server needs Xvfb, Openbox, xauth and X libraries. The client needs Qt 6 platform plugins, OpenGL and OpenSSH. Both use compression, PulseAudio client and Opus libraries. Normal installs need no compiler. The packages leave application choice, host audio services, SSH policy, firewall and Tailscale to the administrator.

## SSH setup

If SSH already works, keep your configuration. Otherwise ask the server administrator before installing or exposing SSH. On APT systems `sudo apt install openssh-server` may generate host keys and immediately enable or start a service or socket. Proceed only with permission for these effects. On Arch-family machines `sudo pacman -S openssh` supplies client and server programs together. The same applies when pacman proposes OpenSSH for the client. Decide separately whether to start the server and enable it at boot.

```sh
# Inspect first. Use ssh on Debian-based systems and sshd on Arch-based systems.
systemctl status ssh.service ssh.socket
# Only with permission, on a Debian-based server
sudo systemctl start ssh.service
sudo systemctl enable ssh.service
# Only with permission, on an Arch-based server
sudo systemctl start sshd.service
sudo systemctl enable sshd.service
```

On the trusted server console, ask the administrator to read the relevant host fingerprint, for example `ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub`. On the client, connect with `ssh user@server` and compare the same key type and fingerprint before accepting. Stop on mismatch. With an existing Tailscale connection, use the reachable tailnet address or DNS name and ordinary OpenSSH. No Tailscale changes are required.

Prefer an existing approved public key. If a new one is needed, check both filenames are unused, choose a passphrase and never overwrite a key. Run on the client, substituting the account and host.

```sh
mkdir -p -m 700 ~/.ssh
test ! -e ~/.ssh/xgshell_ed25519 && test ! -e ~/.ssh/xgshell_ed25519.pub && ssh-keygen -t ed25519 -f ~/.ssh/xgshell_ed25519
ssh-add ~/.ssh/xgshell_ed25519
```

Use your desktop's SSH agent. If no agent is available, start one for this shell with `eval "$(ssh-agent -s)"` before `ssh-add`. Give only the .pub file to the server administrator or, if authorized, use `ssh-copy-id -i ~/.ssh/xgshell_ed25519.pub user@server` after trust verification. Never transmit the private key.

A dedicated entry in the client's ~/.ssh/config can select a nonstandard port and identity. Replace the example values. Omit the identity line if using another approved key.

```text
Host lab
    HostName server.example.org
    User alice
    Port 2222
    IdentityFile ~/.ssh/xgshell_ed25519
    IdentitiesOnly yes
```

Test with `ssh -o BatchMode=yes -o StrictHostKeyChecking=yes lab true` then `xgshell check lab`. The launcher restricts proxies, forwarding, multiplexing and local or remote commands. Keep other aliases intact. See [connection troubleshooting](TROUBLESHOOTING.md).

## Automated source fallback

Use the source tarball in the release ZIP. Extract it into an empty directory as your regular user. This route needs network access to the configured distribution repositories, sudo for package operations, Bash, standard Linux utilities and at least 3 GiB free in /tmp plus dependency space. Do not use a root shell. No Git checkout is needed.

```sh
# From the root of the extracted release ZIP
mkdir xgshell-build
tar -xzf source/xgshell-*.tar.gz -C xgshell-build --strip-components=1
cd xgshell-build
./install-client.sh
# On the application host instead
./install-server.sh
```

Each script displays the dependency plan, asks for confirmation, installs build/runtime dependencies, checks C++23, builds in a private directory and installs a native package. `--yes` explicitly approves those steps without a script prompt. Sudo authentication can still be required. This never grants SSH service approval. On Arch install OpenSSH separately first for the client. Use an already fully updated system. No installer enables SSH. If a step fails, review the last error, correct it and rerun. Dependency packages already installed remain installed. The script prints a private xgshell-packages directory under your home directory. Keep the resulting package for rollback. See [build instructions](DEVELOPMENT.md) for producing reusable artifacts.

## Update and rollback

1. Keep the working package pair and verify its hashes. Record versions with `xgshell --version` and `/usr/libexec/xgshell-server --version`. Use `type -a xgshell` and inspect `/usr/local/bin` and `/usr/local/libexec` for older copies. Check package ownership with `dpkg-query -S PATH` or `pacman -Qo PATH`. Back up unmanaged files and have their administrator move only confirmed manual copies out of the way. Never force an overwrite.
2. Arrange downtime for both hosts. All users must save work, close remote apps, quit monitors and end attached, detached and reconnecting sessions. Use `xgshell list` as each user and `ps -eo user,pid,comm` on both hosts. Wait for retained server sessions to expire. Prevent new launches during changes. Package guards are a best-effort process check on the local host. They cannot prove quiescence across namespaces, racing launches or hidden processes. If uncertain, postpone the change.
3. Install the new pair with the same commands. Prefer matched releases. Recheck versions, `xgshell check DEST`, first launch and sound. For rollback stop all activity again and install the saved matching pair. Use `sudo apt install --allow-downgrades ./EXACT-OLD-FILE.deb` or `sudo pacman -U ./EXACT-OLD-FILE.pkg.tar.zst` after reviewing dependency compatibility. Restore a matching system snapshot if the old ABI is no longer available. An installer version serial reflects build time, so use saved packages for rollback.

## Uninstall

Both native packages and the automated source installers (`./install-client.sh`, `./install-server.sh`) register XGshell with your distribution's package manager, so both use the same uninstall commands below. Remove only the role you want to uninstall; if both roles are installed on the same machine, removing one leaves the other intact.

### Uninstall the client

1. **Close all active XGshell sessions and monitors first.** The package removal guard refuses to uninstall while any `xgshell` session, detached worker, or `xgshell stats` monitor is running:

```sh
xgshell list
ps -eo user,pid,comm | grep -E 'xgshell|exe'
```

Make sure `xgshell list` prints `No responding sessions.` and close any open `xgshell stats` window.

2. **Remove the client package:**

```sh
# Linux Mint 22.3, Ubuntu 24.04, Debian 13
sudo apt remove xgshell-client

# Arch Linux, CachyOS
sudo pacman -R xgshell-client
```

3. **Verify removal and clear your shell's path cache:**

```sh
hash -r
test ! -e /usr/bin/xgshell && echo "Client removed"
type -a xgshell
```

### Uninstall the server

1. **Stop all remote XGshell sessions first.** Have all users close remote applications and wait for any retained `--reconnect` server sessions to expire, then verify no server processes remain:

```sh
ps -eo user,pid,comm | grep -E 'xgshell-server|exe'
```

2. **Remove the server package:**

```sh
# Linux Mint 22.3, Ubuntu 24.04, Debian 13
sudo apt remove xgshell-server

# Arch Linux, CachyOS
sudo pacman -R xgshell-server
```

3. **Verify removal:**

```sh
test ! -e /usr/libexec/xgshell-server && echo "Server removed"
```

### Optional cleanup after source-installer builds

If you installed via `./install-client.sh` or `./install-server.sh` and no longer need the saved rollback packages or extracted source directory, remove them from your home directory:

```sh
rm -rf ~/xgshell-packages.* ~/xgshell-build
```

### Removing an older manual installation (outside `apt` / `pacman`)

If you previously copied binaries manually (for example pre-1.0 builds), check all candidate paths and verify whether the package manager owns them before deleting anything:

```sh
# Client paths
type -a xgshell
ls -la /usr/bin/xgshell /usr/local/bin/xgshell ~/.local/bin/xgshell 2>&1
# Server paths
ls -la /usr/libexec/xgshell-server /usr/local/libexec/xgshell-server 2>&1
# Check package ownership (Debian/Ubuntu/Mint)
dpkg-query -S /usr/bin/xgshell /usr/local/bin/xgshell /usr/libexec/xgshell-server /usr/local/libexec/xgshell-server 2>&1
# Check package ownership (Arch/CachyOS)
pacman -Qo /usr/bin/xgshell /usr/local/bin/xgshell /usr/libexec/xgshell-server /usr/local/libexec/xgshell-server 2>&1
```

Remove **only** confirmed unmanaged manual copies (paths not owned by `xgshell-client` or `xgshell-server`), then run `hash -r`:

```sh
# Example: remove only whichever unmanaged paths appeared above
sudo rm -f /usr/local/bin/xgshell /usr/local/libexec/xgshell-server
# Only if unmanaged (not owned by apt/pacman):
sudo rm -f /usr/bin/xgshell /usr/libexec/xgshell-server
rm -f ~/.local/bin/xgshell
hash -r
```

### What stays intact

Uninstalling XGshell removes only XGshell-owned files. Your SSH keys and `~/.ssh/config`, separately installed SSH server service, host PulseAudio/PipeWire configuration, remote applications, exported CSV/JSONL measurements, and shared system libraries remain untouched. Avoid running blanket `apt autoremove` or orphan cleanup without reviewing what would be removed.
