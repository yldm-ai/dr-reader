# BuildDirectory: the CMake build to install from (relative to the project), e.g. a separate release
# build while a development copy of the app is running from build/.
param([string]$Configuration = 'Release', [string]$BuildDirectory = 'build')
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$outputDirectory = Join-Path $projectRoot 'out/DRReader'
cmake --install "$projectRoot/$BuildDirectory" --config $Configuration --component Runtime --prefix $outputDirectory
if ($LASTEXITCODE) { throw 'Install failed' }
$licensesDirectory = Join-Path $outputDirectory 'licenses'
New-Item -ItemType Directory -Force $licensesDirectory | Out-Null
$dependencyLicenses = @{
 'python-html-entities.txt' = 'licenses/python-html-entities.txt'
 'pugixml.txt' = "$BuildDirectory/_deps/pugixml-src/LICENSE.md"
 'nlohmann-json.txt' = "$BuildDirectory/_deps/json-src/LICENSE.MIT"
 'tomlplusplus.txt' = "$BuildDirectory/_deps/tomlplusplus-src/LICENSE"
 'miniz.txt' = "$BuildDirectory/_deps/miniz-src/LICENSE"
 'webview2.txt' = "$BuildDirectory/_deps/webview2-src/LICENSE.txt"
 'webview2-notice.txt' = "$BuildDirectory/_deps/webview2-src/NOTICE.txt"
 'stpageflip.txt' = 'web/vendor/page-flip/LICENSE'
 'grabfold.txt' = 'web/vendor/grabfold/LICENSE'
 'material-symbols.txt' = 'node_modules/@material-symbols/svg-400/LICENSE'
 'pdfjs.txt' = 'node_modules/pdfjs-dist/LICENSE'
}
foreach ($entry in $dependencyLicenses.GetEnumerator()) {
 $sourceLicense = Join-Path $projectRoot $entry.Value
 if (!(Test-Path -LiteralPath $sourceLicense)) { throw "Missing dependency license: $sourceLicense" }
 Copy-Item -LiteralPath $sourceLicense -Destination (Join-Path $licensesDirectory $entry.Key)
}
Copy-Item -LiteralPath "$projectRoot/LICENSE","$projectRoot/THIRD_PARTY_NOTICES.md","$projectRoot/README.md" -Destination $outputDirectory
Write-Output "Portable application: $outputDirectory"
