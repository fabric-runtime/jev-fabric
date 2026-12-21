#!/bin/sh
# Build native Rust release executables with Prism Forge + cargo-portable and
# package each one into dist/jev-fabric-<platform>.tar.gz, then write
# dist/SHA256SUMS.
#
#   sh scripts/build-release.sh                  # every platform
#   sh scripts/build-release.sh linux-x64 ...    # some of them
#
# Platforms: linux-x64, linux-arm64, darwin-arm64, darwin-x64,
# darwin-universal (lipo on macOS), win32-x64, win32-arm64.
set -eu
cd "$(dirname "$0")/.."

platforms=${*:-linux-x64 linux-arm64 darwin-arm64 darwin-x64 darwin-universal win32-x64 win32-arm64}

sign() {
  if command -v codesign >/dev/null 2>&1; then
    codesign --force --sign - "$1"
    codesign --verify --strict "$1"
  fi
}

built=' '
build() {
  case $built in *" $1 "*) return 0 ;; esac
  node scripts/build-rust.mjs --target "$1" --audit
  case $1 in darwin-*) sign "build/rust/$1/jev-fabric" ;; esac
  built="$built$1 "
}

rm -rf dist
mkdir -p dist
for platform in $platforms; do
  case $platform in
    linux-x64 | linux-arm64 | darwin-arm64 | darwin-x64)
      build "$platform"
      sh scripts/package-release.sh "$platform" "build/rust/$platform/jev-fabric"
      ;;
    win32-x64 | win32-arm64)
      build "$platform"
      sh scripts/package-release.sh "$platform" "build/rust/$platform/jev-fabric.exe"
      ;;
    darwin-universal)
      build darwin-arm64
      build darwin-x64
      mkdir -p build/rust/darwin-universal
      lipo -create build/rust/darwin-arm64/jev-fabric build/rust/darwin-x64/jev-fabric \
        -output build/rust/darwin-universal/jev-fabric
      sign build/rust/darwin-universal/jev-fabric
      sh scripts/package-release.sh darwin-universal build/rust/darwin-universal/jev-fabric
      ;;
    *) echo "unknown platform: $platform" >&2; exit 2 ;;
  esac
done

cd dist
if command -v sha256sum >/dev/null 2>&1; then
  sha256sum jev-fabric-*.tar.gz > SHA256SUMS
else
  shasum -a 256 jev-fabric-*.tar.gz > SHA256SUMS
fi
cat SHA256SUMS
