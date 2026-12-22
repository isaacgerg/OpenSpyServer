#!/bin/sh
# Fetches this month's free city database of DB-IP (https://db-ip.com, CC BY 4.0; about 60 MB, 125 MB unpacked) for the
# web page's map of who connected. Run it on the machine with the server, again whenever newer locations are wanted;
# the running server takes the new file within a minute.
#     sh get-locations.sh [FILE]        (uses sudo where the file's directory needs it)
set -e
file=${1:-/var/lib/openspyserver/locations.mmdb}
dir=$(dirname "$file")
as=; [ -w "$dir" ] || as=sudo
tmp=$(mktemp -d -p "${TMPDIR:-/var/tmp}"); trap 'rm -rf "$tmp"' EXIT
url=https://download.db-ip.com/free/dbip-city-lite-$(date +%Y-%m).mmdb.gz
echo "fetching $url"
curl -fL -o "$tmp/db.gz" "$url"
gunzip -c "$tmp/db.gz" > "$tmp/db"
# first beside the old file, then in its place in one step: the server may be reading it
$as install -m 644 "$tmp/db" "$file.new"
$as mv "$file.new" "$file"
echo "installed $file"
