#!/usr/bin/env bash
set -Eeuo pipefail

trap 'printf "Lỗi ở dòng %s. Kiểm tra log bằng journalctl -u remotedesk-signaling -u remotedesk-turn -u caddy.\n" "$LINENO" >&2' ERR

readonly REPO_URL="https://github.com/Manh-Hoang-07/control.git"
readonly ROOT_DIR="/opt/remotedesk"
readonly SOURCE_DIR="${ROOT_DIR}/source"
readonly WEB_DIR="${ROOT_DIR}/web"
readonly DATA_DIR="/var/lib/remotedesk"
readonly SERVICE_USER="remotedesk"
readonly TURN_USER="turnserver"

fail() {
    printf "Lỗi: %s\n" "$*" >&2
    exit 1
}

if [[ "${EUID}" -ne 0 ]]; then
    fail "Chạy bằng root: sudo bash install-ubuntu.sh <domain>"
fi

if [[ "$#" -ne 1 ]]; then
    fail "Cách dùng: sudo bash install-ubuntu.sh <domain>, ví dụ remote.example.com"
fi

DOMAIN="${1,,}"
if [[ ! "${DOMAIN}" =~ ^([a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?\.)+[a-z]{2,63}$ ]]; then
    fail "Domain không hợp lệ. Hãy nhập domain đầy đủ, không có https:// hoặc dấu /."
fi

if [[ ! -r /etc/os-release ]]; then
    fail "Không xác định được hệ điều hành. Script này chỉ hỗ trợ Ubuntu."
fi
# shellcheck disable=SC1091
source /etc/os-release
if [[ "${ID:-}" != "ubuntu" ]]; then
    fail "Chỉ hỗ trợ Ubuntu; phát hiện ${PRETTY_NAME:-unknown}."
fi

ARCH="$(dpkg --print-architecture)"
case "${ARCH}" in
    amd64) GO_ARCH="amd64" ;;
    arm64) GO_ARCH="arm64" ;;
    *) fail "Kiến trúc ${ARCH} chưa được hỗ trợ; cần amd64 hoặc arm64." ;;
esac

if ! command -v getent >/dev/null || ! getent ahostsv4 "${DOMAIN}" >/dev/null; then
    fail "Domain chưa phân giải được IPv4. Tạo DNS A record trỏ thẳng tới IP VPS rồi chạy lại."
fi

if systemctl is-active --quiet coturn.service; then
    fail "coturn.service đang chạy sẵn. Dừng/đổi cấu hình dịch vụ TURN hiện tại trước khi cài."
fi

export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y ca-certificates curl git gnupg openssl

install -d -m 0755 /usr/share/keyrings
curl -1sLf 'https://dl.cloudsmith.io/public/caddy/stable/gpg.key' \
    | gpg --dearmor --yes -o /usr/share/keyrings/caddy-stable-archive-keyring.gpg
curl -1sLf 'https://dl.cloudsmith.io/public/caddy/stable/debian.deb.txt' \
    -o /etc/apt/sources.list.d/caddy-stable.list
apt-get update
apt-get install -y caddy coturn

if ! id -u "${SERVICE_USER}" >/dev/null 2>&1; then
    useradd --system --user-group --home-dir "${DATA_DIR}" --no-create-home \
        --shell /usr/sbin/nologin "${SERVICE_USER}"
fi
if ! id -u "${TURN_USER}" >/dev/null 2>&1; then
    useradd --system --user-group --no-create-home --shell /usr/sbin/nologin "${TURN_USER}"
fi

install -d -o root -g root -m 0755 "${ROOT_DIR}"
install -d -o root -g root -m 0755 "${WEB_DIR}"
install -d -o "${SERVICE_USER}" -g "${SERVICE_USER}" -m 0750 "${DATA_DIR}"
install -d -o root -g root -m 0755 /opt/remotedesk/toolchains
install -d -o root -g root -m 0755 /etc/remotedesk

if [[ -d "${SOURCE_DIR}/.git" ]]; then
    git -C "${SOURCE_DIR}" pull --ff-only
elif [[ -e "${SOURCE_DIR}" ]]; then
    fail "${SOURCE_DIR} đã tồn tại nhưng không phải Git checkout; hãy kiểm tra trước khi tiếp tục."
else
    git clone --depth 1 --branch main "${REPO_URL}" "${SOURCE_DIR}"
fi

GO_VERSION="$(awk '$1 == "go" { print $2; exit }' "${SOURCE_DIR}/server/signaling/go.mod")"
if [[ ! "${GO_VERSION}" =~ ^1\.[0-9]+\.[0-9]+$ ]]; then
    fail "Không đọc được phiên bản Go hợp lệ từ server/signaling/go.mod."
