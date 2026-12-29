[CmdletBinding(SupportsShouldProcess)]
param(
    [ValidatePattern('^[A-Za-z0-9._-]+@[A-Za-z0-9.-]+$')]
    [string]$SshDestination = 'ubuntu@masters.paramada.net',

    [ValidatePattern('^/[A-Za-z0-9._/-]+$')]
    [string]$RemoteDirectory = '/var/www/pokemada/updates/limomada/windows',

    [string]$ArtifactDirectory = (Join-Path (Split-Path -Parent $PSScriptRoot) 'artifacts'),

    [string]$PublicBaseUrl = 'https://masters.paramada.net/updates/limomada/windows/',

    [string]$IdentityFile,

    [switch]$SkipPublicVerification
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Invoke-External([string]$Command, [string[]]$Arguments) {
    & $Command @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Command terminó con código $LASTEXITCODE." }
}

$manifestPath = Join-Path $ArtifactDirectory 'latest.json'
if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
    throw "No se encontró $manifestPath. Genera primero el instalador con Create-Installer.ps1."
}

$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
if ($manifest.version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$' -or
    $manifest.sha256 -notmatch '^[a-fA-F0-9]{64}$' -or
    $manifest.size -isnot [long] -and $manifest.size -isnot [int]) {
    throw 'latest.json no contiene metadatos de actualización válidos.'
}

$installerName = [Uri]$manifest.url | ForEach-Object { [IO.Path]::GetFileName($_.AbsolutePath) }
if ($installerName -notmatch '^LimoMada3DS-[0-9]+\.[0-9]+\.[0-9]+-windows-mingw-installer\.exe$') {
    throw 'El manifiesto contiene un nombre de instalador inesperado.'
}
$installerPath = Join-Path $ArtifactDirectory $installerName
if (-not (Test-Path -LiteralPath $installerPath -PathType Leaf)) { throw "No se encontró $installerPath." }

$installer = Get-Item -LiteralPath $installerPath
$hash = (Get-FileHash -LiteralPath $installerPath -Algorithm SHA256).Hash.ToLowerInvariant()
if ($installer.Length -ne [long]$manifest.size -or $hash -ne $manifest.sha256.ToLowerInvariant()) {
    throw 'El instalador no coincide con el tamaño y SHA-256 de latest.json.'
}

$baseUri = [Uri]$PublicBaseUrl
if (-not $baseUri.IsAbsoluteUri -or $baseUri.Scheme -ne 'https' -or $baseUri.UserInfo -or $baseUri.Fragment) {
    throw 'PublicBaseUrl debe ser una URL HTTPS pública sin credenciales ni fragmentos.'
}
$expectedUrl = $PublicBaseUrl.TrimEnd('/') + '/' + $installerName
if ($manifest.url -ne $expectedUrl) {
    throw "La URL del manifiesto ($($manifest.url)) no coincide con el destino público ($expectedUrl)."
}

$sourceName = 'LimoMada3DS-' + $manifest.version + '-source.tar.gz'
$sourcePath = Join-Path $ArtifactDirectory $sourceName
if ($manifest.source_url -cne ($PublicBaseUrl.TrimEnd('/') + '/' + $sourceName) -or
    -not (Test-Path -LiteralPath $sourcePath -PathType Leaf)) { throw 'Falta el paquete de fuentes de esta version.' }
$sourceHash = (Get-FileHash -LiteralPath $sourcePath -Algorithm SHA256).Hash.ToLowerInvariant()
$sourceLength = (Get-Item -LiteralPath $sourcePath).Length
if ($sourceHash -ne $manifest.source_sha256 -or $sourceLength -ne $manifest.source_size) {
    throw 'Las fuentes no coinciden con el manifiesto.'
}

$sshOptions = @('-o', 'BatchMode=yes', '-o', 'ConnectTimeout=15')
if ($IdentityFile) {
    if (-not (Test-Path -LiteralPath $IdentityFile -PathType Leaf)) { throw "No existe IdentityFile: $IdentityFile" }
    $sshOptions += @('-i', (Resolve-Path -LiteralPath $IdentityFile).Path)
}
$remoteDirectory = $RemoteDirectory.TrimEnd('/')
$token = [Guid]::NewGuid().ToString('N')
$remoteInstallerTemp = "$remoteDirectory/.$installerName.$token.part"
$remoteManifestTemp = "$remoteDirectory/.latest.json.$token.part"
$remoteSourceTemp = "$remoteDirectory/.$sourceName.$token.part"

if (-not $PSCmdlet.ShouldProcess("$SshDestination`:$remoteDirectory", "Publicar actualización $($manifest.version)")) { return }

Invoke-External 'ssh' ($sshOptions + @($SshDestination, "mkdir -p '$remoteDirectory'"))
try {
    Invoke-External 'scp' ($sshOptions + @($sourcePath, "$SshDestination`:$remoteSourceTemp"))
    Invoke-External 'ssh' ($sshOptions + @($SshDestination,
        "test `$(stat -c %s '$remoteSourceTemp') -eq $sourceLength && test `$(sha256sum '$remoteSourceTemp' | cut -d ' ' -f 1) = '$sourceHash' && chmod 644 '$remoteSourceTemp' && mv -f '$remoteSourceTemp' '$remoteDirectory/$sourceName'"))
    Invoke-External 'scp'  ($sshOptions + @($installerPath, "$SshDestination`:$remoteInstallerTemp"))
    Invoke-External 'ssh' ($sshOptions + @($SshDestination,
        "test `$(stat -c %s '$remoteInstallerTemp') -eq $($installer.Length) && test `$(sha256sum '$remoteInstallerTemp' | cut -d ' ' -f 1) = '$hash' && chmod 644 '$remoteInstallerTemp' && mv -f '$remoteInstallerTemp' '$remoteDirectory/$installerName'"))

    Invoke-External 'scp' ($sshOptions + @($manifestPath, "$SshDestination`:$remoteManifestTemp"))
    Invoke-External 'ssh' ($sshOptions + @($SshDestination,
        "chmod 644 '$remoteManifestTemp' && mv -f '$remoteManifestTemp' '$remoteDirectory/latest.json'"))
} finally {
    & ssh @sshOptions $SshDestination "rm -f '$remoteInstallerTemp' '$remoteManifestTemp' '$remoteSourceTemp'" 2>$null
}

if (-not $SkipPublicVerification) {
    $published = Invoke-RestMethod -Uri ($PublicBaseUrl.TrimEnd('/') + '/latest.json') -Headers @{ 'Cache-Control' = 'no-cache' }
    if ($published.version -ne $manifest.version -or $published.sha256 -ne $manifest.sha256) {
        throw 'El manifiesto público no coincide con la versión recién publicada.'
    }
    $response = Invoke-WebRequest -Uri $expectedUrl -Method Head
    if ([long](@($response.Headers.'Content-Length')[0]) -ne $installer.Length) {
        throw 'El tamaño público del instalador no coincide con el archivo publicado.'
    }
}

Write-Host "Actualización $($manifest.version) publicada en $($PublicBaseUrl.TrimEnd('/'))/latest.json" -ForegroundColor Green
