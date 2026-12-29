#!/bin/sh
# make.sh VERSION OUT.tar.gz - пакет ilook для xreal-installer (раскладка от /usrdata).
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd); S=$(mktemp -d); P=$S/root
mkdir -p "$P/pkg" "$P/ilook" "$P/opt/bin" "$P/opt/packages/ilook"
echo ilook > "$P/pkg/ID"; echo "$1" > "$P/pkg/VERSION"
cat > "$P/pkg/postinst.sh" <<'EOF'
#!/bin/sh
# файл для ссылки на портал: свой у каждого, обновления его не трогают
M=${XPKG_ROOT:-}/media_data
mkdir -p "$U/ilook/cache" 2>/dev/null
[ -d "$M" ] && [ ! -f "$M/ilook.txt" ] && cp "$U/ilook/ilook.txt" "$M/ilook.txt" 2>/dev/null
exit 0
EOF
install -m 755 "$HERE/dist/ilook" "$HERE/dist/xreal_plex" "$P/ilook/"
install -m 644 "$HERE/device/ilook.txt" "$P/ilook/ilook.txt"
install -m 755 "$HERE/device/ilook.sh" "$P/opt/bin/ilook.sh"
install -m 644 "$HERE/device/app.conf" "$P/opt/packages/ilook/app.conf"
( cd "$P" && COPYFILE_DISABLE=1 tar czf "$2" --owner=0 --group=0 pkg ilook opt ) 2>/dev/null ||
    ( cd "$P" && COPYFILE_DISABLE=1 tar czf "$2" --uid 0 --gid 0 pkg ilook opt )      # bsdtar
rm -rf "$S"
