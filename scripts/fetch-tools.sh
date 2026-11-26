#!/usr/bin/env bash
# Загрузка внешних инструментов для поставки вместе с приложением:
# официальные сборки yt-dlp и deno, обе с проверкой SHA-256 по файлам контрольных сумм релизов.
# Использование: scripts/fetch-tools.sh <macos|linux|windows> <каталог>
set -euo pipefail

os=${1:?os}
dir=${2:?dir}
mkdir -p "$dir"
arch=$(uname -m)

# yt-dlp — сборка-каталог (исполняемый файл + _internal): однофайловая распаковывает себя при
# каждом запуске, а это секунды на каждое добавление видео.
case "$os" in
  macos)   ytdlp=yt-dlp_macos;  deno="deno-$( [ "$arch" = arm64 ] && echo aarch64 || echo x86_64 )-apple-darwin.zip" ;;
  linux)   ytdlp=$( [ "$arch" = aarch64 ] && echo yt-dlp_linux_aarch64 || echo yt-dlp_linux ); deno="deno-${arch}-unknown-linux-gnu.zip" ;;
  windows) ytdlp=yt-dlp_win;    deno="deno-x86_64-pc-windows-msvc.zip" ;;
  *) echo "unknown os $os" >&2; exit 2 ;;
esac

base=https://github.com/yt-dlp/yt-dlp/releases/latest/download
curl -fsSL -o "$dir/SHA2-256SUMS" "$base/SHA2-256SUMS"
curl -fsSL -o "$dir/$ytdlp.zip" "$base/$ytdlp.zip"
expected=$(grep " $ytdlp.zip\$" "$dir/SHA2-256SUMS" | cut -d' ' -f1)
actual=$( (sha256sum "$dir/$ytdlp.zip" 2>/dev/null || shasum -a 256 "$dir/$ytdlp.zip") | cut -d' ' -f1)
[ -n "$expected" ] && [ "$expected" = "$actual" ] || { echo "yt-dlp checksum mismatch" >&2; exit 1; }
rm -rf "$dir/ytdlp"
mkdir -p "$dir/ytdlp"
(cd "$dir/ytdlp" && unzip -q "../$ytdlp.zip")
rm "$dir/$ytdlp.zip" "$dir/SHA2-256SUMS"
exe=$( [ "$os" = windows ] && echo yt-dlp.exe || echo "$ytdlp" )
[ -f "$dir/ytdlp/$exe" ] || { echo "no $exe in $ytdlp.zip" >&2; exit 1; }
chmod +x "$dir/ytdlp/$exe"

deno_base=https://github.com/denoland/deno/releases/latest/download
curl -fsSL -o "$dir/deno.zip" "$deno_base/$deno"
# Формат файла суммы различается по платформам (sha256sum или таблица PowerShell в верхнем
# регистре) — берём первую 64-символьную hex-строку.
expected=$(curl -fsSL "$deno_base/$deno.sha256sum" | tr -d '\r' | grep -oiE '[0-9a-f]{64}' | head -1 | tr 'A-F' 'a-f')
actual=$( (sha256sum "$dir/deno.zip" 2>/dev/null || shasum -a 256 "$dir/deno.zip") | cut -d' ' -f1)
[ -n "$expected" ] && [ "$expected" = "$actual" ] || { echo "deno checksum mismatch" >&2; exit 1; }
(cd "$dir" && unzip -oq deno.zip && rm deno.zip)
echo "Инструменты в $dir"
