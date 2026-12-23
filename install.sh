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

# Resolve the latest release tag at install time; no version is kept in this repo.
release_tag=${TERMINAL_ACTIVITY_RELEASE_TAG:-}
version=dev
if [ -z "$release_tag" ] && [ -z "${TERMINAL_ACTIVITY_SOURCE_URL:-}" ]; then
  release_url=$(curl -fsSLI -o /dev/null -w '%{url_effective}' https://github.com/biaobiaobiao108/terminal-activity/releases/latest) || { printf '%s\n' 'Cannot resolve the latest release.' >&2; exit 1; }
  release_tag=${release_url##*/tag/}
fi
case "$release_tag" in
  v*) version=${release_tag#v} ;;
  "") ;;
  *) printf '%s\n' "Invalid release tag: $release_tag" >&2; exit 1 ;;
esac
source_url=${TERMINAL_ACTIVITY_SOURCE_URL:-https://github.com/biaobiaobiao108/terminal-activity/releases/download/$release_tag/kpop-$release_tag-source.tar.gz}
install_dir=${TERMINAL_ACTIVITY_INSTALL_DIR:-"$HOME/.local/bin"}
tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/kpop.XXXXXXXX")
trap 'rm -rf "$tmp_dir"' EXIT HUP INT TERM
printf '%s\n' 'Downloading kpop…'
curl -fsSL "$source_url" -o "$tmp_dir/source.tar.gz"
if [ -z "${TERMINAL_ACTIVITY_SOURCE_URL:-}" ]; then
  curl -fsSL "https://github.com/biaobiaobiao108/terminal-activity/releases/download/$release_tag/SHA256SUMS" -o "$tmp_dir/SHA256SUMS"
  expected=$(awk -v f="kpop-$release_tag-source.tar.gz" '$2 == f {print $1}' "$tmp_dir/SHA256SUMS")
  if [ -z "$expected" ]; then echo 'SHA256SUMS has no entry for the source archive.' >&2; exit 1; fi
  actual=$(sha256sum "$tmp_dir/source.tar.gz" 2>/dev/null || shasum -a 256 "$tmp_dir/source.tar.gz")
  case "$actual" in "$expected "*) ;; *) echo 'Checksum mismatch for the kpop source archive.' >&2; exit 1 ;; esac
fi
mkdir "$tmp_dir/source"
tar -xzf "$tmp_dir/source.tar.gz" -C "$tmp_dir/source" --strip-components 1
printf '%s\n' 'Building kpop (this may take a minute)…'
# BUILD_TESTING stays off: the test suite runs in CI and install.ps1.
cmake -S "$tmp_dir/source" -B "$tmp_dir/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF "-DKPOP_VERSION=$version"
cmake --build "$tmp_dir/build" --parallel
mkdir -p "$install_dir"
tmp_bin="$install_dir/.kpop.tmp.$$"
install -m 755 "$tmp_dir/build/kpop" "$tmp_bin"
mv -f "$tmp_bin" "$install_dir/kpop"
printf '\nInstalled %s (%s)\n' "$install_dir/kpop" "$version"
case ":$PATH:" in
  *":$install_dir:"*) ;;
  *) printf 'Add %s to your PATH, then run kpop.\n' "$install_dir" ;;
esac
