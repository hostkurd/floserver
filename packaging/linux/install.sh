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
#   <data>/app/<version>/   this folder's bin/, install.sh, VERSION, LICENSE.txt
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
# What it really is (links, //, . and .. resolved), so the checks compare
# like with like: never /, the home folder or a folder above it. An install
# makes it first, so it's always the resolved path that's written down.
given=$data
data=$(printf '%s\n' "$data" | sed 's#//*#/#g; s#/$##')
case "$data" in
    ''|*/..|*/../*|*/.|*/./*) fail "FloServer's data folder can't be $given" ;;
esac
home_real=$(CDPATH='' cd -P -- "$HOME" 2>/dev/null && pwd -P) || home_real=$HOME
case "$home_real/" in
    "$data"/*) fail "FloServer's data folder can't be $given: it holds your home folder" ;;
esac
if [ "$mode" = install ]; then
    mkdir -p -- "$data" || fail "can't make the data folder $given"
fi
if [ -d "$data" ]; then
    data=$(CDPATH='' cd -P -- "$data" && pwd -P) || fail "can't open the data folder $given"
fi
case "$data" in
    ''|/) fail "FloServer's data folder can't be $given" ;;
esac
case "$home_real/" in
    "$data"/*) fail "FloServer's data folder can't be $given: it holds your home folder" ;;
esac
app=$data/app
given_app=$(printf '%s\n' "$given" | sed 's#//*#/#g; s#/$##')/app
bin_dir=$HOME/.local/bin
link=$bin_dir/flo

# Whether ~/.local/bin/flo is ours: a link into <data>/app.
link_is_ours() {
    [ -L "$link" ] || return 1
    case "$(readlink "$link")" in
        "$app"/*|"$given_app"/*) return 0 ;;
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

# Only a folder FloServer made is deleted by --purge: the package's current
# link, or the runtime list's state the service keeps.
is_floserver_data() {
    [ -L "$app/current" ] || [ -f "$data/state/manifest-state.json" ] || [ -f "$data/state/manifest.json" ]
}

# Only FloServer's own entries of <data>/app go (a project's app/ folder,
# with FLOSERVER_DATA_DIR pointed at it by mistake, stays).
remove_app_folder() {
    [ -d "$app" ] || return 0
    for dir in "$app"/* "$app"/.incoming-* "$app"/.replaced-* "$app"/.current-* "$app"/.unpacked-*; do
        [ -e "$dir" ] || [ -L "$dir" ] || continue
        name=${dir##*/}
        case "$name" in
            current) [ -L "$dir" ] && rm -f -- "$dir" ;;
            .incoming-*|.replaced-*|.current-*|.unpacked-*) rm -rf -- "$dir" ;;
            *) if is_version "$name" && [ -f "$dir/bin/flo" ] && [ ! -L "$dir" ]; then rm -rf -- "$dir"; fi ;;
        esac
    done
    rmdir -- "$app" 2>/dev/null || say "Note: $app has files FloServer didn't put there, so it was left."
}

uninstall() {
    old=$(current_version)
    if [ -z "$old" ]; then
        # No readable current link: any installed version's flo still turns
        # off what it set up.
        for dir in "$app"/*; do
            name=${dir##*/}
            if is_version "$name" && [ -x "$dir/bin/flo" ]; then old=$name; fi
        done
    fi
    purge_ok=no
    if [ "$purge" = yes ] && is_floserver_data; then purge_ok=yes; fi
    if [ "$purge" = yes ] && [ "$purge_ok" = no ] && [ -e "$data" ]; then
        fail "$data doesn't look like FloServer's data folder, so --purge leaves it alone"
    fi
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
    remove_app_folder
    if [ "$purge_ok" = yes ]; then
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
src=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd -P)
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
if [ "$mode" = update ] && [ -z "$old" ]; then
    # flo update runs this for an installed FloServer: none here means the
    # data folder isn't the one it was installed in (XDG_DATA_HOME changed).
    fail "there's no FloServer installed in $app to update"
fi

