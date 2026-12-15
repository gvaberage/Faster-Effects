#!/bin/zsh
# Builds (universal arm64 + x86_64, no Xcode needed) and installs:
#   SmoothRadialBlur.plugin      the effect
#   SmoothRadialBlurFade.plugin  same code under the old "Fade" match name, hidden
#                                from the menu; only for projects that already use it
# Usage: ./build.sh [--no-install]
set -e
cd "${0:A:h}"
SDK=${AE_SDK:-$HOME/Developer/AESDK/AdobeAfterEffectsSDK_26.5_MacOS/Examples}
INC=(-I$SDK/Headers -I$SDK/Headers/SP -I$SDK/Util -I$SDK/Resources)
# One-time setup: sudo mkdir -p "$DEST" && sudo chown $USER "$DEST"
DEST="/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/GV"

build() {   # build <bundle name> [define]
  local name=$1 out=build/$1.plugin def=() rdef=()
  [[ -n $2 ]] && def=(-D$2) rdef=(-d $2)
  rm -rf $out
  mkdir -p $out/Contents/MacOS $out/Contents/Resources
  clang++ -std=c++17 -O3 -ffast-math -fvisibility=hidden -bundle \
    -arch arm64 -arch x86_64 -mmacosx-version-min=11.0 $def \
    $INC SmoothRadialBlur.cpp SmoothRadialBlur_Metal.mm \
    -framework Metal -framework Foundation \
    -o $out/Contents/MacOS/$name
  Rez -d __MACH__ -d AE_OS_MAC $rdef -useDF -i $SDK/Headers -i $SDK/Resources \
    -isysroot "$(xcrun --show-sdk-path)" \
    -o $out/Contents/Resources/$name.rsrc SmoothRadialBlurPiPL.r
  sed "s/SmoothRadialBlur/$name/" Info.plist > $out/Contents/Info.plist
  printf 'eFKTFXTC' > $out/Contents/PkgInfo
  codesign --force --sign - $out
  rm -rf $name.plugin
  cp -R $out $name.plugin      # ready-to-install copy next to the sources
  echo "Built $name.plugin"
}

build SmoothRadialBlur
build SmoothRadialBlurFade SRB_FADE_COMPAT

if [[ $1 != --no-install && -w $DEST ]]; then
  for p in SmoothRadialBlur SmoothRadialBlurFade; do
    rm -rf "$DEST/$p.plugin"
    cp -R $p.plugin "$DEST/"
  done
  echo "Installed to $DEST (restart After Effects)"
fi
