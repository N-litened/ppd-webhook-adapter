#!/bin/sh
# Installs ppd-webhook-adapter as a systemd service that starts with the system.
#
#     sudo ./install.sh [--name <service-name>]
#
# Run it from the build folder, where the program is. It copies the program to
# /usr/local/bin, makes the system user `ppd-webhook-adapter`, puts the example
# configuration at /etc/<service-name>/config.toml unless one is there, and
# installs and enables the unit; the state goes to /var/lib/<service-name>.
# It does not start the service: edit the configuration first.
#
# To run a second adapter on the machine, install it under another name:
# each name has its own configuration, state and unit.
set -eu

NAME=ppd-webhook-adapter
while [ $# -gt 0 ]; do
  case "$1" in
    --name) NAME=${2:?--name needs a value}; shift 2 ;;
    -h|--help) sed -n '2,14s/^# \{0,1\}//p' "$0"; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; exit 2 ;;
  esac
done

HERE=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
[ "$(id -u)" -eq 0 ] || { echo "Run this as root: sudo $0" >&2; exit 1; }
command -v systemctl >/dev/null || { echo "This system does not run systemd." >&2; exit 1; }
[ -x "$HERE/ppd-webhook-adapter" ] || {
  echo "ppd-webhook-adapter is not in $HERE: build first, and run the install.sh in the build folder." >&2
  exit 1
}

install -m 0755 "$HERE/ppd-webhook-adapter" /usr/local/bin/ppd-webhook-adapter
id -u ppd-webhook-adapter >/dev/null 2>&1 ||
  useradd --system --user-group --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin ppd-webhook-adapter

# The configuration holds the manager's password: root writes it, and only
# the service's user reads it.
install -d -m 0750 -o root -g ppd-webhook-adapter "/etc/$NAME"
NEW_CONFIG=
if [ ! -e "/etc/$NAME/config.toml" ]; then
  install -m 0640 -o root -g ppd-webhook-adapter "$HERE/ppd-webhook-adapter.example.toml" "/etc/$NAME/config.toml"
  NEW_CONFIG=1
fi

sed "s/@NAME@/$NAME/g" "$HERE/ppd-webhook-adapter.service" > "/etc/systemd/system/$NAME.service"
systemctl daemon-reload
systemctl enable "$NAME" >/dev/null 2>&1

echo "Installed the service $NAME."
[ -z "$NEW_CONFIG" ] || echo "Now edit /etc/$NAME/config.toml."
cat <<END
  Start it:     sudo systemctl start $NAME
  Stop it:      sudo systemctl stop $NAME
  Its state:    systemctl status $NAME
  Its log:      journalctl -u $NAME -f
  Remove it:    sudo $HERE/uninstall.sh$([ "$NAME" = ppd-webhook-adapter ] || echo " --name $NAME")
END
