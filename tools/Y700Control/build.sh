#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build Y700Control.app (arm64 macOS 26/27 Liquid Glass Companion Suite)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="${1:-$SCRIPT_DIR/out}"
APP="$OUT_DIR/Y700Control.app"
SDK="$(xcrun --sdk macosx --show-sdk-path)"

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

swiftc -parse-as-library \
  -target arm64-apple-macos26.0 \
  -sdk "$SDK" \
  -O \
  -framework AppKit \
  -framework SwiftUI \
  -framework SystemConfiguration \
  "$SCRIPT_DIR/Y700Control.swift" \
  -o "$APP/Contents/MacOS/Y700Control"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>zh_CN</string>
  <key>CFBundleExecutable</key><string>Y700Control</string>
  <key>CFBundleIdentifier</key><string>org.baldur.Y700Control</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>Y700Control</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0.0</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>26.0</string>
  <key>LSUIElement</key><true/>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST

codesign --force --deep --sign - --pagesize 4096 "$APP"
echo "Built $APP ($(du -sh "$APP" | awk '{print $1}'))"
