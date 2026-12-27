#!/bin/sh
# Package this folder as a .vsix (with its runtime dependencies) and install it into VS Code.
# Run again after pulling changes; restart VS Code (or "Developer: Reload Window") afterwards.
set -e
cd "$(dirname "$0")"
version=$(node -p 'require("./package.json").version')
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/extension"
cp -R package.json package-lock.json README.md language-configuration.json src syntaxes snippets "$work/extension/"
rm -f "$work/extension/syntaxes/gen.py"
(cd "$work/extension" && npm ci --omit=dev --no-audit --no-fund > /dev/null && rm package-lock.json)
cat > "$work/extension.vsixmanifest" <<MANIFEST
<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011">
  <Metadata>
    <Identity Language="en-US" Id="vlang" Version="$version" Publisher="voltline" />
    <DisplayName>vLang</DisplayName>
    <Description xml:space="preserve">vLang and Vitra Shader Language support through vlangc lsp</Description>
    <Categories>Programming Languages,Snippets,Formatters</Categories>
    <Properties>
      <Property Id="Microsoft.VisualStudio.Code.Engine" Value="^1.91.0" />
      <Property Id="Microsoft.VisualStudio.Code.ExtensionKind" Value="workspace" />
    </Properties>
  </Metadata>
  <Installation><InstallationTarget Id="Microsoft.VisualStudio.Code" /></Installation>
  <Dependencies />
  <Assets>
    <Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true" />
    <Asset Type="Microsoft.VisualStudio.Services.Content.Details" Path="extension/README.md" Addressable="true" />
  </Assets>
</PackageManifest>
MANIFEST
cat > "$work/[Content_Types].xml" <<'TYPES'
<?xml version="1.0" encoding="utf-8"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension=".json" ContentType="application/json" /><Default Extension=".vsixmanifest" ContentType="text/xml" /><Default Extension=".md" ContentType="text/markdown" /><Default Extension=".js" ContentType="application/javascript" /><Default Extension=".txt" ContentType="text/plain" /><Default Extension=".ts" ContentType="text/plain" /><Default Extension=".map" ContentType="application/json" /><Default Extension="" ContentType="application/octet-stream" /></Types>
TYPES
vsix="$(pwd)/vlang-$version.vsix"
rm -f "$vsix"
(cd "$work" && zip -qr "$vsix" "[Content_Types].xml" extension.vsixmanifest extension)
code --install-extension "$vsix" --force
echo "installed $vsix"
