#!/bin/sh
# FloServer for Linux (D36.13): installs, updates and removes FloServer for
# this user, without root.
#
#   ./install.sh                  install (or update to) the FloServer in this folder
#   ./install.sh --no-autostart   ...without starting it at login
#   ./install.sh --no-shims       ...without php, node, composer... in the terminal
#   ./install.sh --update         what `flo update` runs: keeps your autostart
#                                 and shims choices as they are
#   ./install.sh --uninstall      remove FloServer; your projects, databases and
#                                 settings stay in the data folder
#   ./install.sh --uninstall --purge   ...and delete the data folder too
#
# Where things go:
#   <data>/app/<version>/   this folder's bin/, install.sh, VERSION, LICENSE
#   <data>/app/current      a link to the version in use
#   ~/.local/bin/flo        a link to <data>/app/current/bin/flo
# <data> is FloServer's data folder: $XDG_DATA_HOME/floserver, or
# ~/.local/share/floserver (FLOSERVER_DATA_DIR, for tests, moves it).
#
# The previous version is kept, so a broken update can be undone by pointing
# <data>/app/current back at it; older ones are removed.

set -eu
umask 022

say() { printf '%s\n' "$*"; }
fail() { printf 'FloServer: %s\n' "$*" >&2; exit 1; }

mode=install
autostart=yes
shims=yes
purge=no
for arg in "$@"; do
    case "$arg" in
        --update) mode=update ;;
        --uninstall) mode=uninstall ;;
        --purge) purge=yes ;;
        --no-autostart) autostart=no ;;
        --no-shims) shims=no ;;
        -h|--help) sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) fail "unknown option: $arg (see ./install.sh --help)" ;;
    esac
done
if [ "$purge" = yes ] && [ "$mode" != uninstall ]; then
    fail "--purge goes with --uninstall"
fi

[ "$(uname -s)" = Linux ] || fail "this is FloServer for Linux"
if [ "$(id -u)" -eq 0 ]; then
    fail "install FloServer as your own user, not root: it lives in your home folder"
fi
case "${HOME:-}" in
    /*) ;;
    *) fail "HOME isn't set to a folder" ;;
esac

# The data folder, as FloServer finds it (core::data_dir): absolute paths only.
data=
case "${FLOSERVER_DATA_DIR:-}" in /*) data=$FLOSERVER_DATA_DIR ;; esac
if [ -z "$data" ]; then
    case "${XDG_DATA_HOME:-}" in
        /*) data=$XDG_DATA_HOME/floserver ;;
        *) data=$HOME/.local/share/floserver ;;
    esac
fi
data=${data%/}
case "$data" in
    ''|/|"$HOME"|"${HOME%/}") fail "FloServer's data folder can't be $data" ;;
esac
app=$data/app
bin_dir=$HOME/.local/bin
link=$bin_dir/flo

# Whether ~/.local/bin/flo is ours: a link into <data>/app.
link_is_ours() {
    [ -L "$link" ] || return 1
    case "$(readlink "$link")" in
        "$app"/*) return 0 ;;
        *) return 1 ;;
    esac
}

# A version folder's name: three numbers, nothing else.
is_version() {
    case "$1" in
        *[!0-9.]*|.*|*.|*..*) return 1 ;;
    esac
    [ "$(printf '%s' "$1" | tr -cd . | wc -c)" -eq 2 ]
}

current_version() {
    [ -L "$app/current" ] || return 0
    v=$(readlink "$app/current")
    if is_version "$v" && [ -x "$app/$v/bin/flo" ]; then
        printf '%s' "$v"
    fi
}

# systemd runs FloServer at login when autostart is on and the user has a
# systemd user manager (core/autostart.cpp).
systemd_unit_active() {
    command -v systemctl >/dev/null 2>&1 && systemctl --user is-active --quiet floserver.service 2>/dev/null
}

uninstall() {
    old=$(current_version)
    if [ -n "$old" ]; then
        flo=$app/$old/bin/flo
        "$flo" service stop >/dev/null 2>&1 || true
        "$flo" autostart off >/dev/null 2>&1 || true
        "$flo" shims remove || say "Note: the terminal shims couldn't all be removed."
        if [ "$purge" = yes ]; then
            # The certificate authority goes with its key in the data folder.
            "$flo" untrust || say "Note: FloServer's certificate authority couldn't be removed from every store."
        fi
    fi
    if link_is_ours; then
        rm -f -- "$link"
    fi
    rm -rf -- "$app"
    if [ "$purge" = yes ]; then
        rm -rf -- "$data"
        say "FloServer and its data folder ($data) are removed. Your project folders are untouched."
    else
        say "FloServer is removed. Your projects, databases and settings are still in $data;"
        say "installing FloServer again picks them up (./install.sh --uninstall --purge deletes them)."
    fi
}

if [ "$mode" = uninstall ]; then
    uninstall
    exit 0
fi

# What's being installed: this folder.
src=$(cd -- "$(dirname -- "$0")" && pwd -P)
[ -f "$src/VERSION" ] || fail "VERSION is missing next to install.sh"
version=$(tr -d ' \n\r' < "$src/VERSION")
is_version "$version" || fail "VERSION doesn't hold a FloServer version"
for program in flo floserverd floserver-shim; do
    [ -f "$src/bin/$program" ] || fail "bin/$program is missing next to install.sh"
done
[ "$(uname -m)" = x86_64 ] || fail "this FloServer is for 64-bit Intel and AMD (x86_64); this computer is $(uname -m)"
missing=$(ldd "$src/bin/flo" "$src/bin/floserverd" "$src/bin/floserver-shim" 2>/dev/null |
    sed -n 's/^[[:space:]]*\([^[:space:]]*\) => not found.*/\1/p' | sort -u | tr '\n' ' ')