fi

GOROOT="/opt/remotedesk/toolchains/go${GO_VERSION}"
if [[ ! -x "${GOROOT}/bin/go" ]]; then
    GO_ARCHIVE="/var/tmp/remotedesk-go${GO_VERSION}-linux-${GO_ARCH}.tar.gz"
    curl --retry 3 -fsSLo "${GO_ARCHIVE}" \
        "https://go.dev/dl/go${GO_VERSION}.linux-${GO_ARCH}.tar.gz"
    install -d -o root -g root -m 0755 "${GOROOT}"
    tar -C "${GOROOT}" --strip-components=1 -xzf "${GO_ARCHIVE}"
    rm -f -- "${GO_ARCHIVE}"
fi

(
    cd "${SOURCE_DIR}/server/signaling"
    PATH="${GOROOT}/bin:${PATH}" GOROOT="${GOROOT}" GOTOOLCHAIN=local \
        CGO_ENABLED=0 GOOS=linux GOARCH="${GO_ARCH}" \
        go build -trimpath -ldflags="-s -w" -o "${ROOT_DIR}/signaling.new" .
)
install -o root -g root -m 0755 "${ROOT_DIR}/signaling.new" "${ROOT_DIR}/signaling"
rm -f -- "${ROOT_DIR}/signaling.new"
cp -a "${SOURCE_DIR}/pc/viewer/." "${WEB_DIR}/"
chown -R root:root "${ROOT_DIR}/source" "${WEB_DIR}"

TURN_SECRET_FILE="/etc/remotedesk/turn.secret"
if [[ -s "${TURN_SECRET_FILE}" ]]; then
    TURN_SECRET="$(cat "${TURN_SECRET_FILE}")"
    if [[ ! "${TURN_SECRET}" =~ ^[a-f0-9]{64}$ ]]; then
        fail "${TURN_SECRET_FILE} hiện có nội dung không hợp lệ; không tự ghi đè."
    fi
else
    TURN_SECRET="$(openssl rand -hex 32)"
    (umask 077; printf '%s\n' "${TURN_SECRET}" > "${TURN_SECRET_FILE}")
fi
chown root:root "${TURN_SECRET_FILE}"
chmod 0600 "${TURN_SECRET_FILE}"

DNS_IPV4="$(getent ahostsv4 "${DOMAIN}" | awk 'NR == 1 { print $1; exit }')"
PRIVATE_IPV4="$(ip -4 route get "${DNS_IPV4}" 2>/dev/null \
    | awk '{ for (i = 1; i <= NF; i++) if ($i == "src") { print $(i + 1); exit } }')"
if [[ -z "${DNS_IPV4}" || -z "${PRIVATE_IPV4}" ]]; then
    fail "Không xác định được địa chỉ IPv4 của VPS/domain để cấu hình TURN."
fi

TURN_EXTERNAL_IP=""
if ! ip -o -4 addr show | awk '{ split($4, a, "/"); print a[1] }' | grep -Fxq "${DNS_IPV4}"; then
    TURN_EXTERNAL_IP="external-ip=${DNS_IPV4}/${PRIVATE_IPV4}"
fi

TURN_CONFIG="/etc/remotedesk/turnserver.conf"
if [[ -e "${TURN_CONFIG}" ]] && ! grep -q '^# Managed by RemoteDesk installer$' "${TURN_CONFIG}"; then
    fail "${TURN_CONFIG} đã tồn tại và không do RemoteDesk quản lý; giữ nguyên để tránh ghi đè."
fi
cat > "${TURN_CONFIG}" <<EOF
# Managed by RemoteDesk installer
listening-port=3478
fingerprint
use-auth-secret
static-auth-secret=${TURN_SECRET}
realm=${DOMAIN}
server-name=${DOMAIN}
min-port=49160
max-port=49200
no-cli
no-multicast-peers
${TURN_EXTERNAL_IP}
EOF
chown root:"${TURN_USER}" "${TURN_CONFIG}"
chmod 0640 "${TURN_CONFIG}"

TURN_UNIT="/etc/systemd/system/remotedesk-turn.service"
if [[ -e "${TURN_UNIT}" ]] && ! grep -q 'Managed by RemoteDesk installer' "${TURN_UNIT}"; then
    fail "${TURN_UNIT} đã tồn tại nhưng không do RemoteDesk quản lý."
fi
cat > "${TURN_UNIT}" <<'EOF'
[Unit]
Description=RemoteDesk TURN Relay
After=network-online.target
Wants=network-online.target

