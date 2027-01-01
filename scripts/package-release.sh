#!/bin/sh
# Package a built native Rust executable into dist/jev-fabric-<platform>.tar.gz.
#
#   sh scripts/package-release.sh <platform> <path-to-binary>
#
# The archive holds one top-level jev-fabric/ directory: the native executable,
# the Python and TypeScript `serve` clients, examples, the agent skill, docs,
# VERSION and BUILD-PROVENANCE.
set -eu

[ $# -eq 2 ] || { echo 'usage: package-release.sh <platform> <binary>' >&2; exit 2; }
platform=$1
binary=$2
cd "$(dirname "$0")/.."

version=$(sed -n 's/^  "version": "\([^"]*\)".*/\1/p' package.json)
case "$version" in
  [0-9]*.[0-9]*.[0-9]*) ;;
  *) echo "unexpected package.json version: $version" >&2; exit 1 ;;
esac

case "$platform" in
  win32-*) exe=jev-fabric.exe ;;
  *) exe=jev-fabric ;;
esac

# A binary this machine can run must report the same version.
if reported=$("$binary" -- --version 2>/dev/null); then
  case "$reported" in
    "$version"-native*) ;;
    *) echo "binary reports $reported, package.json says $version" >&2; exit 1 ;;
  esac
fi

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
root="$stage/jev-fabric"
mkdir -p "$root/bin" "$root/examples"

cp "$binary" "$root/bin/$exe"
case "$platform" in
  win32-*) ;;
  *) chmod 755 "$root/bin/$exe" ;;
esac
cp -R examples/native examples/doom examples/browser examples/clients "$root/examples/"
cp examples/decision-profiles.json "$root/examples/"
mkdir -p "$root/scripts"
if command -v bun >/dev/null 2>&1; then
  bun build scripts/decision-usage.ts --target=node --outfile "$root/scripts/decision-usage.js" >&2
fi
cp -R docs "$root/docs"
mkdir -p "$root/clients/python" "$root/clients/typescript"
cp clients/python/jev_fabric.py "$root/clients/python/"
cp clients/typescript/jev-fabric.ts "$root/clients/typescript/"
cp clients/README.md "$root/clients/"
cp -R skills "$root/skills"
cp README.md LICENSE "$root/"
find "$root" -name __pycache__ -type d -prune -exec rm -rf {} +
printf 'v%s\n' "$version" > "$root/VERSION"

if command -v sha256sum >/dev/null 2>&1; then
  digest=$(sha256sum "$root/bin/$exe" | cut -d' ' -f1)
else
  digest=$(shasum -a 256 "$root/bin/$exe" | cut -d' ' -f1)
fi
commit=$(git rev-parse HEAD 2>/dev/null || echo unknown)
[ -z "$(git status --porcelain 2>/dev/null)" ] || commit="$commit (uncommitted changes)"
{
  printf 'jev-fabric %s for %s\n' "$version" "$platform"
  printf 'source: https://github.com/fabric-runtime/jev-fabric commit %s\n' "$commit"
  printf 'compiled: native ISO C23 (scripts/build-c.mjs, %s)\n' "$platform"
  printf 'compiler: %s\n' "$(ftlc --version 2>/dev/null | head -n 1 || clang --version 2>/dev/null | head -n 1 || echo unknown)"
  printf 'built: %s on %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$(uname -sm)"
  if [ -n "${GITHUB_RUN_ID:-}" ]; then
    printf 'workflow: %s/%s/actions/runs/%s\n' "${GITHUB_SERVER_URL:-https://github.com}" "${GITHUB_REPOSITORY:-}" "$GITHUB_RUN_ID"
  fi
  printf 'sha256 bin/%s: %s\n' "$exe" "$digest"
} > "$root/BUILD-PROVENANCE"

mkdir -p dist
set --
if tar --version 2>/dev/null | grep -q bsdtar; then set -- --no-mac-metadata --no-xattrs; fi
COPYFILE_DISABLE=1 tar "$@" -czf "dist/jev-fabric-$platform.tar.gz" -C "$stage" jev-fabric
echo "dist/jev-fabric-$platform.tar.gz (v$version)"
