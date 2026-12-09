#!/bin/sh
# Installs the server as a systemd service. Run it from the build directory on the machine with the radio:
#     sh ../deploy/install.sh        (uses sudo to copy files and call systemctl)
set -e
here=$(dirname "$0")
[ -x ./openspyserver ] || { echo "run this from the build directory, after building"; exit 1; }
sudo install -d /opt/openspyserver
sudo install -m 755 ./openspyserver ./oss-cli /opt/openspyserver/
sudo install -m 644 "$here/openspyserver.service" /etc/systemd/system/openspyserver.service
sudo systemctl daemon-reload
sudo systemctl enable openspyserver
sudo systemctl restart openspyserver
sleep 1
systemctl --no-pager --lines=5 status openspyserver
