#!/bin/bash
# Build and deploy pingplace on this machine. Safe to re-run after any change;
# never touches an existing canvas.
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"

domain=pingplace.dreamstation.systems
webroot=/var/lib/letsencrypt/webroot

if [ "$(id -u)" -ne 0 ]; then
    exec sudo "$PWD/setup.sh"
fi

apt-get install -y --no-install-recommends \
    gcc libc6-dev python3 python3-pil nginx certbot iproute2 zstd openssl gnuplot-nox

# Programs and static files
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
gcc -O2 -Wall -Wextra -o "$build/pingplaced" src/pingplaced.c
install -d /usr/local/lib/pingplace /usr/local/share/pingplace/www
install -m 755 "$build/pingplaced" src/pingplace-web.py src/pingplace-backup.sh \
    src/pingplace-log.py src/pingplace-admin.py src/pingplace-asn.py \
    src/pingplace-graph.py /usr/local/lib/pingplace/
install -m 644 src/admin.html /usr/local/lib/pingplace/
install -d /usr/local/lib/pingplace/censor
install -m 755 censor/censor.py /usr/local/lib/pingplace/censor/
install -m 644 censor/index.html /usr/local/lib/pingplace/censor/
cp -r --remove-destination www/. /usr/local/share/pingplace/www/
# Public, browsable backups (see the /backups/ location in nginx-https.conf).
ln -sfn /var/lib/pingplace-backups /usr/local/share/pingplace/www/backups

# Password for /admin and /censor/, kept out of the repository. Delete the file to change it.
htpasswd=/etc/pingplace/admin.htpasswd
if [ ! -s "$htpasswd" ]; then
    read -rsp "Choose a password for /admin (the user is admin): " password
    echo
    [ -n "$password" ]
    install -d "${htpasswd%/*}"
    hash=$(openssl passwd -6 -stdin <<<"$password")
    install -m 640 -g www-data /dev/null "$htpasswd"
    echo "admin:$hash" >"$htpasswd"
fi

# Services
install -D -m 644 etc/sysusers.conf /etc/sysusers.d/pingplace.conf
systemd-sysusers /etc/sysusers.d/pingplace.conf
# pingplace-censor can't start without it, and may come before the first backup.
install -d -o pingplace -g pingplace /var/lib/pingplace-backups
install -m 644 etc/pingplaced.service etc/pingplace-web.service etc/pingplace-admin.service \
    etc/pingplace-graph.service censor/pingplace-censor.service \
    etc/pingplace-backup.service etc/pingplace-backup.timer \
    etc/pingplace-asn.service etc/pingplace-asn.timer /etc/systemd/system/
install -D -m 644 etc/nginx-restart.conf /etc/systemd/system/nginx.service.d/pingplace.conf
systemctl daemon-reload
systemctl enable pingplaced pingplace-web pingplace-admin pingplace-censor pingplace-graph pingplace-backup.timer \
    pingplace-asn.timer nginx
systemctl restart pingplaced pingplace-web pingplace-admin pingplace-censor pingplace-graph pingplace-backup.timer \
    pingplace-asn.timer
# Not worth failing over: without it, whole /32s are limited. The timer retries.
systemctl start pingplace-asn || echo "Couldn't update the AS table, continuing" >&2

# nginx: plain HTTP first, which is enough to get a certificate, then HTTPS
install -d "$webroot"
rm -f /etc/nginx/sites-enabled/default
install -m 644 etc/nginx-http.conf /etc/nginx/conf.d/pingplace-http.conf
nginx -t
# Not a reload: that can't go from the default site's wildcard listeners to ours.
systemctl restart nginx
get_cert() {
    [ -e "/etc/letsencrypt/live/$1/fullchain.pem" ] && return
    certbot certonly --non-interactive --agree-tos --register-unsafely-without-email \
        --webroot -w "$webroot" --cert-name "$1" -d "$1" \
        --key-type ecdsa --elliptic-curve secp384r1 \
        --deploy-hook "systemctl reload nginx"
}
get_cert "$domain"
install -m 644 etc/nginx-https.conf /etc/nginx/conf.d/pingplace-https.conf
nginx -t
systemctl reload nginx

# The IPv6 test host. Needs an AAAA record and no A record. It has its own
# certificate so browsers can't reuse an IPv4 connection to the main site for it.
get_cert "ipv6.$domain"
install -m 644 etc/nginx-ipv6.conf /etc/nginx/conf.d/pingplace-ipv6.conf
nginx -t
systemctl reload nginx

echo "Deployed: https://$domain/"
