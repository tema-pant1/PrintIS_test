#!/bin/bash
set -euo pipefail
umask 022
cd "$(dirname "$0")/.."
version=$(sed -n 's/^project(PrintIS VERSION \([^ ]*\) .*/\1/p' CMakeLists.txt)
cmake -S . -B build/linux -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build build/linux --target printis-server pis printis-periods-test printis-queue-test -j2
b=build/deb
rm -rf "$b"
mkdir -p dist "$b"/{DEBIAN,etc/printis,usr/bin,usr/lib/{systemd/system,printis},usr/share/doc/printis-server}
cmake --install build/linux --prefix "$PWD/$b/usr" --strip
install -m644 deploy/server.conf "$b/etc/printis/"
install -m644 deploy/printis*.service "$b/usr/lib/systemd/system/"
install -m755 deploy/{postinst,preinst,prerm,postrm} "$b/DEBIAN/"
install -m755 deploy/{upgrade.py,usb.py} "$b/usr/lib/printis/"
cp docs/*.md "$b/usr/share/doc/printis-server/"
echo /etc/printis/server.conf >"$b/DEBIAN/conffiles"
cat > "$b/DEBIAN/control" <<EOF
Package: printis-server
Version: $version
Section: admin
Priority: optional
Architecture: $(dpkg --print-architecture)
Maintainer: PrintIS <printis@localhost>
Installed-Size: $(du -sk "$b/usr" | cut -f1)
Depends: adduser, systemd, python3, cups, cups-client, cups-filters, libcups2t64, libqt6core6t64 (>= 6.10), libqt6gui6 (>= 6.10), libqt6network6 (>= 6.10), libqt6pdf6 (>= 6.10), libqt6httpserver6 (>= 6.10), libqt6websockets6 (>= 6.10), libqt6sql6 (>= 6.10), libqt6sql6-sqlite, libqt6concurrent6, libstdc++6, libc6, tzdata
Recommends: printer-driver-all
Description: PrintIS controlled PDF printing server and local pis utility
 Local CUPS integration, IP registration and per-computer paper accounting.
EOF
dpkg-deb --root-owner-group -Zxz --build "$b" dist/PrintIS-Server.deb
