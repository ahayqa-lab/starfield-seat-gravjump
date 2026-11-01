# Compiles scripts, builds the plugin, and installs the Ship Launch mod into the game.
$ErrorActionPreference = 'Stop'
$game = 'D:\SteamLibrary\steamapps\common\Starfield'
$proj = $PSScriptRoot
$dotnet = 'C:\Program Files\dotnet\dotnet.exe'
$plugin = 'SLP_ShipLaunch.esm'

# 1. Compile all Papyrus sources
& "$game\Tools\Papyrus Compiler\PapyrusCompiler.exe" "$proj\Scripts\Source" -all `
    "-f=Starfield_Papyrus_Flags.flg" "-i=$proj\Scripts\Source;$game\Data\Scripts\Source" "-o=$proj\Scripts\Compiled"
if ($LASTEXITCODE -ne 0) { throw 'Papyrus compile failed' }

# 2. Build the plugin
& $dotnet run --project "$proj\Builder" -- "$proj\$plugin"
if ($LASTEXITCODE -ne 0) { throw 'Plugin build failed' }

# 3. Build the SFSE helper plugin (C++)
Push-Location "$proj\SFSE"
& 'C:\Program Files\xmake\xmake.exe' build -y
$xmakeExit = $LASTEXITCODE
Pop-Location
if ($xmakeExit -ne 0) { throw 'SFSE plugin build failed' }

# 4. Copy into the game's Data folder
Copy-Item "$proj\$plugin" "$game\Data\" -Force
New-Item -ItemType Directory -Force "$game\Data\Scripts" | Out-Null
Copy-Item "$proj\Scripts\Compiled\*.pex" "$game\Data\Scripts\" -Force
New-Item -ItemType Directory -Force "$game\Data\SFSE\Plugins" | Out-Null
Copy-Item "$proj\SFSE\build\windows\x64\releasedbg\SLP_ShipLaunch.dll" "$game\Data\SFSE\Plugins\" -Force
Copy-Item "$proj\SLP_ShipLaunch_Names.txt" "$game\Data\SFSE\Plugins\" -Force  # destination names (written by the builder)
if (-not (Test-Path "$game\Data\SFSE\Plugins\SLP_ShipLaunch.ini")) { Copy-Item "$proj\SLP_ShipLaunch.ini" "$game\Data\SFSE\Plugins\" }  # seat jump settings (never overwrite the user's edits)

# 5. Enable in Plugins.txt (a leading * means active)
$txt = "$env:LOCALAPPDATA\Starfield\Plugins.txt"
$lines = @(Get-Content $txt)
if (-not ($lines -match "^\*?$([regex]::Escape($plugin))$")) {
    Add-Content $txt "*$plugin"
}
Write-Host "Deployed $plugin"
