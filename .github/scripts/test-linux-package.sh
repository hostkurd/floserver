#!/usr/bin/env bash
# The Linux package (D36.13) as a user gets it, run as an ordinary user
# (not root) with a home folder of its own:
#   .github/scripts/test-linux-package.sh <FloServer-<v>-linux-x64.tar.gz>
# install, flo on the PATH, the service running, flo update --check against
# the live list, install again over a running copy, an update from an older
# version (the previous version kept, older ones removed), --update keeping
# autostart off, then --uninstall (data kept) and --uninstall --purge.
set -euo pipefail
tarball=$(readlink -f "$1")
user=flotest
if ! id "$user" >/dev/null 2>&1; then
  sudo useradd -m -s /bin/bash "$user"
fi
home=$(getent passwd "$user" | cut -d: -f6)
sudo install -m 644 "$tarball" "$home/package.tar.gz"
sudo chown "$user:$user" "$home/package.tar.gz"

script=$(mktemp)
cat > "$script" <<'EOS'
set -euo pipefail
cd "$HOME"
fail() { echo "::error title=Linux package::$*"; exit 1; }
data=$HOME/.local/share/floserver
app=$data/app
mkdir unpacked && tar -xzf package.tar.gz -C unpacked
top=$(echo unpacked/floserver-*)
version=$(cat "$top/VERSION")
echo "Package: FloServer $version"

# 0. Data folders it must refuse (the home folder, a folder above it), and
#    --update with nothing installed.
for bad in "$HOME//" "$HOME/." "$HOME/x/.." "$(dirname "$HOME")" /; do
  if out=$(FLOSERVER_DATA_DIR="$bad" "$top/install.sh" 2>&1); then fail "installed into $bad"; fi
  grep -q "can't be" <<<"$out" || fail "$bad: $out"
done
if out=$("$top/install.sh" --update 2>&1); then fail "--update with nothing installed succeeded: $out"; fi
[ ! -e "$data" ] || fail "--update with nothing installed made $data"

# 1. A first install: shims, autostart, the service started.
out=$("$top/install.sh" 2>&1) || fail "install.sh failed: $out"
echo "$out"
grep -q "FloServer $version is installed." <<<"$out" || fail "no 'installed' line"
[ "$(readlink "$app/current")" = "$version" ] || fail "current isn't $version"
[ "$(readlink "$HOME/.local/bin/flo")" = "$app/current/bin/flo" ] || fail "~/.local/bin/flo isn't the current flo"
flo=$HOME/.local/bin/flo
[ "$("$flo" version)" = "FloServer $version" ] || fail "flo version"
"$flo" status || fail "the service isn't running after install"
[ -x "$data/shims/php" ] || fail "the shims weren't set up"
[ -f "$app/$version/LICENSE.txt" ] || fail "the licence wasn't installed"
"$flo" autostart | grep -q "starts when you log in" || fail "autostart isn't on"
# Named through current: what's written down survives an update.
grep -rq "$app/current/bin/floserverd" "$HOME/.config/systemd/user/floserver.service" "$HOME/.config/autostart/floserver.desktop" 2>/dev/null ||
  fail "autostart doesn't name $app/current/bin/floserverd"

# 2. The service's update check, through flo, against the live list.
out=$("$flo" update --check 2>&1) || fail "flo update --check failed: $out"
echo "$out"
grep -q "is the newest\|is available" <<<"$out" || fail "flo update --check said: $out"

# 3. The same version again, over the running copy: stopped, swapped, started.
pid_before=$("$flo" status --json | python3 -c 'import json,sys; print(json.load(sys.stdin)["pid"])')
out=$("$top/install.sh" 2>&1) || fail "installing again failed: $out"
grep -q "installed again" <<<"$out" || fail "no 'installed again' line: $out"
ls -A "$app" | grep -q '^\.' && fail "staging folders were left in $app: $(ls -A "$app")"
"$flo" status || fail "not running after installing again"
pid_after=$("$flo" status --json | python3 -c 'import json,sys; print(json.load(sys.stdin)["pid"])')
[ "$pid_before" != "$pid_after" ] || fail "the service wasn't restarted"

# 4. An update from an older version: it stays as the previous one, older
#    ones go, autostart stays off with --update.
"$flo" service stop
"$flo" autostart off
for old in 0.0.1 0.0.2; do
  mkdir -p "$app/$old/bin"
  printf '#!/bin/sh\ncase "$1" in status) exit 3 ;; *) exit 0 ;; esac\n' > "$app/$old/bin/flo"
  chmod 755 "$app/$old/bin/flo"
