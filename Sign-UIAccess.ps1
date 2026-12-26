param(
    [Parameter(Mandatory = $true)][string]$TargetPath,
    [string]$Subject = 'CN=iBoard Local UIAccess Code Signing',
    [switch]$Strict
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path -LiteralPath $TargetPath)) {
    Write-Warning "[UIAccess Sign] 找不到目标文件：$TargetPath"
    if ($Strict) { exit 1 } else { exit 0 }
}

function Find-SignCert([System.Security.Cryptography.X509Certificates.StoreLocation]$loc) {
    $store = New-Object System.Security.Cryptography.X509Certificates.X509Store('My', $loc)
    $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadOnly)
    try {
        return @($store.Certificates |
            Where-Object { $_.Subject -eq $Subject -and $_.HasPrivateKey -and $_.NotAfter -gt (Get-Date) } |
            Sort-Object NotAfter -Descending | Select-Object -First 1)[0]
    } finally { $store.Close() }
}

$cert = Find-SignCert ([System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser)
$useMachineStore = $false
if (-not $cert) {
    $cert = Find-SignCert ([System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
    $useMachineStore = [bool]$cert
}

if (-not $cert) {
    Write-Warning "[UIAccess Sign] 未找到代码签名证书（$Subject），跳过签名。请先以管理员运行 Setup-UIAccess.ps1。"
    if ($Strict) { exit 1 } else { exit 0 }
}

# 定位 Windows SDK 的 signtool.exe（优先 x64 最新版）
$sdkBin = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
$signtool = Get-ChildItem $sdkBin -Directory -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match '^\d+\.\d+\.\d+\.\d+$' } |
    Sort-Object { [version]$_.Name } -Descending |
    ForEach-Object { Join-Path $_.FullName 'x64\signtool.exe' } |
    Where-Object { Test-Path -LiteralPath $_ } |
    Select-Object -First 1

if (-not $signtool) {
    $cmd = Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($cmd) { $signtool = $cmd.Source }
}
if (-not $signtool) {
    Write-Warning '[UIAccess Sign] 找不到 signtool.exe，跳过签名。'
    if ($Strict) { exit 1 } else { exit 0 }
}

$sigArgs = @('sign', '/fd', 'SHA256', '/sha1', $cert.Thumbprint)
if ($useMachineStore) { $sigArgs += '/sm' }
$sigArgs += @('/v', (Resolve-Path -LiteralPath $TargetPath).Path)

& $signtool @sigArgs
if ($LASTEXITCODE -ne 0) {
    Write-Warning "[UIAccess Sign] 签名失败（exit $LASTEXITCODE）：$TargetPath"
    if ($Strict) { exit $LASTEXITCODE } else { exit 0 }
}

Write-Host "[UIAccess Sign] 已签名：$TargetPath （证书 $($cert.Thumbprint)）"
exit 0
