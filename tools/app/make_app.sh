#!/bin/sh
# Builds gtarun and installs "GTA Plus.app" (game/sa_plus) into ~/Applications, or the given directory.
set -e
repo=$(cd "$(dirname "$0")/../.." && pwd)
dest=${1:-$HOME/Applications}
app="$dest/GTA Plus.app"
cmake --build "$repo/build" --target gtarun

tmp=$(mktemp -d)
swift "$repo/tools/app/icon.swift" "$tmp/icon.png"
mkdir "$tmp/AppIcon.iconset"
for s in 16 32 128 256 512; do
    sips -z $s $s "$tmp/icon.png" --out "$tmp/AppIcon.iconset/icon_${s}x${s}.png" >/dev/null
    sips -z $((s * 2)) $((s * 2)) "$tmp/icon.png" --out "$tmp/AppIcon.iconset/icon_${s}x${s}@2x.png" >/dev/null
done

rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
iconutil -c icns "$tmp/AppIcon.iconset" -o "$app/Contents/Resources/AppIcon.icns"
rm -rf "$tmp"

# gtarun runs from inside the bundle so macOS gives its window the app's icon; it finds DXVK next to itself.
cp -p "$repo/build/gtarun" "$app/Contents/MacOS/gtarun"
ln -s "$repo/build/dxvk" "$app/Contents/MacOS/dxvk"

cat > "$app/Contents/MacOS/launch" <<SH
#!/bin/sh
here=\$(dirname "\$0")
[ "$repo/build/gtarun" -nt "\$here/gtarun" ] && cp -p "$repo/build/gtarun" "\$here/gtarun"
cd "$repo"
exec "\$here/gtarun" game/sa_plus/gta_sa.exe >"\$HOME/Library/Logs/GTA Plus.log" 2>&1
SH
chmod +x "$app/Contents/MacOS/launch"

cat > "$app/Contents/Info.plist" <<PL
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>GTA Plus</string>
  <key>CFBundleDisplayName</key><string>GTA Plus</string>
  <key>CFBundleIdentifier</key><string>local.gtarun.sa-plus</string>
  <key>CFBundleExecutable</key><string>launch</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.action-games</string>
  <key>LSMinimumSystemVersion</key><string>14.0</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PL
touch "$app"
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$app"
echo "$app"
