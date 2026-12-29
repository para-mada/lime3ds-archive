[CmdletBinding()]
param(
    [ValidatePattern('^[0-9]+\.[0-9]+\.[0-9]+$')]
    [string]$Version = '1.0.1',
    [ValidateSet('mingw', 'msvc')]
    [string]$Variant = 'mingw',
    [string]$BundleDirectory,
    [string]$ArtifactDirectory,
    [switch]$SkipBuild
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$bundle = Join-Path $repo 'build\windows-mingw-relwithdebinfo\bundle'
if ($BundleDirectory) { $bundle = (Resolve-Path -LiteralPath $BundleDirectory).Path }
$staging = Join-Path $repo ("build\installer-staging-" + [guid]::NewGuid().ToString('N'))
$installerDir = Join-Path $repo 'src\installer'
$artifactsDir = Join-Path $repo 'artifacts'

if ($ArtifactDirectory) { $artifactsDir = [IO.Path]::GetFullPath($ArtifactDirectory) }
if (-not $SkipBuild) {
    & (Join-Path $PSScriptRoot 'Build-Lime3DS.ps1') -Bundle
    if ($LASTEXITCODE) { throw 'No se pudo compilar el bundle de LimoMada3DS.' }
}

$mainExe = Join-Path $bundle 'limomada3ds.exe'
if (-not (Test-Path -LiteralPath $mainExe)) {
    throw "Falta $mainExe. Ejecuta .\scripts\Build-Lime3DS.ps1 -Bundle primero."
}

# RelWithDebInfo executables contain large GCC debug sections. Build a clean staging
# directory and strip those sections so NSIS stays below its 32-bit mmap limit.
# Only package runtime files. The developer bundle may contain copies or a user profile.
New-Item -ItemType Directory -Path $staging | Out-Null
try {
    foreach ($name in 'limomada3ds.exe', 'lime3ds-room.exe', 'qt.conf', 'license.txt', 'plugins', 'scripting', 'dist') {
        Copy-Item -LiteralPath (Join-Path $bundle $name) -Destination $staging -Recurse
    }
    if (Test-Path -LiteralPath (Join-Path $bundle 'lime-qa.exe')) {
        Copy-Item -LiteralPath (Join-Path $bundle 'lime-qa.exe') -Destination $staging
    }
    Copy-Item -Path (Join-Path $bundle '*.dll') -Destination $staging
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'LimoMada con protecciones.cmd') -Destination $staging
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'limomada-updater.ps1') -Destination $staging -Force
    [IO.File]::WriteAllText((Join-Path $staging 'limomada-version.json'),
        (@{ version = $Version } | ConvertTo-Json), [Text.UTF8Encoding]::new($false))

    if ($Variant -eq 'mingw') {
        $tools = & (Join-Path $PSScriptRoot 'Find-LimeToolchain.ps1') -Quiet
        $strip = Join-Path $tools.MinGWBin 'strip.exe'
        if (-not (Test-Path -LiteralPath $strip)) { throw "No se encontro strip.exe en $($tools.MinGWBin)." }
        Get-ChildItem -Path $staging -File -Recurse | Where-Object { $_.Extension -in '.exe', '.dll' } | ForEach-Object {
            & $strip --strip-debug $_.FullName
            if ($LASTEXITCODE) { throw "No se pudieron quitar los simbolos de $($_.FullName)." }
        }
    }

    $knownLocations = @(
        (Join-Path ${env:ProgramFiles(x86)} 'NSIS\makensis.exe'),
        (Join-Path $env:ProgramFiles 'NSIS\makensis.exe')
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_) }
    $makensis = Get-Command makensis.exe -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source
    if (-not $makensis) { $makensis = $knownLocations | Select-Object -First 1 }
    if (-not $makensis) {
        throw 'No se encontro NSIS. Instala NSIS 3 desde https://nsis.sourceforge.io/Download y vuelve a ejecutar este script.'
    }

    New-Item -ItemType Directory -Path $artifactsDir -Force | Out-Null
    Push-Location $installerDir
    try {
        # makensis is a Windows GUI executable. Wait for its actual exit status in
        # both console hosts and non-interactive PowerShell sessions.
        $nsisArgs = @('/V2', "/DPRODUCT_VERSION=$Version", "/DPRODUCT_VARIANT=$Variant",
                      ('"/DBINARY_SOURCE_DIR=' + $staging + '"'), 'lime3ds.nsi')
        $nsis = Start-Process -FilePath $makensis -ArgumentList $nsisArgs -WorkingDirectory $installerDir -WindowStyle Hidden -Wait -PassThru
        if ($nsis.ExitCode) { throw "makensis termino con el codigo $($nsis.ExitCode)." }

        $generated = Join-Path $installerDir "LimoMada3DS-$Version-windows-$Variant-installer.exe"
        if (-not (Test-Path -LiteralPath $generated)) { throw 'NSIS no genero el instalador esperado.' }
        $destination = Join-Path $artifactsDir (Split-Path $generated -Leaf)
        Move-Item -LiteralPath $generated -Destination $destination -Force
        $sourceName = "LimoMada3DS-$Version-source.tar.gz"
        $sourcePath = Join-Path $artifactsDir $sourceName
        & python -B (Join-Path $PSScriptRoot 'package_sources.py') $sourcePath
        if ($LASTEXITCODE) { throw 'No se pudo generar el paquete de fuentes.' }
        $manifest = [ordered]@{
            version = $Version
            url = 'https://masters.paramada.net/updates/limomada/windows/' + (Split-Path $destination -Leaf)
            sha256 = (Get-FileHash -LiteralPath $destination -Algorithm SHA256).Hash.ToLowerInvariant()
            size = (Get-Item -LiteralPath $destination).Length
            source_url = 'https://masters.paramada.net/updates/limomada/windows/' + $sourceName
            source_sha256 = (Get-FileHash -LiteralPath $sourcePath -Algorithm SHA256).Hash.ToLowerInvariant()
            source_size = (Get-Item -LiteralPath $sourcePath).Length
        }
        [IO.File]::WriteAllText((Join-Path $artifactsDir 'latest.json'),
            ($manifest | ConvertTo-Json), [Text.UTF8Encoding]::new($false))
        Write-Host "Instalador creado: $destination" -ForegroundColor Green
    } finally {
        Pop-Location
    }
} finally {
    if ((Split-Path $staging -Parent) -eq (Join-Path $repo 'build') -and
        (Split-Path $staging -Leaf) -match '^installer-staging-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $staging -Recurse -Force
    }
}