[Service]
# Managed by RemoteDesk installer
Type=simple
User=turnserver
Group=turnserver
ExecStart=/usr/bin/turnserver -c /etc/remotedesk/turnserver.conf
Restart=on-failure
RestartSec=3
NoNewPrivileges=true

[Install]
WantedBy=multi-user.target
EOF

SIGNALING_ENV="/etc/remotedesk/signaling.env"
(umask 077; printf 'REMOTEDESK_TURN_SECRET=%s\n' "${TURN_SECRET}" > "${SIGNALING_ENV}")
chown root:root "${SIGNALING_ENV}"
chmod 0600 "${SIGNALING_ENV}"

SIGNALING_UNIT="/etc/systemd/system/remotedesk-signaling.service"
if [[ -e "${SIGNALING_UNIT}" ]] && ! grep -q 'Managed by RemoteDesk installer' "${SIGNALING_UNIT}"; then
    fail "${SIGNALING_UNIT} đã tồn tại nhưng không do RemoteDesk quản lý."
fi
cat > "${SIGNALING_UNIT}" <<EOF
[Unit]
Description=RemoteDesk Signaling Server
After=network-online.target
Wants=network-online.target

[Service]
# Managed by RemoteDesk installer
Type=simple
User=${SERVICE_USER}
Group=${SERVICE_USER}
WorkingDirectory=${ROOT_DIR}
EnvironmentFile=${SIGNALING_ENV}
ExecStart=${ROOT_DIR}/signaling -addr 127.0.0.1:8080 -web ${WEB_DIR} -host-registry ${DATA_DIR}/hosts.json -trusted-proxy 127.0.0.1/32,::1/128 -turn turn:${DOMAIN}:3478?transport=udp
Restart=on-failure
RestartSec=3
NoNewPrivileges=true
ProtectSystem=strict
ProtectHome=true
PrivateTmp=true
ReadWritePaths=${DATA_DIR}

[Install]
WantedBy=multi-user.target
EOF

CADDYFILE="/etc/caddy/Caddyfile"
install -d -o root -g root -m 0755 /etc/caddy
touch "${CADDYFILE}"
if grep -q '^# BEGIN REMOTEDESK ' "${CADDYFILE}"; then
    if ! grep -Fxq "# BEGIN REMOTEDESK ${DOMAIN}" "${CADDYFILE}"; then
        fail "Caddyfile đã có cấu hình RemoteDesk cho domain khác; hãy kiểm tra thủ công."
    fi
elif grep -Fq "${DOMAIN}" "${CADDYFILE}"; then
    fail "Caddyfile đã nhắc tới ${DOMAIN}; hãy kiểm tra cấu hình hiện có trước khi thêm."
else
    if [[ ! -e "${CADDYFILE}.before-remotedesk" ]]; then
        cp -a "${CADDYFILE}" "${CADDYFILE}.before-remotedesk"
    fi
    cat >> "${CADDYFILE}" <<EOF

# BEGIN REMOTEDESK ${DOMAIN}
${DOMAIN} {
    reverse_proxy 127.0.0.1:8080
}
# END REMOTEDESK ${DOMAIN}
EOF
fi

caddy validate --config "${CADDYFILE}" --adapter caddyfile
systemctl daemon-reload
systemctl enable remotedesk-turn.service remotedesk-signaling.service caddy.service
systemctl restart remotedesk-turn.service remotedesk-signaling.service
systemctl reload-or-restart caddy.service

if ! curl --retry 5 --retry-connrefused --retry-delay 2 -fsS \
    http://127.0.0.1:8080/healthz; then
    fail "Signaling chưa trả lời /healthz. Xem journalctl -u remotedesk-signaling."
fi

printf '\nRemoteDesk VPS đã cài xong.\n'
printf 'Trang điều khiển: https://%s\n' "${DOMAIN}"
printf 'WebSocket:        wss://%s/ws\n' "${DOMAIN}"
printf 'Kiểm tra health:  https://%s/healthz\n' "${DOMAIN}"
printf '\nMở thêm trong firewall của nhà cung cấp VPS:\n'
printf '  TCP 80, TCP 443\n'
printf '  UDP/TCP 3478, UDP 49160-49200 (TURN)\n'
printf 'Không mở TCP 8080 ra Internet; signaling chỉ nghe localhost.\n'
printf 'Domain phải trỏ DNS trực tiếp tới VPS (không bật proxy CDN cho TURN).\n'
printf 'Lưu ý: signaling hiện chưa có tài khoản/mã mời quản trị; chỉ mở public khi chấp nhận giới hạn này.\n'
printf 'Kiểm tra dịch vụ: systemctl status remotedesk-signaling remotedesk-turn caddy\n'
printf 'Log signaling:   journalctl -u remotedesk-signaling -f\n'
