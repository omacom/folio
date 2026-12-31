#!/bin/bash
set -euo pipefail

# Check the generated files in the build directory, including non-default prefixes.
name=org.freedesktop.impl.portal.desktop.folio
unit=$(sed -n 's/^SystemdService=//p' "$name.service")
grep -Fxq "Name=$name" "$name.service"
grep -Fxq "Exec=$1 chooser" "$name.service"
grep -Fxq "BusName=$name" "$unit"
grep -Fxq "ExecStart=$1 chooser" "$unit"
grep -Fxq 'Type=dbus' "$unit"
grep -Fxq 'PartOf=graphical-session.target' "$unit"
grep -Fxq 'After=graphical-session.target' "$unit"
