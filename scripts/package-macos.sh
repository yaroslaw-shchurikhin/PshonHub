#!/usr/bin/env bash
# Сборка PshonHub.app: исполняемые файлы, ресурсы, иконка, все динамические библиотеки
# (libmpv, FFmpeg, SDL3 и их зависимости) и инструменты (yt-dlp, deno) внутри бандла.
# Требует dylibbundler. Инструменты берутся из <результат>/tools (scripts/fetch-tools.sh).
# Использование: scripts/package-macos.sh <каталог сборки> <каталог результата>
set -euo pipefail

build_dir=${1:?build dir}
out_dir=${2:?output dir}
root=$(cd "$(dirname "$0")/.." && pwd)
python3 "$root/verify_sdk.py" subprojects --check-build "$build_dir"
version=$(grep -m1 "version :" "$root/meson.build" | sed -E "s/.*'([^']+)'.*/\1/")
arch=$(uname -m)

app="$out_dir/PshonHub.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources" "$app/Contents/Frameworks"

cp "$build_dir/src/app/pshonhub" "$app/Contents/MacOS/PshonHub"
cp "$build_dir/src/app/pshonhub-probe" "$build_dir/src/app/pshonhub-updater" "$app/Contents/MacOS/"
cp -R "$root/assets/fonts" "$root/assets/icons" "$root/assets/sounds" "$app/Contents/Resources/"
mkdir -p "$app/Contents/Resources/licenses"
cp "$root/LICENSES.md" "$root/third_party/notices/"*.txt "$app/Contents/Resources/licenses/"

# Иконка .icns из PNG 1024×1024 по сетке Apple (с прозрачными полями, scripts/make-icons.py).
icon_src="$root/assets/icons/pshonhub-macos.png"
iconset=$(mktemp -d)/PshonHub.iconset
mkdir -p "$iconset"
for size in 16 32 128 256 512; do
  sips -z $size $size "$icon_src" --out "$iconset/icon_${size}x${size}.png" >/dev/null
  double=$((size * 2))
  sips -z $double $double "$icon_src" --out "$iconset/icon_${size}x${size}@2x.png" >/dev/null
done
iconutil -c icns "$iconset" -o "$app/Contents/Resources/PshonHub.icns"

# Перенос зависимостей в Frameworks и переписывание install names.
dylibbundler -od -b -x "$app/Contents/MacOS/PshonHub" -x "$app/Contents/MacOS/pshonhub-probe" \
  -d "$app/Contents/Frameworks" -p @executable_path/../Frameworks/ >/dev/null

# dylibbundler может добавить один и тот же LC_RPATH несколько раз (в исполняемые файлы
# и в библиотеки, например libmpv), а dyld в macOS 15+ отказывается загружать такие файлы.
# Оставляем по одному экземпляру каждого пути во всех Mach-O бандла.
for exe in "$app/Contents/MacOS/"* "$app/Contents/Frameworks/"*; do
  otool -l "$exe" | awk '/cmd LC_RPATH/{r=1} r&&/ path /{print $2; r=0}' | sort | uniq -d | while read -r dup; do
    while [ "$(otool -l "$exe" | awk -v p="$dup" '/cmd LC_RPATH/{r=1} r&&/ path /{if ($2==p) n++; r=0} END{print n+0}')" -gt 1 ]; do
      install_name_tool -delete_rpath "$dup" "$exe"
    done
  done
done

if [ -d "$out_dir/tools" ]; then
  mkdir -p "$app/Contents/Resources/tools"
  cp "$out_dir/tools/deno" "$app/Contents/Resources/tools/"
  cp -R "$out_dir/tools/ytdlp" "$app/Contents/Resources/tools/"
fi

# Минимальная версия macOS — максимум из LC_BUILD_VERSION всех исполняемых файлов и библиотек:
# бинарные пакеты Homebrew собраны под версию ОС сборочной машины.
min_os=$(for f in "$app/Contents/MacOS/"* "$app/Contents/Frameworks/"*; do
  otool -l "$f" 2>/dev/null | awk '/LC_BUILD_VERSION/{b=1} b&&/minos/{print $2; b=0}'
done | sort -V | tail -1)
min_os=${min_os:-11.0}

cat > "$app/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>PshonHub</string>
  <key>CFBundleDisplayName</key><string>PshonHub</string>
  <key>CFBundleIdentifier</key><string>app.pshonhub.client</string>
  <key>CFBundleVersion</key><string>${version}</string>
  <key>CFBundleShortVersionString</key><string>${version}</string>
  <key>CFBundleExecutable</key><string>PshonHub</string>
  <key>CFBundleIconFile</key><string>PshonHub</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>LSMinimumSystemVersion</key><string>${min_os}</string>
  <key>LSArchitecturePriority</key><array><string>${arch}</string></array>
  <key>NSHighResolutionCapable</key><true/>
  <key>CFBundleURLTypes</key>
  <array><dict>
    <key>CFBundleURLName</key><string>PshonHub invite</string>
    <key>CFBundleURLSchemes</key><array><string>pshonhub</string></array>
  </dict></array>
</dict>
</plist>
EOF

# Подпись после всех изменений: сначала вложенные файлы, затем бандл.
# PH_CODESIGN_IDENTITY — постоянный (самоподписанный) сертификат проекта, SHA-1 или имя в связке
# ключей; без него — ad-hoc. Ad-hoc подпись macOS опознаёт только по хешу кода, поэтому разрешения
# («Полный доступ к диску» для входа YouTube из браузера) терялись после каждого обновления;
# с постоянным сертификатом требование подписи — идентификатор + сертификат, одно для всех сборок.
# Подписи Developer ID и нотаризации нет — Gatekeeper потребует подтверждения при первом запуске.
# Сборка-каталог yt-dlp уже подписана своими авторами (в ней есть Python.framework, который
# нельзя переподписать как отдельный файл) — её не трогаем, бандл запечатает её как ресурс.
# PH_CODESIGN_KEYCHAIN — связка ключей с сертификатом, если её нет в списке поиска.
identity=${PH_CODESIGN_IDENTITY:--}
sign=(codesign --force --sign "$identity")
if [ -n "${PH_CODESIGN_KEYCHAIN:-}" ]; then
  sign+=(--keychain "$PH_CODESIGN_KEYCHAIN")
fi
sign_paths=("$app/Contents/Frameworks")
if [ -d "$app/Contents/Resources/tools" ]; then
  sign_paths+=("$app/Contents/Resources/tools")
fi
find "${sign_paths[@]}" -path "$app/Contents/Resources/tools/ytdlp" -prune \
  -o -type f -print | while IFS= read -r f; do
  "${sign[@]}" "$f"
done
"${sign[@]}" "$app/Contents/MacOS/pshonhub-probe"
"${sign[@]}" "$app/Contents/MacOS/pshonhub-updater"
"${sign[@]}" "$app"
codesign --verify --deep --strict "$app"
codesign --display --requirements - "$app" 2>&1 | grep "designated"

archive="PshonHub-${version}-macos-${arch}.zip"
(cd "$out_dir" && rm -f "$archive" && ditto -c -k --keepParent PshonHub.app "$archive")
echo "macOS ${min_os}+ (${arch}): $out_dir/$archive"
