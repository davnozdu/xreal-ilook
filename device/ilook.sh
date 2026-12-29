#!/bin/sh
# iLook: поднимает сервер каталога и открывает экран. Сервер живёт, пока открыт пункт меню.
BASE=/usrdata/ilook
CONF=/media_data/ilook.txt
URL=http://127.0.0.1:8140

# у lo на очках нет адреса после загрузки
/usrdata/opt/bin/setlo >/dev/null 2>&1

# телефон иногда оставляет нерабочий nameserver: 1.1.1.1 ставим первым
if [ -f /etc/resolv.conf ] && ! head -n 3 /etc/resolv.conf | grep -q '^nameserver 1.1.1.1'; then
    { echo 'nameserver 1.1.1.1'; cat /etc/resolv.conf; } > /etc/resolv.conf.new 2>/dev/null &&
        mv /etc/resolv.conf.new /etc/resolv.conf 2>/dev/null
fi

# файл для ссылки, если его удалили (и только на подключённой памяти)
grep -q ' /media_data ' /proc/mounts && [ ! -f "$CONF" ] && cp "$BASE/ilook.txt" "$CONF"

old=$(pidof ilook) && kill $old 2>/dev/null && sleep 0.3
"$BASE/ilook" --config "$CONF" --dir "$BASE/cache" >/dev/null 2>&1 &
server=$!
trap 'kill $server 2>/dev/null' EXIT
trap 'exit 1' INT TERM HUP

i=0
while [ $i -lt 25 ] && ! wget -q -T 2 -O /dev/null "$URL/library/recent" 2>/dev/null; do
    sleep 0.2
    i=$((i + 1))
done

"$BASE/xreal_plex" --ilook
