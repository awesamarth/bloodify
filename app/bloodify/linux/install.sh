#!/bin/sh
# Puts Bloodify into ~/.local, for you alone: no root needed. `./install.sh remove` takes it away again and leaves your settings.
set -e
cd "$(dirname "$0")"
data=${XDG_DATA_HOME:-$HOME/.local/share}; lib=$HOME/.local/lib/bloodify; bin=$HOME/.local/bin
rm -rf "$lib"; rm -f "$bin/bloodify" "$data/applications/bloodify.desktop" "$data/icons/hicolor/256x256/apps/bloodify.png"
[ "$1" = remove ] && { echo "Bloodify is removed. Settings are still in ~/.config/bloodify, songs in ~/.cache/bloodify."; exit; }
mkdir -p "$lib" "$bin" "$data/applications" "$data/icons/hicolor/256x256/apps"
cp -R bloodify libwgpu_native.so share NOTICES.txt "$lib/"
ln -s "$lib/bloodify" "$bin/bloodify"
sed "s|^Exec=.*|Exec=\"$lib/bloodify\"|" bloodify.desktop > "$data/applications/bloodify.desktop"
cp bloodify.png "$data/icons/hicolor/256x256/apps/"
miss=$(ldd "$lib/bloodify" | awk '/not found/ { print $1 }')
[ -z "$miss" ] || { echo "These libraries are missing:"; echo "$miss"; echo "On Arch and Omarchy: sudo pacman -S --needed libpulse harfbuzz fontconfig freetype2 wayland libxcb libxkbcommon dbus"; }
for p in ffmpeg ffprobe xdg-open; do command -v $p > /dev/null || echo "Not found: $p. On Arch and Omarchy: sudo pacman -S ffmpeg xdg-utils"; done
echo "Bloodify is installed. Start it from the app launcher, or with: $bin/bloodify"
