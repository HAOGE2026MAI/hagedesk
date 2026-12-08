#!/usr/bin/env bash
set -euo pipefail

# HageDesk Universal Self-Hosted Server Installer (v1.0)
# Supports:
#   1) Full stack (crossdesk-server:9099 + coturn:3478 + hagedesk-hub:9443)
#   2) Companion Hub-Only mode alongside existing /opt/crossdesk
#   3) Domain + DNS-01 ACME (no 80/443 required), HTTP-01 ACME, or pure-IP self-signed CA pinning

INSTALL_DIR="${HAGEDESK_INSTALL_DIR:-/opt/hagedesk}"
echo "================================================================"
echo "  HageDesk Self-Hosted Server Installer"
echo "================================================================"

if [[ $EUID -ne 0 ]]; then
  echo "Please run as root (sudo bash install-hagedesk.sh)"
  exit 1
fi

command -v docker >/dev/null 2>&1 || { echo "Docker is required. Install Docker first."; exit 1; }

DETECTED_IP="$(curl -4 -fsS --max-time 5 https://ifconfig.me 2>/dev/null || hostname -I | awk '{print $1}')"
read -rp "Server Display Name [HageDesk]: " SERVER_NAME
SERVER_NAME="${SERVER_NAME:-HageDesk}"

read -rp "Public IP [${DETECTED_IP}]: " PUBLIC_IP
PUBLIC_IP="${PUBLIC_IP:-$DETECTED_IP}"

read -rp "Domain (leave blank for pure-IP zero-certutil mode): " DOMAIN
read -rp "Deploy mode: (1) Full Stack  (2) Hub-Only alongside /opt/crossdesk [1]: " DEPLOY_MODE
DEPLOY_MODE="${DEPLOY_MODE:-1}"

read -rp "Hub HTTPS Port [9443]: " HUB_PORT
HUB_PORT="${HUB_PORT:-9443}"

read -rp "Relay Max Bitrate bps (1400000 for 2Mbps VPS, 5000000 for 10Mbps+) [1400000]: " RELAY_BPS
RELAY_BPS="${RELAY_BPS:-1400000}"

read -rp "Registration Mode (invite | closed | open) [invite]: " REG_MODE
REG_MODE="${REG_MODE:-invite}"

mkdir -p "${INSTALL_DIR}" "${INSTALL_DIR}/coturn"

# Validate numeric ports and registration mode before writing .env.
if ! [[ "${HUB_PORT}" =~ ^[0-9]+$ ]] || (( HUB_PORT < 1 || HUB_PORT > 65535 )); then
  echo "Invalid Hub HTTPS Port: ${HUB_PORT}" >&2
  exit 1
fi
if ! [[ "${RELAY_BPS}" =~ ^[0-9]+$ ]] || (( RELAY_BPS < 200000 || RELAY_BPS > 200000000 )); then
  echo "Invalid Relay Max Bitrate bps: ${RELAY_BPS}" >&2
  exit 1
fi
if [[ "${REG_MODE}" != "invite" && "${REG_MODE}" != "closed" && "${REG_MODE}" != "open" ]]; then
  echo "Invalid Registration Mode: ${REG_MODE}" >&2
  exit 1
fi

if [[ -f "${INSTALL_DIR}/.env" ]]; then
  cp -a "${INSTALL_DIR}/.env" "${INSTALL_DIR}/.env.bak.$(date +%Y%m%d%H%M%S)"
fi

TURN_SECRET="$(openssl rand -hex 24 2>/dev/null || head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n')"
JWT_SECRET="$(openssl rand -hex 32 2>/dev/null || head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n')"

