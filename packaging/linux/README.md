# FloServer for Linux

FloServer runs your PHP, Node, Bun, Deno and Python projects on this computer,
with nginx or Apache, MariaDB, MySQL or PostgreSQL, Valkey (Redis) and Mailpit.
Everything installs for your user: no root, nothing outside your home folder.

## Install

```sh
tar -xzf FloServer-<version>-linux-x64.tar.gz
cd floserver-<version>
./install.sh
```

This puts FloServer in `~/.local/share/floserver/app`, `flo` in
`~/.local/bin`, sets up php, node, composer and the rest in your terminal
(`flo shims`), starts FloServer at login (`flo autostart`) and starts it now.
`./install.sh --no-autostart` or `--no-shims` leaves those out.

FloServer needs Ubuntu 22.04, Debian 12, Fedora 36 or a newer 64-bit Intel or
AMD Linux, with libcurl and OpenSSL 3 (`sudo apt install libcurl4 libssl3` on
Ubuntu and Debian, if the installer asks for them).

## Next

```sh
flo add ~/code/my-site    # serve a project
flo trust                 # HTTPS your browsers trust
flo help                  # everything else
```

## Update

```sh
flo update
```

checks the signed runtime list on cdn.floserver.org, downloads the newer
FloServer, checks its SHA-256 and installs it. The previous version is kept
in `~/.local/share/floserver/app`.

## Remove

```sh
~/.local/share/floserver/app/current/install.sh --uninstall
```

Your projects, databases and settings stay in `~/.local/share/floserver`
(add `--purge` to delete them too). Your project folders are never touched.