# Whatever happens from here, FloServer isn't left half-done: an
# interruption or a failure removes the copy being made and, when the old
# version was stopped but not yet replaced, starts it again.
staging=$app/.incoming-$version-$$
aside=
stopped=no
switched=no
restarted=no
finish() {
    code=$?
    trap - EXIT INT TERM HUP
    rm -rf -- "$staging"
    if [ -n "$aside" ] && [ -e "$aside" ]; then
        if [ ! -e "$app/$version" ]; then mv -- "$aside" "$app/$version"; else rm -rf -- "$aside"; fi
    fi
    if [ "$stopped" = yes ] && [ "$restarted" = no ]; then
        if [ "$switched" = yes ]; then
            "$app/current/bin/flo" service start >/dev/null 2>&1 || true
        else
            "$app/$old/bin/flo" service start >/dev/null 2>&1 || true
        fi
    fi
    exit "$code"
}
trap finish EXIT
trap 'exit 130' INT TERM HUP

# 1. The new version, copied beside the others while the old one still runs.
mkdir -p -- "$app"
rm -rf -- "$staging"
mkdir -- "$staging"
cp -R -- "$src/bin" "$staging/bin"
cp -- "$src/install.sh" "$src/VERSION" "$staging/"
for extra in LICENSE.txt README.md; do
    if [ -f "$src/$extra" ]; then cp -- "$src/$extra" "$staging/"; fi
done
chmod 755 "$staging/install.sh" "$staging/bin/flo" "$staging/bin/floserverd" "$staging/bin/floserver-shim"
if [ "$("$staging/bin/flo" version 2>/dev/null)" != "FloServer $version" ] ||
    [ "$("$staging/bin/floserverd" --version 2>/dev/null)" != "floserverd $version" ]; then
    fail "the copy in $staging doesn't run"
fi

# 2. The running FloServer stops, so nothing runs from a folder that changes.
was_running=no
via_systemd=no
if [ -n "$old" ] && "$app/$old/bin/flo" status >/dev/null 2>&1; then
    was_running=yes
    if systemd_unit_active; then via_systemd=yes; fi
    if [ "$old" = "$version" ]; then say "Stopping FloServer to install it again..."; else say "Stopping FloServer $old..."; fi
    stopped=yes  # before it's asked: an interruption during the stop starts it again
    "$app/$old/bin/flo" service stop >/dev/null || fail "FloServer $old didn't stop, so nothing was changed"
fi

# 3. Into place, then <data>/app/current switched in one step (a rename).
#    Not interrupted half-way.
trap '' INT TERM HUP
if [ -e "$app/$version" ]; then
    aside=$app/.replaced-$version-$$
    mv -- "$app/$version" "$aside"
fi
mv -- "$staging" "$app/$version"
ln -s -- "$version" "$app/.current-$$"
mv -T -- "$app/.current-$$" "$app/current"
switched=yes
if [ -n "$aside" ]; then rm -rf -- "$aside"; fi
aside=
trap 'exit 130' INT TERM HUP
flo=$app/current/bin/flo

# 4. flo on the PATH.
if [ -e "$link" ] || [ -L "$link" ]; then
    if link_is_ours; then
        ln -sfn -- "$flo" "$link" || say "Note: $link couldn't be updated. FloServer's flo is $flo."
    else
        say "Note: $link is someone else's, so it was left alone. FloServer's flo is $flo."
    fi
elif ! { mkdir -p -- "$bin_dir" && ln -s -- "$flo" "$link"; }; then
    say "Note: $link couldn't be made. FloServer's flo is $flo."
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
restarted=yes

# 7. The previous version stays (installing the same version again: the
#    newest other one); older ones go, and copies an interrupted run left.
keep=$old
if [ "$keep" = "$version" ] || [ -z "$keep" ]; then
    keep=$(for dir in "$app"/*; do
        name=${dir##*/}
        if is_version "$name" && [ "$name" != "$version" ] && [ ! -L "$dir" ]; then printf '%s\n' "$name"; fi
    done | sort -t. -k1,1n -k2,2n -k3,3n | tail -n 1)
fi
for dir in "$app"/* "$app"/.incoming-* "$app"/.replaced-* "$app"/.current-* "$app"/.unpacked-*; do
    [ -e "$dir" ] || [ -L "$dir" ] || continue
    name=${dir##*/}
    case "$name" in
        .incoming-*|.replaced-*|.current-*) rm -rf -- "$dir" ;;
        .unpacked-*) if [ "$dir" != "$src" ]; then rm -rf -- "$dir"; fi ;;
        *) if is_version "$name" && [ "$name" != "$version" ] && [ "$name" != "$keep" ] && [ ! -L "$dir" ]; then
               rm -rf -- "$dir"
           fi ;;
    esac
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
