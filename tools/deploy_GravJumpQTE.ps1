# Builds the Grav Jump QTE SFSE plugin and installs it into the game (game must be closed).
$ErrorActionPreference = 'Stop'
$game = 'D:\SteamLibrary\steamapps\common\Starfield'
$proj = $PSScriptRoot
Push-Location $proj
& 'C:\Program Files\xmake\xmake.exe' build -y
$x = $LASTEXITCODE
Pop-Location
if ($x -ne 0) { throw 'build failed' }
New-Item -ItemType Directory -Force "$game\Data\SFSE\Plugins" | Out-Null
Copy-Item "$proj\build\windows\x64\releasedbg\GravJumpQTE.dll" "$game\Data\SFSE\Plugins\" -Force
Write-Host 'Deployed GravJumpQTE.dll'
