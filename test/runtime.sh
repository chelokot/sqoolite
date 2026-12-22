#!/bin/sh
# Install a release the way its users do, and run runtime.mjs:
#
#   sh test/runtime.sh bun|node|deno RELEASE-DIRECTORY
set -e
test=$(cd "$(dirname "$0")" && pwd)/runtime.mjs
project=$(mktemp -d)
cp "$test" "$project"
cd "$project"
case "$1" in
  bun)
    bun add "$2/sqoolite.tgz"
    echo 'preload = ["sqoolite/bun"]' > bunfig.toml
    bun runtime.mjs
    ;;
  node)
    npm install "$2/sqoolite.tgz"
    LD_PRELOAD=$(npx sqoolite) node runtime.mjs
    ;;
  deno)
    case "$(uname -sm)" in
      Darwin*)       name=macos.dylib ;;
      *aarch64)      name=linux-arm64.so ;;
      *)             name=linux-amd64.so ;;
    esac
    DENO_SQLITE_PATH="$2/libsqoolite-deno-$name" deno run -A runtime.mjs
    ;;
esac
