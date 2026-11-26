#!/usr/bin/env bash
# Сборка переносимого архива для Windows в окружении MSYS2 UCRT64:
# исполняемые файлы + все DLL из MSYS2, от которых они зависят, + ресурсы.
# Использование: scripts/package-windows.sh <каталог сборки> <каталог результата>
set -euo pipefail

build_dir=${1:?build dir}
out_dir=${2:?output dir}
root=$(cd "$(dirname "$0")/.." && pwd)
version=$(grep -m1 "version :" "$root/meson.build" | sed -E "s/.*'([^']+)'.*/\1/")
dest="$out_dir/PshonHub"

rm -rf "$dest"
mkdir -p "$dest/assets"
cp "$build_dir/src/app/pshonhub.exe" "$build_dir/src/app/pshonhub-probe.exe" "$build_dir/src/pshonhub-server.exe" "$dest/"
cp -r "$root/assets/fonts" "$dest/assets/"

# Все DLL из префикса MSYS2 (системные DLL Windows не копируются).
for exe in "$dest"/*.exe; do
  ldd "$exe" | awk '/=> \/ucrt64/ {print $3}'
done | sort -u | while read -r dll; do
  cp -n "$dll" "$dest/"
done

if [ -d "$out_dir/tools" ]; then
  mkdir -p "$dest/assets/tools"
  cp "$out_dir/tools/"* "$dest/assets/tools/"
fi

(cd "$out_dir" && zip -qr "PshonHub-${version}-windows-x86_64.zip" PshonHub)
echo "Готово: $out_dir/PshonHub-${version}-windows-x86_64.zip"
