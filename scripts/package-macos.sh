#!/usr/bin/env bash
# Сборка PshonHub.app: исполняемый файл, ресурсы, все динамические библиотеки
# (libmpv, FFmpeg, SDL3 и их зависимости) внутри бандла. Требует dylibbundler.
# Использование: scripts/package-macos.sh <каталог сборки> <каталог результата>
set -euo pipefail

build_dir=${1:?build dir}
out_dir=${2:?output dir}
root=$(cd "$(dirname "$0")/.." && pwd)
version=$(grep -m1 "version :" "$root/meson.build" | sed -E "s/.*'([^']+)'.*/\1/")

app="$out_dir/PshonHub.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources" "$app/Contents/Frameworks"

cp "$build_dir/src/app/pshonhub" "$app/Contents/MacOS/PshonHub"
cp "$build_dir/src/app/pshonhub-probe" "$app/Contents/MacOS/"
cp -R "$root/assets/fonts" "$app/Contents/Resources/"

cat > "$app/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>PshonHub</string>
  <key>CFBundleIdentifier</key><string>app.pshonhub.client</string>
  <key>CFBundleVersion</key><string>${version}</string>
  <key>CFBundleShortVersionString</key><string>${version}</string>
  <key>CFBundleExecutable</key><string>PshonHub</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>LSMinimumSystemVersion</key><string>12.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>CFBundleURLTypes</key>
  <array><dict>
    <key>CFBundleURLName</key><string>PshonHub invite</string>
    <key>CFBundleURLSchemes</key><array><string>pshonhub</string></array>
  </dict></array>
</dict>
</plist>
EOF

# Перенос зависимостей в Frameworks и переписывание install names.
dylibbundler -od -b -x "$app/Contents/MacOS/PshonHub" -x "$app/Contents/MacOS/pshonhub-probe" \
  -d "$app/Contents/Frameworks" -p @executable_path/../Frameworks/

# yt-dlp (официальная standalone-сборка, Unlicense) и deno (MIT) кладутся в Resources/tools,
# если заранее скачаны в dist/tools (см. docs/dependencies.md).
if [ -d "$out_dir/tools" ]; then
  mkdir -p "$app/Contents/Resources/tools"
  cp "$out_dir/tools/"* "$app/Contents/Resources/tools/"
fi

# Ad-hoc подпись (для распространения нужна подпись Developer ID и нотаризация).
codesign --force --deep --sign - "$app"

(cd "$out_dir" && zip -qry "PshonHub-${version}-macos-$(uname -m).zip" PshonHub.app)
echo "Готово: $out_dir/PshonHub-${version}-macos-$(uname -m).zip"
