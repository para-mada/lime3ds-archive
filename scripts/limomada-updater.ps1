[CmdletBinding()]
param(
    [switch]$CheckUpdates,
    [switch]$Updater,
    [switch]$SilentUpdate,
    [int]$ParentProcessId = 0
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$feed = 'https://masters.paramada.net/updates/limomada/windows/latest.json'
$cache = Join-Path $env:LOCALAPPDATA 'LimoMada3DS\updates'

function Receive-UpdateFile([Uri]$Url, [string]$Destination, [long]$Limit) {
    if ($Url.Scheme -ne 'https' -or $Url.Host -ne 'masters.paramada.net' -or
        $Url.UserInfo -or $Url.Fragment -or $Url.Query) { throw 'Invalid update URL.' }
    $request = [Net.HttpWebRequest]::Create($Url)
    $request.AllowAutoRedirect = $false
    $request.Timeout = 30000
    $request.ReadWriteTimeout = 30000
    $request.Headers['Cache-Control'] = 'no-cache'
    $response = $request.GetResponse()
    try {
        if ([int]$response.StatusCode -ne 200 -or $response.ContentLength -gt $Limit) {
            throw 'Unexpected update response or size.'
        }
        $inputStream = $response.GetResponseStream()
        try {
            $outputStream = [IO.File]::Create($Destination)
            try {
                $buffer = New-Object byte[] 65536
                [long]$total = 0
                $elapsed = [Diagnostics.Stopwatch]::StartNew()
                while (($count = $inputStream.Read($buffer, 0, $buffer.Length)) -gt 0) {
                    $total += $count
                    if ($total -gt $Limit -or $elapsed.Elapsed.TotalMinutes -gt 10) {
                        throw 'Update exceeds size or time limit.'
                    }
                    $outputStream.Write($buffer, 0, $count)
                }
            } finally { $outputStream.Dispose() }
        } finally { $inputStream.Dispose() }
    } finally { $response.Dispose() }
}

function Read-Release {
    $temp = [IO.Path]::GetTempFileName()
    try {
        Receive-UpdateFile ([Uri]$feed) $temp 65536
        $release = Get-Content -LiteralPath $temp -Raw -Encoding UTF8 | ConvertFrom-Json
    } finally { Remove-Item -LiteralPath $temp -Force -ErrorAction SilentlyContinue }
    if ($release.version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$' -or
        $release.sha256 -notmatch '^[a-fA-F0-9]{64}$' -or
        ($release.size -isnot [long] -and $release.size -isnot [int]) -or
        $release.size -le 0 -or $release.size -gt 2000000000) {
        throw 'Invalid release metadata.'
    }
    $expected = 'https://masters.paramada.net/updates/limomada/windows/LimoMada3DS-' +
        $release.version + '-windows-mingw-installer.exe'
    if ($release.url -cne $expected) { throw 'Unexpected installer URL.' }
    return $release
}

function Invoke-LimoMadaUpdate {
    $installed = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'limomada-version.json') -Raw | ConvertFrom-Json
    if ($installed.version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { throw 'Invalid installed version.' }
    $release = Read-Release
    if ([version]$release.version -le [version]$installed.version) {
        if ($CheckUpdates) { Write-Output '<updates></updates>' }
        return
    }
    if ($CheckUpdates) {
        Write-Output ('<updates><update name="LimoMada3DS" version="{0}" size="{1}" /></updates>' -f $release.version, $release.size)
        return
    }
    if (-not ($Updater -or $SilentUpdate)) { throw 'An update mode is required.' }
    New-Item -ItemType Directory -Force -Path $cache | Out-Null
    $token = [Guid]::NewGuid().ToString('N')
    $partial = Join-Path $cache ($token + '.part')
    $installer = Join-Path $cache ('LimoMada3DS-' + $release.version + '-' + $token + '.exe')
    try {
        Receive-UpdateFile ([Uri]$release.url) $partial $release.size
        if ((Get-Item -LiteralPath $partial).Length -ne $release.size -or
            (Get-FileHash -LiteralPath $partial -Algorithm SHA256).Hash -ine $release.sha256) {
            throw 'Installer size or SHA-256 mismatch.'
        }
        Move-Item -LiteralPath $partial -Destination $installer
        if ($ParentProcessId -gt 0) {
            $parent = Get-Process -Id $ParentProcessId -ErrorAction SilentlyContinue
            if ($parent) { $parent | Wait-Process -Timeout 120 -ErrorAction Stop }
        }
        # A normal NSIS installation preserves the installation mode and lets the user confirm.
        Start-Process -FilePath $installer -ArgumentList @('/D=' + $PSScriptRoot)
    } finally { Remove-Item -LiteralPath $partial -Force -ErrorAction SilentlyContinue }
}

# Dot sourcing exposes the validation functions to the offline behavioral tests.
if ($MyInvocation.InvocationName -ne '.') {
    try { Invoke-LimoMadaUpdate }
    catch {
        try {
            New-Item -ItemType Directory -Force -Path $cache | Out-Null
            $_.Exception.Message | Out-File -LiteralPath (Join-Path $cache 'updater-error.log') -Encoding utf8
        } catch { }
        [Console]::Error.WriteLine('LimoMada3DS update failed; see the updater error log.')
        exit 1
    }
}
