#!/usr/bin/env bash
# Переносимый архив клиента для Linux: исполняемые файлы, библиотеки (libmpv, FFmpeg, SDL3,
# Boost, OpenSSL, libwebp и их зависимости), ресурсы, инструменты (yt-dlp, deno) и скрипт запуска.
# Системными остаются glibc, API графики (OpenGL/EGL/Vulkan/VA-API), X11/Wayland, ALSA и
# fontconfig — они должны соответствовать системе и драйверам пользователя.
# Поэтому архив работает на дистрибутивах с glibc не старее, чем на сборочной машине.
# Инструменты берутся из <результат>/tools (scripts/fetch-tools.sh).
# Использование: scripts/package-linux.sh <каталог сборки> <каталог результата>
set -euo pipefail

build_dir=$(cd "${1:?build dir}" && pwd)
out_dir=$(mkdir -p "${2:?output dir}" && cd "$2" && pwd)
root=$(cd "$(dirname "$0")/.." && pwd)
python3 "$root/verify_sdk.py" subprojects --check-build "$build_dir"
version=$(grep -m1 "version :" "$root/meson.build" | sed -E "s/.*'([^']+)'.*/\1/")
arch=$(uname -m)
name="PshonHub-${version}-linux-${arch}"
dest="$out_dir/$name"

rm -rf "$dest"
mkdir -p "$dest/bin" "$dest/lib" "$dest/share/pshonhub" "$dest/share/applications"
cp "$build_dir/src/app/pshonhub" "$build_dir/src/app/pshonhub-probe" "$build_dir/src/app/pshonhub-updater" "$dest/bin/"
cp -r "$root/assets/fonts" "$root/assets/icons" "$root/assets/sounds" "$dest/share/pshonhub/"
mkdir -p "$dest/share/pshonhub/licenses"
cp "$root/LICENSES.md" "$root/third_party/notices/"*.txt "$dest/share/pshonhub/licenses/"
if [ -d "$out_dir/tools" ]; then
  mkdir -p "$dest/share/pshonhub/tools"
  cp "$out_dir/tools/deno" "$dest/share/pshonhub/tools/"
  cp -R "$out_dir/tools/ytdlp" "$dest/share/pshonhub/tools/"
fi

# Библиотеки, которые нельзя брать с собой: они должны совпадать с системой пользователя —
# C-библиотека, всё, что связано с драйверами графики, сеанс X11/Wayland, ALSA и fontconfig
# (их конфигурация и модули лежат в системе). Остальное (в т.ч. libdecor, PipeWire, JACK,
# PulseAudio, xkbcommon) кладём в пакет: на многих системах этих библиотек нет.
is_system_lib() {
  case "$1" in
    ld-linux*|libc.so*|libm.so*|libdl.so*|libpthread.so*|librt.so*|libresolv.so*|libutil.so*) return 0 ;;
    libGL.so*|libGLX*|libGLdispatch*|libEGL*|libOpenGL*|libGLES*|libgbm*|libdrm*|libvulkan*) return 0 ;;
    libva.so*|libva-*|libvdpau*) return 0 ;;
    libX11*|libxcb*|libXext*|libXau*|libXdmcp*|libwayland-*) return 0 ;;
    libasound*|libfontconfig*|libfreetype*|libexpat*|libz.so*|libgcc_s*) return 0 ;;
  esac
  return 1
}

for bin in "$dest"/bin/*; do
  ldd "$bin" | awk '/=> \//{print $3}'
done | sort -u | while read -r lib; do
  base=$(basename "$lib")
  if ! is_system_lib "$base"; then
    cp -L "$lib" "$dest/lib/$base"
  fi
done

# Скрипт запуска: свои библиотеки — первыми в пути поиска.
for exe in pshonhub pshonhub-probe; do
  cat > "$dest/$exe" <<'EOF'
#!/bin/sh
here=$(dirname "$(readlink -f "$0")")
export LD_LIBRARY_PATH="$here/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$here/bin/$(basename "$0")" "$@"
EOF
  chmod +x "$dest/$exe"
done

cat > "$dest/share/applications/pshonhub.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=PshonHub
Comment=Синхронный совместный просмотр видео
Exec=pshonhub %u
Icon=pshonhub
Categories=AudioVideo;Video;Player;Network;
MimeType=x-scheme-handler/pshonhub;
Terminal=false
EOF

glibc=$(objdump -T "$dest"/bin/* "$dest"/lib/* 2>/dev/null | grep -oE 'GLIBC_[0-9.]+' | sort -V | tail -1)
echo "$glibc" > "$dest/REQUIRES_GLIBC"
(cd "$out_dir" && tar -czf "$name.tar.gz" "$name")
echo "Готово: $out_dir/$name.tar.gz ($(ls "$dest/lib" | wc -l) библиотек, требуется ${glibc:-?})"
