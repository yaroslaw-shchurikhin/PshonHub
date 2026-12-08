#!/usr/bin/env bash
# Свой раннер GitHub Actions на Mac для сборки macOS по тегу (docs/releases.md, «Свой раннер macOS»).
# Раннер работает от отдельной обычной учётной записи (не администратора): задача сборки не видит файлов,
# ключей и сессий владельца Mac. Homebrew владельца ей доступен только для чтения — зависимости сборки
# ставит владелец (`brew install meson ninja cmake mpv ffmpeg sdl3 boost nlohmann-json openssl webp
# dylibbundler`).
#
# Запускать от своей учётной записи, без sudo: sudo спрашивается только для шагов от имени раннера, а
# токен регистрации берётся через `gh` владельца. Пароль новой учётной записи задаёте вы.
# Использование: scripts/setup-macos-runner.sh [учётная-запись]
set -euo pipefail

user=${1:-ghrunner}
# Официальная сборка actions/runner и её SHA-256 из описания выпуска на GitHub.
version=2.338.2
sha256=25a065af409ffa317ab4d5a3b614dd15fc9c40f2172bc1b35a1b1258e919a388
label=pshonhub-release
dir="/Users/$user/actions-runner"

if [ "$(id -u)" -eq 0 ]; then
    echo "Запускайте без sudo: токен регистрации берётся через gh вашей учётной записи" >&2
    exit 1
fi
if [ "$(uname -m)" != arm64 ]; then
    echo "Нужен Mac на Apple Silicon: задача сборки — macOS ARM64" >&2
    exit 1
fi
repo=$(gh repo view --json nameWithOwner --jq .nameWithOwner)

if ! id "$user" >/dev/null 2>&1; then
    echo "Создаётся обычная учётная запись «${user}» (не администратор). Задайте ей пароль."
    sudo sysadminctl -addUser "$user" -fullName "GitHub Actions runner" -password -
    sudo createhomedir -c -u "$user" >/dev/null
fi
if dseditgroup -o checkmember -m "$user" admin >/dev/null 2>&1; then
    echo "«${user}» — администратор: раннеру нужна обычная учётная запись" >&2
    exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
archive="$tmp/actions-runner.tar.gz"
curl -fsSL -o "$archive" \
    "https://github.com/actions/runner/releases/download/v$version/actions-runner-osx-arm64-$version.tar.gz"
echo "$sha256  $archive" | shasum -a 256 -c -

sudo mkdir -p "$dir"
sudo tar xzf "$archive" -C "$dir"
sudo chown -R "$user:staff" "$dir"

# Токен регистрации живёт час и нужен только здесь; в выводе не показывается.
token=$(gh api -X POST "repos/$repo/actions/runners/registration-token" --jq .token)
name="$(scutil --get LocalHostName)-pshonhub"
sudo -u "$user" -H bash -c 'cd "$1" && ./config.sh --unattended --replace --url "https://github.com/$2" \
    --token "$3" --name "$4" --labels "$5"' _ "$dir" "$repo" "$token" "$name" "$label"

# Окружение задачи: Homebrew владельца (только чтение), без автообновления brew.
printf '%s\n' "/opt/homebrew/bin:/opt/homebrew/sbin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin" |
    sudo -u "$user" tee "$dir/.path" >/dev/null
printf '%s\n' "LANG=en_US.UTF-8" "HOMEBREW_NO_AUTO_UPDATE=1" "HOMEBREW_NO_ANALYTICS=1" |
    sudo -u "$user" tee "$dir/.env" >/dev/null

# Служба — агент запуска учётной записи раннера: самотест открывает окна, поэтому нужен её сеанс.
sudo -u "$user" -H bash -c 'cd "$1" && ./svc.sh install' _ "$dir"

cat <<EOF

Раннер «${name}» зарегистрирован в $repo с меткой «${label}».
Осталось:
  1. Войдите в учётную запись «${user}» (меню быстрой смены пользователей) и вернитесь в свою —
     раннер запустится при входе и будет работать, пока сеанс «${user}» открыт.
  2. После перезагрузки Mac войдите в «${user}» снова. Mac не должен уходить в сон во время выпуска.
Проверка: gh api repos/$repo/actions/runners --jq '.runners[] | "\(.name) \(.status)"'
EOF
