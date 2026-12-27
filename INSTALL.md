# Installation and removal

## Choose the matching build

Use the M8 internal release ZIP on x86-64. Extract to a new folder and run `sha256sum -c SHA256SUMS` there before installing. Obtain the ZIP and checksum from the owner through a trusted channel. Checksums alone do not authenticate the author. Use the exact package from the included index. Do not mix target builds.

| System | Release folder | Format | Qualification boundary |
| --- | --- | --- | --- |
| Mint 22.x | mint22 | deb | 22.3 userland target, physical 22.3 pending. Other minors unverified |
| Ubuntu 24.04 | ubuntu2404 | deb | Noble userland |
| Debian 13 | debian13 | deb | Trixie userland |
| Arch Linux | arch | pkg.tar.zst | Rolling snapshot only |
| CachyOS | cachyos | pkg.tar.zst | Rolling snapshot only, physical client pending |

See the accompanying test report for actual results. None of these entries guarantees a desktop, audio device or network configuration. Check `cat /etc/os-release` and `uname -m`. Other distributions and architectures are outside this candidate.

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

## Update, rollback and removal

1. Keep the working package pair and verify its hashes. Record versions with `xgshell --version` and `/usr/libexec/xgshell-server --version`. Use `type -a xgshell` and inspect /usr/local/bin and /usr/local/libexec for older copies. Check package ownership with `dpkg-query -S PATH` or `pacman -Qo PATH`. Back up unmanaged files and have their administrator move only confirmed manual copies out of the way. Never force an overwrite.
2. Arrange downtime for both hosts. All users must save work, close remote apps, quit monitors and end attached, detached and reconnecting sessions. Use `xgshell list` as each user and `ps -eo user,pid,comm` on both hosts. Wait for retained server sessions to expire. Prevent new launches during changes. Package guards are a best-effort process check on the local host. They cannot prove quiescence across namespaces, racing launches or hidden processes. If uncertain, postpone the change.
3. Install the new pair with the same commands. Prefer matched releases. Recheck versions, `xgshell check DEST`, first launch and sound. For rollback stop all activity again and install the saved matching pair. Use `sudo apt install --allow-downgrades ./EXACT-OLD-FILE.deb` or `sudo pacman -U ./EXACT-OLD-FILE.pkg.tar.zst` after reviewing dependency compatibility. Restore a matching system snapshot if the old ABI is no longer available. An installer version serial reflects build time, so use saved packages for rollback.
4. To remove either installation method after quiescing, use the matching command. Remove only the role you intend to uninstall.

```sh
sudo apt remove xgshell-client
sudo apt remove xgshell-server
# Arch or CachyOS
sudo pacman -R xgshell-client
sudo pacman -R xgshell-server
```

Check the role binary is gone and the other role still works if installed. SSH credentials, shared dependencies, applications and exported measurements should remain. Avoid blanket cleanup or autoremove. Review package-manager changes independently, including any SSH service installed separately.
