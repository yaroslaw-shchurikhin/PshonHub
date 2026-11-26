#!/usr/bin/env bash
# Загрузка внешних инструментов для поставки вместе с приложением:
# официальная standalone-сборка yt-dlp (с проверкой SHA-256) и deno.
# Использование: scripts/fetch-tools.sh <macos|linux|windows> <каталог>
set -euo pipefail

os=${1:?os}
dir=${2:?dir}
mkdir -p "$dir"
arch=$(uname -m)

case "$os" in
  macos)   ytdlp=yt-dlp_macos;  deno="deno-$( [ "$arch" = arm64 ] && echo aarch64 || echo x86_64 )-apple-darwin.zip" ;;
  linux)   ytdlp=$( [ "$arch" = aarch64 ] && echo yt-dlp_linux_aarch64 || echo yt-dlp_linux ); deno="deno-${arch}-unknown-linux-gnu.zip" ;;
  windows) ytdlp=yt-dlp.exe;    deno="deno-x86_64-pc-windows-msvc.zip" ;;
  *) echo "unknown os $os" >&2; exit 2 ;;
esac

base=https://github.com/yt-dlp/yt-dlp/releases/latest/download
curl -fsSL -o "$dir/SHA2-256SUMS" "$base/SHA2-256SUMS"
curl -fsSL -o "$dir/$ytdlp" "$base/$ytdlp"
expected=$(grep " $ytdlp\$" "$dir/SHA2-256SUMS" | cut -d' ' -f1)
actual=$( (sha256sum "$dir/$ytdlp" 2>/dev/null || shasum -a 256 "$dir/$ytdlp") | cut -d' ' -f1)
[ "$expected" = "$actual" ] || { echo "yt-dlp checksum mismatch" >&2; exit 1; }
rm "$dir/SHA2-256SUMS"
target_name=$( [ "$os" = windows ] && echo yt-dlp.exe || echo yt-dlp )
[ "$ytdlp" = "$target_name" ] || mv "$dir/$ytdlp" "$dir/$target_name"
chmod +x "$dir/$target_name"

curl -fsSL -o "$dir/deno.zip" "https://github.com/denoland/deno/releases/latest/download/$deno"
(cd "$dir" && unzip -oq deno.zip && rm deno.zip)
echo "Инструменты в $dir"
