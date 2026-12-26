#!/bin/sh
# Builds into a temporary module directory, so the installed copy stays untouched.
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
modules=${VLM_MODULE_DIR:-$HOME/.vlm}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

mkdir "$tmp/modules"
for module in "$modules"/*; do
    [ "$(basename "$module")" = task ] || ln -s "$module" "$tmp/modules/"
done

cp -r "$root/src" "$root/build.luau" "$root/tests/truethread.luau" "$tmp"
cd "$tmp"
vlm build
mv build modules/task

VLM_MODULE_DIR="$tmp/modules" timeout 60 vlm run truethread.luau > out 2>&1 || { tail -n 20 out; exit 1; }
# the output must end with the success line, whatever the exit code says
tail -n 1 out | grep -x "truethread: ok" || { tail -n 20 out; exit 1; }