done
ln -sfn 0.0.2 "$app/current"
out=$("$top/install.sh" --update 2>&1) || fail "--update failed: $out"
echo "$out"
grep -q "updated: 0.0.2 -> $version" <<<"$out" || fail "no 'updated' line"
[ "$(readlink "$app/current")" = "$version" ] || fail "current isn't $version after the update"
[ -d "$app/0.0.2" ] || fail "the previous version wasn't kept"
[ ! -e "$app/0.0.1" ] || fail "an older version wasn't removed"
"$flo" autostart | grep -q "doesn't start at login" || fail "--update turned autostart back on"
if "$flo" status >/dev/null 2>&1; then fail "--update started a service that wasn't running"; fi
ls -A "$app" | grep -q '^\.' && fail "staging folders were left in $app: $(ls -A "$app")"
# The same version again keeps the previous one (0.0.2), not only itself.
"$top/install.sh" >/dev/null || fail "installing $version again failed"
[ -d "$app/0.0.2" ] || fail "installing the same version again removed the previous one"

# 5. Someone else's ~/.local/bin/flo is left alone.
rm "$HOME/.local/bin/flo" && echo '#!/bin/sh' > "$HOME/.local/bin/flo"
out=$("$top/install.sh" 2>&1) || fail "install over someone else's flo failed: $out"
grep -q "someone else's" <<<"$out" || fail "no note about someone else's flo"
[ ! -L "$HOME/.local/bin/flo" ] || fail "someone else's flo was replaced"
rm "$HOME/.local/bin/flo"
# An unwritable ~/.local/bin: a note, not a half-done install.
chmod 555 "$HOME/.local/bin"
out=$("$top/install.sh" 2>&1) || fail "an unwritable ~/.local/bin failed the install: $out"
grep -q "couldn't be made" <<<"$out" || fail "no note about ~/.local/bin/flo: $out"
chmod 755 "$HOME/.local/bin"
ln -s "$app/current/bin/flo" "$HOME/.local/bin/flo"

# 6. Removed, the data kept; then purged.
"$flo" service start
echo '{}' > "$data/keep-me.json"
out=$("$app/current/install.sh" --uninstall 2>&1) || fail "--uninstall failed: $out"
echo "$out"
[ ! -e "$app" ] || fail "the app folder is still there"
[ ! -L "$HOME/.local/bin/flo" ] || fail "~/.local/bin/flo is still there"
[ -f "$data/keep-me.json" ] || fail "--uninstall deleted the data"
[ ! -e "$data/shims/php" ] || fail "the shims are still there"
pgrep -u "$(id -u)" -x floserverd >/dev/null && fail "floserverd still runs"
"$top/install.sh" --no-autostart --no-shims >/dev/null || fail "installing again after --uninstall failed"
[ ! -e "$data/shims/php" ] || fail "--no-shims set up the shims"
# --purge deletes only a folder FloServer made.
mkdir -p "$HOME/not-floserver" && echo keep > "$HOME/not-floserver/file"
if FLOSERVER_DATA_DIR="$HOME/not-floserver" "$app/current/install.sh" --uninstall --purge >/dev/null 2>&1; then
  fail "--purge accepted a folder that isn't FloServer's"
fi
[ -f "$HOME/not-floserver/file" ] || fail "--purge deleted a folder that isn't FloServer's"
# A project's app/ folder, with FLOSERVER_DATA_DIR pointed at it by mistake,
# stays: only FloServer's own entries of app/ go.
mkdir -p "$HOME/site/app/Http" && echo '<?php' > "$HOME/site/app/Http/Kernel.php"
FLOSERVER_DATA_DIR="$HOME/site" "$app/current/install.sh" --uninstall >/dev/null 2>&1 || true
FLOSERVER_DATA_DIR="$HOME/site" "$app/current/install.sh" --uninstall --purge >/dev/null 2>&1 || true
[ -f "$HOME/site/app/Http/Kernel.php" ] || fail "--uninstall deleted a project's app folder"
"$app/current/install.sh" --uninstall --purge || fail "--uninstall --purge failed"

# A data folder reached through a link: what's written down is the real
# path, so a second run still knows ~/.local/bin/flo is its own.
ln -s "$HOME" "$HOME/homelink"
export XDG_DATA_HOME=$HOME/homelink/xdg
"$top/install.sh" --no-autostart --no-shims >/dev/null || fail "install through a linked folder failed"
out=$("$top/install.sh" 2>&1) || fail "installing again through a linked folder failed: $out"
grep -q "someone else's" <<<"$out" && fail "a linked data folder made ~/.local/bin/flo someone else's"
"$HOME/xdg/floserver/app/current/install.sh" --uninstall --purge >/dev/null || fail "uninstall through a linked folder failed"
[ ! -L "$HOME/.local/bin/flo" ] || fail "~/.local/bin/flo was left after uninstall through a linked folder"
[ ! -e "$HOME/xdg/floserver" ] || fail "--purge through a linked folder left the data"
unset XDG_DATA_HOME
[ ! -e "$data" ] || fail "--purge left the data folder"
echo "The Linux package installs, updates and removes cleanly."
EOS
chmod 755 "$script"
sudo -u "$user" -H env -i HOME="$home" PATH=/usr/local/bin:/usr/bin:/bin USER="$user" LANG=C.UTF-8 bash "$script"
