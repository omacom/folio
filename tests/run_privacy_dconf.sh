#!/bin/bash
set -euo pipefail

# Both the dconf client and the service activated by this private bus must
# see the same fresh config root. Nothing can inherit the desktop bus.
umask 077
home=$(mktemp -d "${TMPDIR:-/tmp}/folio-dconf.XXXXXXXX")
trap 'rm -rf -- "$home"' EXIT
mkdir "$home"/{config,cache,data,state,runtime,tmp}
printf 'user-db:folio_private\n' > "$home/alternate-profile"
shadow="$home/shadow/glib-2.0/schemas"
mkdir -p "$shadow"
printf '%s\n' '<schemalist>' \
    '<schema id="org.gnome.desktop.privacy" path="/org/folio/test/privacy/">' \
    '<key name="remember-recent-files" type="b"><default>true</default></key>' \
    '</schema></schemalist>' > "$shadow/privacy.gschema.xml"
glib-compile-schemas --strict "$shadow"
env -i PATH="$PATH" LANG=C.UTF-8 HOME="$home" TMPDIR="$home/tmp" \
    XDG_CONFIG_HOME="$home/config" XDG_CACHE_HOME="$home/cache" XDG_DATA_HOME="$home/data" \
    XDG_STATE_HOME="$home/state" XDG_RUNTIME_DIR="$home/runtime" FOLIO_TEST_DCONF_HOME="$home" \
    DBUS_SYSTEM_BUS_ADDRESS="unix:path=$home/no-system-bus" GSETTINGS_BACKEND=dconf \
    GIO_USE_VFS=local QT_QPA_PLATFORM=offscreen \
    "$2" -- bash -eu -c '
        status=0
        "$1" clearRecentsAndStopRecording || status=1

        # Both clients share the same synthetic home and bus, but the
        # override selects a different database from the desktop client.
        gsettings set org.gnome.desktop.privacy remember-recent-files true
        DCONF_PROFILE="$HOME/alternate-profile" "$1" clearRecentsAndStopRecording || status=1
        [[ $(gsettings get org.gnome.desktop.privacy remember-recent-files) == true ]]

        GSETTINGS_SCHEMA_DIR="$HOME/shadow/glib-2.0/schemas" "$1" clearRecentsAndStopRecording || status=1
        [[ $(gsettings get org.gnome.desktop.privacy remember-recent-files) == true ]]

        # An earlier XDG data directory can also shadow the system schema.
        XDG_DATA_DIRS="$HOME/shadow:/usr/local/share:/usr/share" FOLIO_TEST_XDG_SCHEMA_SHADOW=1 \
            "$1" clearRecentsAndStopRecording || status=1
        if [[ $(gsettings get org.gnome.desktop.privacy remember-recent-files) != false ]]; then
            printf "The canonical desktop policy was not stopped by the XDG shadow case.\n" >&2
            status=1
        fi
        exit "$status"
    ' bash "$1"
