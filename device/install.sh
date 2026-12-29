#!/bin/sh
# Установка iLook на самих очках, из распакованного каталога: sh install.sh
# Ссылку в /media_data/ilook.txt не трогает.
set -e
D=$(cd "$(dirname "$0")" && pwd)
B=/usrdata/ilook
mkdir -p $B/cache /usrdata/opt/bin /usrdata/opt/packages/ilook
put() { cp "$D/$2" "$3.new" && chmod "$1" "$3.new" && mv "$3.new" "$3"; }
put 755 ilook $B/ilook
put 755 xreal_plex $B/xreal_plex
put 644 ilook.txt $B/ilook.txt
put 755 ilook.sh /usrdata/opt/bin/ilook.sh
put 644 app.conf /usrdata/opt/packages/ilook/app.conf
grep -q ' /media_data ' /proc/mounts && [ ! -f /media_data/ilook.txt ] && cp "$D/ilook.txt" /media_data/ilook.txt
if [ -x /usrdata/opt/lib/scan_apps.sh ]; then /usrdata/opt/lib/scan_apps.sh >/dev/null; fi
sync
echo "iLook установлен. Ссылка на портал: /media_data/ilook.txt"
