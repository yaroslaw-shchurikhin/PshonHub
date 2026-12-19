#!/usr/bin/env bash
# Сборка переносимого архива для Windows в окружении MSYS2 UCRT64:
# исполняемые файлы, все DLL из MSYS2, от которых они зависят, ресурсы и инструменты.
# Инструменты берутся из <результат>/tools (scripts/fetch-tools.sh).
# Использование: scripts/package-windows.sh <каталог сборки> <каталог результата>
set -euo pipefail

build_dir=${1:?build dir}
out_dir=${2:?output dir}
root=$(cd "$(dirname "$0")/.." && pwd)
python3 "$root/verify_sdk.py" subprojects --check-build "$build_dir"
version=$(grep -m1 "version :" "$root/meson.build" | sed -E "s/.*'([^']+)'.*/\1/")
prefix=${MINGW_PREFIX:-/ucrt64}
dest="$out_dir/PshonHub"

rm -rf "$dest"
mkdir -p "$dest/assets"
cp "$build_dir/src/app/pshonhub.exe" "$build_dir/src/app/pshonhub-probe.exe" "$build_dir/src/app/pshonhub-updater.exe" \
  "$build_dir/src/pshonhub-server.exe" "$dest/"
cp -r "$root/assets/fonts" "$root/assets/icons" "$root/assets/sounds" "$dest/assets/"
mkdir -p "$dest/assets/licenses"
cp "$root/LICENSES.md" "$root/third_party/notices/"*.txt "$dest/assets/licenses/"

# DLL из префикса MSYS2. Берём по имени: если на сборочной машине одноимённая библиотека
# нашлась в System32 (например, vulkan-1.dll из драйвера GPU), у пользователя её может не быть.
# Повторяем, пока набор не перестанет расти (зависимости скопированных DLL).
copy_deps() {
  local added=0
  for bin in "$dest"/*.exe "$dest"/*.dll; do
    [ -f "$bin" ] || continue
    for name in $(ldd "$bin" 2>/dev/null | awk '{print $1}'); do
      if [ -f "$prefix/bin/$name" ] && [ ! -f "$dest/$name" ]; then
        cp "$prefix/bin/$name" "$dest/"
        added=1
      fi
    done
  done
  return $added
}
while ! copy_deps; do :; done

# Обязательные библиотеки, которые не должны браться из системы пользователя.
for required in libmpv-2.dll vulkan-1.dll SDL3.dll libwebp-7.dll; do
  if [ ! -f "$dest/$required" ]; then
    echo "missing $required in package" >&2
    exit 1
  fi
done

if [ -d "$out_dir/tools" ]; then
  mkdir -p "$dest/assets/tools"
  cp "$out_dir/tools/deno.exe" "$dest/assets/tools/"
  cp -R "$out_dir/tools/ytdlp" "$dest/assets/tools/"
fi

archive="PshonHub-${version}-windows-x86_64.zip"
(cd "$out_dir" && rm -f "$archive" && zip -qr "$archive" PshonHub)
echo "Готово: $out_dir/$archive ($(ls "$dest"/*.dll | wc -l) DLL)"
