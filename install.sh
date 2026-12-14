#!/bin/sh
set -eu

case "$(uname -s)" in
  Darwin|Linux) ;;
  *) echo 'Use install.ps1 on Windows.' >&2; exit 1 ;;
esac
command -v cmake >/dev/null || { echo 'CMake 3.20+ required.' >&2; exit 1; }
if ! command -v curl >/dev/null 2>&1; then
  printf '%s\n' 'curl is required to download kpop.' >&2
  exit 1
fi

source_url=${TERMINAL_ACTIVITY_SOURCE_URL:-https://github.com/biaobiaobiao108/terminal-activity/archive/refs/heads/main.tar.gz}
install_dir=${TERMINAL_ACTIVITY_INSTALL_DIR:-"$HOME/.local/bin"}
tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/kpop.XXXXXXXX")
trap 'rm -rf "$tmp_dir"' EXIT HUP INT TERM
printf '%s\n' 'Downloading kpop…'
curl -fsSL "$source_url" -o "$tmp_dir/source.tar.gz"
mkdir "$tmp_dir/source"
tar -xzf "$tmp_dir/source.tar.gz" -C "$tmp_dir/source" --strip-components 1
printf '%s\n' 'Building kpop (this may take a minute)…'
cmake -S "$tmp_dir/source" -B "$tmp_dir/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build "$tmp_dir/build" --parallel
mkdir -p "$install_dir"
install -m 755 "$tmp_dir/build/kpop" "$install_dir/kpop"
printf '\nInstalled %s/kpop\n' "$install_dir"
case ":$PATH:" in
  *":$install_dir:"*) ;;
  *) printf 'Add %s to your PATH, then run kpop.\n' "$install_dir" ;;
esac
