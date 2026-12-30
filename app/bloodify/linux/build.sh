#!/bin/bash
# Makes out/bloodify-linux-x86_64.tar.gz. Needs Blood 0.0.23, clang 19 or later, and wgpu-native v29 in /usr/local (or $WGPU
# for its unpacked folder, for the library that is packed). On Arch: pacman -S clang patchelf libpulse harfbuzz fontconfig wayland libxcb libxkbcommon dbus curl
set -e
cd "$(dirname "$0")/../../.."; source env.sh
to=out/bloodify-linux; rm -rf $to; mkdir -p $to/share/fonts
blood build --release --opt 2 --lto full bloodify.main -o $to/bloodify
strip $to/bloodify; patchelf --set-rpath '$ORIGIN' $to/bloodify
cp "${WGPU:-/usr/local}/lib/libwgpu_native.so" $to/; strip --strip-unneeded $to/libwgpu_native.so
cp app/bloodify/linux/fonts/*.ttf $to/share/fonts/
{ cat NOTICE; for f in LICENSE librespot/NOTICE vorbis/NOTICE app/bloodify/NOTICE app/bloodify/fonts/*-OFL.txt app/bloodify/linux/fonts/Phosphor-MIT.txt licenses/*; do printf '\n\n======== %s ========\n\n' "$f"; cat "$f"; done
  printf '\n\nThe letters of other scripts are from the Noto fonts (Copyright The Noto Project Authors), under the SIL Open Font License above.\nwgpu-native (Copyright The gfx-rs developers) is under the MIT and Apache 2.0 licences.\n'; } > $to/NOTICES.txt
cp app/bloodify/linux/{install.sh,bloodify.desktop,bloodify.png} $to/; chmod +x $to/install.sh
tar -C out -czf out/bloodify-linux-x86_64.tar.gz bloodify-linux
ls -la out/bloodify-linux-x86_64.tar.gz
