#!/bin/sh
# Build native ISO C23 release executables (FTLC on tier-1 Unix hosts, Clang on
# macOS x64 and Windows) and package each into dist/jev-fabric-<platform>.tar.gz.
#
#   sh scripts/build-release.sh [platform ...]
#
# Platforms: linux-x64, linux-arm64, darwin-arm64, darwin-x64,
# darwin-universal (lipo on macOS), win32-x64, win32-arm64.
set -eu
cd "$(dirname "$0")/.."

host_platform() {
  case "$(uname -s)-$(uname -m)" in
    Darwin-arm64) echo darwin-arm64 ;;
    Darwin-x86_64) echo darwin-x64 ;;
    Linux-x86_64) echo linux-x64 ;;
    Linux-aarch64 | Linux-arm64) echo linux-arm64 ;;
    *) echo "unsupported host $(uname -s)-$(uname -m)" >&2; exit 1 ;;
  esac
}

platforms=${*:-$(host_platform)}

sign() {
  if command -v codesign >/dev/null 2>&1; then
    codesign --force --sign - "$1"
    codesign --verify --strict "$1"
  fi
}

mkdir -p dist
for platform in $platforms; do
  case "$platform" in
    linux-x64 | linux-arm64)
      mkdir -p "build/c/$platform"
      node scripts/build-c.mjs --out "build/c/$platform/jev-fabric"
      sh scripts/package-release.sh "$platform" "build/c/$platform/jev-fabric"
      ;;
    darwin-arm64)
      mkdir -p build/c/darwin-arm64
      node scripts/build-c.mjs --out build/c/darwin-arm64/jev-fabric
      sign build/c/darwin-arm64/jev-fabric
      sh scripts/package-release.sh darwin-arm64 build/c/darwin-arm64/jev-fabric
      ;;
    darwin-x64)
      mkdir -p build/c/darwin-x64
      node scripts/build-c.mjs --compiler clang --target x86_64-apple-darwin --out build/c/darwin-x64/jev-fabric
      sign build/c/darwin-x64/jev-fabric
      sh scripts/package-release.sh darwin-x64 build/c/darwin-x64/jev-fabric
      ;;
    darwin-universal)
      mkdir -p build/c/darwin-arm64 build/c/darwin-x64 build/c/darwin-universal
      node scripts/build-c.mjs --out build/c/darwin-arm64/jev-fabric
      node scripts/build-c.mjs --compiler clang --target x86_64-apple-darwin --out build/c/darwin-x64/jev-fabric
      lipo -create build/c/darwin-arm64/jev-fabric build/c/darwin-x64/jev-fabric \
        -output build/c/darwin-universal/jev-fabric
      sign build/c/darwin-universal/jev-fabric
      sh scripts/package-release.sh darwin-universal build/c/darwin-universal/jev-fabric
      ;;
    win32-x64 | win32-arm64)
      mkdir -p "build/c/$platform"
      node scripts/build-c.mjs --compiler clang --out "build/c/$platform/jev-fabric.exe"
      sh scripts/package-release.sh "$platform" "build/c/$platform/jev-fabric.exe"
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
