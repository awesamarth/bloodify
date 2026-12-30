#!/bin/bash
# Packs out/Bloodify.app, as build.sh left it, for others: a zip and a disk image that keep the signature, and checksums.
#   app/bloodify/release.sh [APP]
set -e
cd "$(dirname "$0")/../.."; app=${1:-out/Bloodify.app}
codesign --verify --strict --deep "$app"
version=$(/usr/libexec/PlistBuddy -c 'Print CFBundleShortVersionString' "$app/Contents/Info.plist")
[ -s "$app/Contents/Resources/NOTICES.txt" ] || { echo "the licences are missing: build it again"; exit 1; }
if strings - "$app/Contents/MacOS/Bloodify" | grep -q "$HOME"; then echo "it names a folder of this Mac"; exit 1; fi
if otool -L "$app/Contents/MacOS/Bloodify" | tail -n +2 | grep -v "^	/System/\|^	/usr/lib/"; then echo "it needs libraries that others don't have"; exit 1; fi
dir=out/release; name=Bloodify-$version-arm64.zip; mkdir -p $dir; rm -f "$dir/$name" "$dir/$name.sha256"
# Without this Mac's marks on the files; under the name it is meant to have.
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
ditto --norsrc --noextattr --noqtn "$app" "$tmp/Bloodify.app"
ditto -c -k --norsrc --keepParent "$tmp/Bloodify.app" "$dir/$name"
(cd $dir && shasum -a 256 "$name" > "$name.sha256")
# As it will be unpacked elsewhere.
ditto -x -k "$dir/$name" "$tmp/x"; codesign --verify --strict --deep "$tmp/x/Bloodify.app"
ls -l "$dir/$name" | awk '{print $9, $5, "bytes"}'; cat "$dir/$name.sha256"

# The same app beside a way into the Applications folder, in a window with a picture; dmg/make.py draws it.
image=${name%.zip}.dmg; mkdir "$tmp/image"; mv "$tmp/x/Bloodify.app" "$tmp/image/"; ln -s /Applications "$tmp/image/Applications"
mkdir "$tmp/image/.background"; cp app/bloodify/dmg/background.jpg "$tmp/image/.background/"; cp app/bloodify/dmg/DS_Store "$tmp/image/.DS_Store"
rm -f "$dir/$image" "$dir/$image.sha256"
hdiutil create -quiet -volname Bloodify -srcfolder "$tmp/image" -fs HFS+ -format ULFO "$dir/$image"
hdiutil verify -quiet "$dir/$image"
(cd $dir && shasum -a 256 "$image" > "$image.sha256")
ls -l "$dir/$image" | awk '{print $9, $5, "bytes"}'; cat "$dir/$image.sha256"
