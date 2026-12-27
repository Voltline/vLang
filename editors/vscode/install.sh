#!/bin/sh
# Install the extension from this checkout: fetch its runtime dependency, then link the folder
# into VS Code's extension directory (replacing an older link). Restart VS Code afterwards.
set -e
cd "$(dirname "$0")"
npm install --omit=dev --no-audit --no-fund
dest="${VSCODE_EXTENSIONS:-$HOME/.vscode/extensions}/voltline.vlang-$(node -p 'require("./package.json").version')"
mkdir -p "$(dirname "$dest")"
rm -f "$dest"
ln -s "$(pwd)" "$dest"
echo "linked $dest"
