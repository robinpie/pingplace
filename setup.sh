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
    gcc libc6-dev python3 python3-pil nginx certbot iproute2

# Programs and static files
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
gcc -O2 -Wall -Wextra -o "$build/pingplaced" src/pingplaced.c
install -d /usr/local/lib/pingplace /usr/local/share/pingplace/www
install -m 755 "$build/pingplaced" src/pingplace-web.py /usr/local/lib/pingplace/
install -m 644 www/* /usr/local/share/pingplace/www/

# Services
install -D -m 644 etc/sysusers.conf /etc/sysusers.d/pingplace.conf
systemd-sysusers /etc/sysusers.d/pingplace.conf
install -m 644 etc/pingplaced.service etc/pingplace-web.service /etc/systemd/system/
install -D -m 644 etc/nginx-restart.conf /etc/systemd/system/nginx.service.d/pingplace.conf
systemctl daemon-reload
systemctl enable pingplaced pingplace-web nginx
systemctl restart pingplaced pingplace-web

# nginx: plain HTTP first, which is enough to get a certificate, then HTTPS
install -d "$webroot"
rm -f /etc/nginx/sites-enabled/default
install -m 644 etc/nginx-http.conf /etc/nginx/conf.d/pingplace-http.conf
nginx -t
# Not a reload: that can't go from the default site's wildcard listeners to ours.
systemctl restart nginx
if [ ! -e "/etc/letsencrypt/live/$domain/fullchain.pem" ]; then
    certbot certonly --non-interactive --agree-tos --register-unsafely-without-email \
        --webroot -w "$webroot" -d "$domain" \
        --deploy-hook "systemctl reload nginx"
fi
install -m 644 etc/nginx-https.conf /etc/nginx/conf.d/pingplace-https.conf
nginx -t
systemctl reload nginx

echo "Deployed: https://$domain/"
