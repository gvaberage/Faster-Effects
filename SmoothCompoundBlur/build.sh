#!/bin/zsh
# Builds SmoothCompoundBlur.plugin (universal arm64 + x86_64) without Xcode.
set -e
cd "${0:A:h}"
SDK=${AE_SDK:-$HOME/Developer/AESDK/AdobeAfterEffectsSDK_26.5_MacOS/Examples}
OUT=build/SmoothCompoundBlur.plugin
INC=(-I$SDK/Headers -I$SDK/Headers/SP -I$SDK/Util -I$SDK/Resources)

rm -rf $OUT
mkdir -p $OUT/Contents/MacOS $OUT/Contents/Resources

clang++ -std=c++17 -O3 -ffast-math -fvisibility=hidden -bundle \
  -arch arm64 -arch x86_64 -mmacosx-version-min=11.0 \
  $INC SmoothCompoundBlur.cpp SmoothCompoundBlur_Metal.mm \
  -framework Metal -framework Foundation \
  -o $OUT/Contents/MacOS/SmoothCompoundBlur

Rez -d __MACH__ -d AE_OS_MAC -useDF -i $SDK/Headers -i $SDK/Resources \
  -isysroot "$(xcrun --show-sdk-path)" \
  -o $OUT/Contents/Resources/SmoothCompoundBlur.rsrc SmoothCompoundBlurPiPL.r

cp Info.plist $OUT/Contents/Info.plist
printf 'eFKTFXTC' > $OUT/Contents/PkgInfo
codesign --force --sign - $OUT
echo "Built $OUT"

# keep a ready-to-install copy next to the sources
rm -rf SmoothCompoundBlur.plugin
cp -R $OUT SmoothCompoundBlur.plugin

# Install into a user-owned subfolder of Adobe's shared MediaCore plug-ins dir
# (one-time setup: sudo mkdir -p "$DEST" && sudo chown $USER "$DEST")
DEST="/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/GV"
if [ -w "$DEST" ]; then
  rm -rf "$DEST/SmoothCompoundBlur.plugin"
  cp -R $OUT "$DEST/"
  echo "Installed to $DEST (restart After Effects)"
fi
