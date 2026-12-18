#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
prefix="$PWD/build/tools"
export PATH="$prefix/usr/bin:$PATH"
qt="${WIN_QT:-$prefix/qt}"
if test -d "$prefix/usr/share/nsis"; then export NSISDIR="$prefix/usr/share/nsis"; fi
version=$(sed -n 's/^project(PrintIS VERSION \([^ ]*\) .*/\1/p' CMakeLists.txt)
cmake -S . -B build/win -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++-posix -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres -DWIN_QT="$qt" -DCMAKE_BUILD_TYPE=Release
cmake --build build/win -j2
b=build/bundle
rm -rf "$b"
mkdir -p dist "$b"/{platforms,styles,translations,licenses}
cp build/win/printis-client.exe "$b/"
cp "$qt"/bin/Qt6{Pdf,Network,Gui,Core,Widgets}.dll "$b/"
for f in libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll d3dcompiler_47.dll; do
 if test -f "$qt/$f"; then cp "$qt/$f" "$b/"; else cp "$qt/bin/$f" "$b/"; fi
done
cp "$qt"/plugins/platforms/qwindows.dll "$b/platforms/"
cp "$qt"/plugins/styles/qmodernwindowsstyle.dll "$b/styles/"
cp "$qt"/translations/qtbase_ru.qm "$b/translations/"
cp /usr/share/common-licenses/{GPL-3,LGPL-3} "$b/licenses/"
cp -L /usr/share/doc/libstdc++6/copyright "$b/licenses/GCC.txt"
printf 'Qt 6.10.2 (LGPL v3), Qt PDF, Qt Widgets, Qt Network, Qt GUI and Qt Core.\nQt sources and notices: https://download.qt.io/archive/qt/6.10/6.10.2/submodules/\nMinGW-w64 runtime and GCC runtime libraries, GCC Runtime Library Exception.\n' >"$b/licenses/NOTICE.txt"
if test -d "$qt/sbom"; then cp "$qt"/sbom/*spdx* "$b/licenses/" || true; fi
python3 - <<'PY'
from pathlib import Path
b=Path("build/bundle")
with open("build/uninstall.nsh","w") as script:
 for f in sorted(b.rglob('*'),reverse=True):
  path=str(f.relative_to(b)).replace('/','\\')
  print(('RMDir' if f.is_dir() else 'Delete')+' "$INSTDIR\\'+path+'"',file=script)
PY
makensis -V2 "-DVERSION=$version" deploy/client.nsi