if [ -n "$missing" ]; then
    fail "FloServer needs these libraries: ${missing% }. On Ubuntu and Debian: sudo apt install libcurl4 libssl3"
fi
if ! shown=$("$src/bin/flo" version 2>/dev/null) || [ "$shown" != "FloServer $version" ] ||
    [ "$("$src/bin/floserverd" --version 2>/dev/null)" != "floserverd $version" ]; then
    fail "this FloServer can't run here: it needs Ubuntu 22.04, Debian 12, Fedora 36 or newer (glibc 2.35)"
fi

old=$(current_version)
if [ "$src" = "$app/$version" ]; then
    fail "run the install.sh of a new FloServer, not the installed one's"
fi

# 1. The new version, copied beside the others while the old one still runs.
mkdir -p -- "$app"
staging=$app/.incoming-$version-$$
trap 'rm -rf -- "$staging"' EXIT
rm -rf -- "$staging"
mkdir -- "$staging"
cp -R -- "$src/bin" "$staging/bin"
cp -- "$src/install.sh" "$src/VERSION" "$staging/"
for extra in LICENSE README.md; do
    if [ -f "$src/$extra" ]; then cp -- "$src/$extra" "$staging/"; fi
done
chmod 755 "$staging/install.sh" "$staging/bin/flo" "$staging/bin/floserverd" "$staging/bin/floserver-shim"
[ "$("$staging/bin/flo" version 2>/dev/null)" = "FloServer $version" ] || fail "the copy in $staging doesn't run"

# 2. The running FloServer stops, so nothing runs from a folder that changes.
was_running=no
via_systemd=no
if [ -n "$old" ] && "$app/$old/bin/flo" status >/dev/null 2>&1; then
    was_running=yes
    if systemd_unit_active; then via_systemd=yes; fi
    if [ "$old" = "$version" ]; then say "Stopping FloServer to install it again..."; else say "Stopping FloServer $old..."; fi
    "$app/$old/bin/flo" service stop >/dev/null || fail "FloServer $old didn't stop, so nothing was changed"
fi

# 3. Into place, then <data>/app/current switched in one step (a rename).
if [ -e "$app/$version" ]; then
    aside=$app/.replaced-$version-$$
    mv -- "$app/$version" "$aside"
    mv -- "$staging" "$app/$version"
    rm -rf -- "$aside"
else
    mv -- "$staging" "$app/$version"
fi
trap - EXIT
ln -s -- "$version" "$app/.current-$$"
mv -T -- "$app/.current-$$" "$app/current"
flo=$app/current/bin/flo

# 4. flo on the PATH.
mkdir -p -- "$bin_dir"
if [ -e "$link" ] || [ -L "$link" ]; then
    if link_is_ours; then
        ln -sfn -- "$flo" "$link"
    else
        say "Note: $link is someone else's, so it was left alone. FloServer's flo is $flo."
    fi
else
    ln -s -- "$flo" "$link"
fi

# 5. Shims and autostart: set up on a first install; an update refreshes the
#    shims only where they're in use, and leaves autostart as it was.
if [ "$mode" = install ] && [ -z "$old" ]; then
    if [ "$shims" = yes ]; then "$flo" shims install || say "Note: the terminal shims weren't set up (flo shims install tries again)."; fi
    if [ "$autostart" = yes ]; then "$flo" autostart on || say "Note: FloServer won't start at login (flo autostart on tries again)."; fi
else
    if [ -d "$data/shims" ] && [ -n "$(ls -A "$data/shims" 2>/dev/null)" ]; then
        "$flo" shims install >/dev/null || say "Note: the terminal shims weren't refreshed (flo shims install tries again)."
    fi
    if [ "$mode" = install ] && [ "$autostart" = no ]; then "$flo" autostart off >/dev/null || true; fi
    if [ "$mode" = install ] && [ "$shims" = no ]; then "$flo" shims remove >/dev/null || true; fi
fi

# 6. Running again (a first install starts it).
if [ -z "$old" ] || [ "$was_running" = yes ]; then
    if [ "$via_systemd" = yes ] && systemctl --user start floserver.service 2>/dev/null; then
        :
    else
        "$flo" service start >/dev/null || say "Note: FloServer didn't start (flo service start tries again)."
    fi
fi

# 7. The previous version stays; older ones go.
for dir in "$app"/*; do
    name=${dir##*/}
    if is_version "$name" && [ "$name" != "$version" ] && [ "$name" != "$old" ] && [ ! -L "$dir" ]; then
        rm -rf -- "$dir"
    fi
done

if [ -z "$old" ]; then
    say "FloServer $version is installed."
elif [ "$old" = "$version" ]; then
    say "FloServer $version is installed again."
else
    say "FloServer is updated: $old -> $version."
fi
case ":${PATH:-}:" in
    *":$bin_dir:"*) ;;
    *) say "Open a new terminal (or log in again) to use flo: $bin_dir is added to the PATH at login." ;;
esac
if [ "$mode" = install ] && [ -z "$old" ]; then
    say "Next: flo add <folder> to serve a project, flo trust for HTTPS, flo help for the rest."
    say "To remove FloServer: $app/current/install.sh --uninstall"
fi
