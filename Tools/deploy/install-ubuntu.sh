#!/usr/bin/env bash
# Installs the CK Collab server on Ubuntu 24.04. Run from the copied Tools folder:
#     sudo bash deploy/install-ubuntu.sh <public-ip-or-domain> [port]
set -euo pipefail

if [[ $EUID -ne 0 ]]; then echo "run with sudo" >&2; exit 1; fi
if [[ $# -lt 1 ]]; then echo "usage: $0 <public-ip-or-domain> [port]" >&2; exit 1; fi
NAME="$1"
PORT="${2:-8765}"
SRC="$(cd "$(dirname "$0")/.." && pwd)"
APP=/opt/ckcollab
DATA=/var/lib/ckcollab

apt-get update
apt-get install -y python3-venv

id ckcollab >/dev/null 2>&1 || useradd --system --home-dir "$DATA" --shell /usr/sbin/nologin ckcollab
install -d "$APP" "$APP/ckcollab"
install -m 644 "$SRC"/ckcollab/*.py "$APP/ckcollab/"
install -m 644 "$SRC/collab_server.py" "$SRC/requirements.txt" "$APP/"
python3 -m venv "$APP/venv"
"$APP/venv/bin/pip" install --disable-pip-version-check -r "$APP/requirements.txt"
install -d -o ckcollab -g ckcollab -m 750 "$DATA"

cat > /etc/systemd/system/ckcollab.service <<UNIT
[Unit]
Description=CK Collaborative Mapping server
After=network-online.target
Wants=network-online.target

[Service]
User=ckcollab
Environment=CKCOLLAB_HOME=$DATA
ExecStart=$APP/venv/bin/python $APP/collab_server.py --data $DATA run --host 0.0.0.0 --port $PORT --san $NAME
Restart=on-failure
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true
ReadWritePaths=$DATA
MemoryMax=1G

[Install]
WantedBy=multi-user.target
UNIT

# admin wrapper: sudo ckcollab add-user NAME "ssh-ed25519 AAAA..."
cat > /usr/local/bin/ckcollab <<WRAP
#!/bin/sh
exec runuser -u ckcollab -- env CKCOLLAB_HOME=$DATA $APP/venv/bin/python $APP/collab_server.py --data $DATA "\$@"
WRAP
chmod 755 /usr/local/bin/ckcollab

systemctl daemon-reload
systemctl enable ckcollab
systemctl restart ckcollab
# the first start creates the certificate: wait for it before printing its fingerprint
for _ in $(seq 30); do [[ -f $DATA/server.crt ]] && break; sleep 0.5; done
sleep 1
systemctl --no-pager --lines=5 status ckcollab || true

echo
echo "Server address for the plugin : wss://$NAME:$PORT"
echo "Certificate fingerprint       : $(/usr/local/bin/ckcollab fingerprint)"
echo "Authorise a user              : sudo ckcollab add-user NAME \"ssh-ed25519 AAAA...\""
echo "Find a lost session ID        : sudo ckcollab list-sessions"
if command -v ufw >/dev/null && ufw status | grep -q "Status: active"; then
    echo "The firewall is active: sudo ufw allow $PORT/tcp"
fi