umask 077
cat > "${INSTALL_DIR}/.env" <<EOF
HAGEDESK_SERVER_NAME=${SERVER_NAME}
HAGEDESK_DOMAIN=${DOMAIN}
HAGEDESK_SIGNAL_HOST=${DOMAIN:-${PUBLIC_IP}}
HAGEDESK_SIGNAL_PORT=9099
HAGEDESK_PUBLIC_IP=${PUBLIC_IP}
HAGEDESK_HTTPS_PORT=${HUB_PORT}
HAGEDESK_ALT_HTTPS_PORT=8443
HAGEDESK_RELAY_MAX_BITRATE_BPS=${RELAY_BPS}
HAGEDESK_REGISTER_MODE=${REG_MODE}
HAGEDESK_TURN_SECRET=${TURN_SECRET}
HAGEDESK_JWT_SECRET=${JWT_SECRET}
HAGEDESK_TLS_MODE=auto
EOF
chmod 600 "${INSTALL_DIR}/.env"

if [[ "${DEPLOY_MODE}" == "1" && ! -f "${INSTALL_DIR}/coturn/turnserver.conf" ]]; then
  cat > "${INSTALL_DIR}/coturn/turnserver.conf" <<EOF
listening-port=3478
external-ip=${PUBLIC_IP}
min-port=50000
max-port=60000
fingerprint
use-auth-secret
static-auth-secret=${TURN_SECRET}
realm=${DOMAIN:-hagedesk.local}
no-loopback-peers
no-multicast-peers
denied-peer-ip=0.0.0.0-0.255.255.255
denied-peer-ip=10.0.0.0-10.255.255.255
denied-peer-ip=100.64.0.0-100.127.255.255
denied-peer-ip=127.0.0.0-127.255.255.255
denied-peer-ip=169.254.0.0-169.254.255.255
denied-peer-ip=172.16.0.0-172.31.255.255
denied-peer-ip=192.168.0.0-192.168.255.255
denied-peer-ip=::1
denied-peer-ip=fc00::-fdff:ffff:ffff:ffff:ffff:ffff:ffff:ffff
denied-peer-ip=fe80::-febf:ffff:ffff:ffff:ffff:ffff:ffff:ffff
no-cli
no-tlsv1
no-tlsv1_1
stale-nonce=600
EOF
  chmod 600 "${INSTALL_DIR}/coturn/turnserver.conf"
fi
umask 022

# Apply safe sysctl network & memory tuning
cat > /etc/sysctl.d/99-z-hagedesk.conf <<'EOF'
net.core.rmem_max = 16777216
net.core.wmem_max = 16777216
net.core.rmem_default = 2097152
net.core.wmem_default = 2097152
net.core.default_qdisc = fq
net.ipv4.tcp_congestion_control = bbr
vm.swappiness = 10
EOF
sysctl --system >/dev/null 2>&1 || true

# Open firewall ports if ufw is active
if command -v ufw >/dev/null 2>&1 && ufw status | grep -q "Status: active"; then
  ufw allow "${HUB_PORT}/tcp" >/dev/null || true
  ufw allow 8443/tcp >/dev/null || true
  if [[ "${DEPLOY_MODE}" == "1" ]]; then
    ufw allow 9099/tcp >/dev/null || true
    ufw allow 3478/tcp >/dev/null || true
    ufw allow 3478/udp >/dev/null || true
    ufw allow 50000:60000/udp >/dev/null || true
  fi
fi

COMPOSE_FILE="docker-compose.yml"
if [[ "${DEPLOY_MODE}" == "2" ]]; then
  COMPOSE_FILE="docker-compose.hub-only.yml"
fi

if [[ -f "${INSTALL_DIR}/${COMPOSE_FILE}" ]]; then
  cd "${INSTALL_DIR}"
  docker compose -f "${COMPOSE_FILE}" up -d
  sleep 2
  echo "================================================================"
  echo "  HageDesk Hub started on https://${DOMAIN:-${PUBLIC_IP}}:${HUB_PORT}"
  echo "  Check logs for initial admin password & hagedesk://srv/<token>:"
  echo "    docker logs hagedesk-hub | head -n 40"
  echo "================================================================"
else
  echo "Prepared ${INSTALL_DIR}/.env. Copy ${COMPOSE_FILE} into ${INSTALL_DIR} and run:"
  echo "  docker compose -f ${COMPOSE_FILE} up -d"
fi
