#!/bin/sh
# Stops and removes the service install.sh installed.
#
#     sudo ./uninstall.sh [--name <service-name>] [--purge]
#
# The configuration in /etc/<service-name> and the state in
# /var/lib/<service-name> stay, so installing again goes on where this one
# stopped; --purge removes them too. The program and its user are removed with
# the last service that uses them.
set -eu

NAME=ppd-webhook-adapter
PURGE=
while [ $# -gt 0 ]; do
  case "$1" in
    --name) NAME=${2:?--name needs a value}; shift 2 ;;
    --purge) PURGE=1; shift ;;
    -h|--help) sed -n '2,10s/^# \{0,1\}//p' "$0"; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; exit 2 ;;
  esac
done

[ "$(id -u)" -eq 0 ] || { echo "Run this as root: sudo $0" >&2; exit 1; }
UNIT="/etc/systemd/system/$NAME.service"
# Only a unit install.sh wrote is removed: a name is not enough to be sure.
if [ -e "$UNIT" ] && ! grep -q '^ExecStart=/usr/local/bin/ppd-webhook-adapter ' "$UNIT"; then
  echo "$UNIT is not a ppd-webhook-adapter service." >&2
  exit 1
fi

if [ -e "$UNIT" ]; then
  systemctl disable --now "$NAME" >/dev/null 2>&1 || true
  rm -f "$UNIT"
  systemctl daemon-reload
  echo "Removed the service $NAME."
else
  echo "There is no service $NAME."
fi

if [ -n "$PURGE" ]; then
  rm -rf "/etc/$NAME" "/var/lib/$NAME"
  echo "Removed its configuration and state."
else
  echo "Its configuration is still in /etc/$NAME and its state in /var/lib/$NAME."
fi

if ! grep -lqs '^ExecStart=/usr/local/bin/ppd-webhook-adapter ' /etc/systemd/system/*.service; then
  rm -f /usr/local/bin/ppd-webhook-adapter
  if [ -n "$PURGE" ] && id -u ppd-webhook-adapter >/dev/null 2>&1; then
    userdel ppd-webhook-adapter >/dev/null 2>&1 || true
  fi
fi
