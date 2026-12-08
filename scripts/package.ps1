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
# A fetched dependency's sources: where the build was told to take them from
# (FETCHCONTENT_SOURCE_DIR_<NAME>, e.g. a release build reusing build/'s downloads), else its own _deps.
$cache = Get-Content -LiteralPath (Join-Path $projectRoot "$BuildDirectory/CMakeCache.txt")
function Get-DependencySource([string]$name) {
 $override = $cache | Where-Object { $_ -like "FETCHCONTENT_SOURCE_DIR_$($name.ToUpper()):PATH=?*" } | Select-Object -First 1
 if ($override) { return $override.Split('=', 2)[1] }
 return Join-Path $projectRoot "$BuildDirectory/_deps/$name-src"
}
$dependencyLicenses = @{
 'python-html-entities.txt' = 'licenses/python-html-entities.txt'
 'pugixml.txt' = "$(Get-DependencySource pugixml)/LICENSE.md"
 'nlohmann-json.txt' = "$(Get-DependencySource json)/LICENSE.MIT"
 'tomlplusplus.txt' = "$(Get-DependencySource tomlplusplus)/LICENSE"
 'miniz.txt' = "$(Get-DependencySource miniz)/LICENSE"
 'webview2.txt' = "$(Get-DependencySource webview2)/LICENSE.txt"
 'webview2-notice.txt' = "$(Get-DependencySource webview2)/NOTICE.txt"
 'stpageflip.txt' = 'web/vendor/page-flip/LICENSE'
 'grabfold.txt' = 'web/vendor/grabfold/LICENSE'
 'material-symbols.txt' = 'node_modules/@material-symbols/svg-400/LICENSE'
 'pdfjs.txt' = 'node_modules/pdfjs-dist/LICENSE'
}
foreach ($entry in $dependencyLicenses.GetEnumerator()) {
 $sourceLicense = if ([IO.Path]::IsPathRooted($entry.Value)) { $entry.Value } else { Join-Path $projectRoot $entry.Value }
 if (!(Test-Path -LiteralPath $sourceLicense)) { throw "Missing dependency license: $sourceLicense" }
 Copy-Item -LiteralPath $sourceLicense -Destination (Join-Path $licensesDirectory $entry.Key)
}
Copy-Item -LiteralPath "$projectRoot/LICENSE","$projectRoot/THIRD_PARTY_NOTICES.md","$projectRoot/README.md" -Destination $outputDirectory
Write-Output "Portable application: $outputDirectory"
