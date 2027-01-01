#!/usr/bin/env bash
# Build a local, self-contained preview. It never starts the ssg daemon.
set -euo pipefail
cd "$(dirname "$0")/../.."
out="${SSG_DEMO_OUT:-$PWD/build/preview}"
mkdir -p "$out"
tmp=$(mktemp -d "$out/stage.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
target="$(uname -m)-apple-macosx14.0"
for view in access_view menu_header; do
  xcrun clang++ -target "$target" -fobjc-arc -c "src/platform/$view.mm" -o "$tmp/$view.o"
done
app="$tmp/SSG Demo.app"
mkdir -p "$app/Contents/"{MacOS,Resources}
cp packaging/ssg.icns "$app/Contents/Resources/"
cat >"$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>SSG Demo</string>
  <key>CFBundleDisplayName</key><string>SSG Demo</string>
  <key>CFBundleIdentifier</key><string>dev.ssg.demo</string>
  <key>CFBundleExecutable</key><string>SSGDemo</string>
  <key>CFBundleIconFile</key><string>ssg.icns</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>0.2.3-demo</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>14.0</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST
if [[ ${1:-} == --test ]]; then
  # Reproduce launchd starting the installed app through bin/ssg.
  plutil -replace CFBundleIdentifier -string dev.ssg.demo.tests "$app/Contents/Info.plist"
  xcrun swiftc -lc++ -swift-version 6 -warnings-as-errors -target "$target" \
    -import-objc-header examples/ui-demo/Bridge.h examples/ui-demo/Simulation.swift \
    examples/ui-demo/tests/main.swift "$tmp/access_view.o" "$tmp/menu_header.o" -o "$app/Contents/MacOS/SSGDemo"
  mkdir "$tmp/bin"
  ln -s "../SSG Demo.app/Contents/MacOS/SSGDemo" "$tmp/bin/ssg"
  "$app/Contents/MacOS/SSGDemo"
  "$tmp/bin/ssg"
  exit
fi
if xcrun --find actool >/dev/null 2>&1; then
  xcrun actool examples/ui-demo/Assets.xcassets --compile "$app/Contents/Resources" \
    --platform macosx --target-device mac --minimum-deployment-target 14.0 \
    --accent-color AccentColor --output-partial-info-plist "$tmp/accent.plist" >/dev/null
  plutil -insert NSAccentColorName -string AccentColor "$app/Contents/Info.plist"
fi
xcrun swiftc -lc++ -swift-version 6 -O -warnings-as-errors -target "$target" \
  -import-objc-header examples/ui-demo/Bridge.h examples/ui-demo/*.swift "$tmp/access_view.o" "$tmp/menu_header.o" \
  -o "$app/Contents/MacOS/SSGDemo"
codesign --force --sign - --options runtime --timestamp=none "$app"
codesign --verify --strict "$app"
if [[ -e "$out/SSG Demo.app" ]]; then
  [[ $(plutil -extract CFBundleIdentifier raw "$out/SSG Demo.app/Contents/Info.plist") == dev.ssg.demo ]]
  mv "$out/SSG Demo.app" "$tmp/previous.app"
fi
mv "$app" "$out/"
echo "$out/SSG Demo.app"
