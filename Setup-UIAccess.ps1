param(
    [string]$SourceExe = '',
    [string]$DeployDir = (Join-Path $env:ProgramFiles 'iBoard'),
    [string]$Subject = 'CN=iBoard Local UIAccess Code Signing'
)

# UIAccess 生效三要素（微软强制要求）：
#   1. 清单声明 uiAccess="true"（已在 app.manifest 配置，level="asInvoker"）
#   2. 使用受信任的代码签名证书签名（本脚本自签并写入“受信任的根证书颁发机构”+“受信任的发布者”）
#   3. 从安全目录启动（C:\Program Files\... 或 %windir%\System32\...），工程输出目录启动拿不到 TokenUIAccess

$ErrorActionPreference = 'Stop'
$projectDir = Split-Path -Parent $MyInvocation.MyCommand.Path

# 非管理员时通过 UAC 自我提权重跑本脚本
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host '需要管理员权限来安装本地信任证书并写入 Program Files，正在请求 UAC 提权...'
    $argLine = "-NoProfile -ExecutionPolicy Bypass -File `"$($MyInvocation.MyCommand.Path)`" -DeployDir `"$DeployDir`" -Subject `"$Subject`""
    if ($SourceExe) { $argLine += " -SourceExe `"$SourceExe`"" }
    $p = Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList $argLine -Wait -PassThru
    exit $p.ExitCode
}

# 1. 创建或复用本地代码签名证书（私钥保留在当前用户 My 存储中，VS 普通权限编译也可直接调用签名脚本）
Import-Module PKI
$curStore = New-Object System.Security.Cryptography.X509Certificates.X509Store('My', 'CurrentUser')
$curStore.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadOnly)
$cert = @($curStore.Certificates | Where-Object { $_.Subject -eq $Subject -and $_.HasPrivateKey -and $_.NotAfter -gt (Get-Date).AddDays(30) } | Sort-Object NotAfter -Descending | Select-Object -First 1)[0]
$curStore.Close()

if (-not $cert) {
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject $Subject `
        -FriendlyName 'iBoard UIAccess Local Code Signing' `
        -KeyAlgorithm RSA -KeyLength 2048 -HashAlgorithm SHA256 `
        -KeyUsage DigitalSignature `
        -KeyExportPolicy NonExportable `
        -NotAfter (Get-Date).AddYears(10) `
        -CertStoreLocation 'Cert:\CurrentUser\My'
    Write-Host "已创建本地代码签名证书：$($cert.Thumbprint)"
} else {
    Write-Host "复用已有代码签名证书：$($cert.Thumbprint)"
}

# 2. 导出公钥证书并导入本机受信任根 / 受信任发布者（导入 LocalMachine 存储不弹确认框）
$cerPath = Join-Path $projectDir 'iBoard-UIAccess.cer'
Export-Certificate -Cert $cert -FilePath $cerPath -Force | Out-Null

$pubCert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($cerPath)
foreach ($storeName in @('Root', 'TrustedPublisher')) {
    $st = New-Object System.Security.Cryptography.X509Certificates.X509Store($storeName, 'LocalMachine')
    $st.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
    try {
        if (-not ($st.Certificates | Where-Object { $_.Thumbprint -eq $cert.Thumbprint })) {
            $st.Add($pubCert)
            Write-Host "已信任证书到 LocalMachine\$storeName"
        }
    } finally { $st.Close() }
}

# 3. 若未显式指定源 exe，取 x64\Release 或 Release 中较新的一个进行签名并部署
if (-not $SourceExe) {
    $candidates = @(
        (Join-Path $projectDir 'x64\Release\iBoard.exe'),
        (Join-Path $projectDir 'Release\iBoard.exe')
    ) | Where-Object { Test-Path -LiteralPath $_ } |
      Sort-Object { (Get-Item -LiteralPath $_).LastWriteTime } -Descending
    if ($candidates) { $SourceExe = $candidates[0] }
}

$signScript = Join-Path $projectDir 'Sign-UIAccess.ps1'
if ($SourceExe -and (Test-Path -LiteralPath $SourceExe)) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $signScript -TargetPath $SourceExe -Subject $Subject -Strict
    if ($LASTEXITCODE -ne 0) { throw "签名源文件失败：$SourceExe" }
}

# 4. 部署到安全目录 C:\Program Files\iBoard（含 resources，否则部署后的程序读不到素材）
if ($SourceExe -and (Test-Path -LiteralPath $SourceExe)) {
    New-Item -ItemType Directory -Path $DeployDir -Force | Out-Null
    $dstExe = Join-Path $DeployDir 'iBoard.exe'
    Copy-Item -LiteralPath $SourceExe -Destination $dstExe -Force

    $srcRes = Join-Path (Split-Path -Parent $SourceExe) 'resources'
    if (Test-Path -LiteralPath $srcRes) {
        Copy-Item -LiteralPath $srcRes -Destination (Join-Path $DeployDir 'resources') -Recurse -Force
    }

    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $signScript -TargetPath $dstExe -Subject $Subject -Strict
    if ($LASTEXITCODE -ne 0) { throw "签名部署文件失败：$dstExe" }

    # 在桌面生成指向安全目录版本的快捷方式，避免误从 D 盘工程目录启动（拿不到 UIAccess）
    $desktop = [Environment]::GetFolderPath('Desktop')
    if ($desktop -and (Test-Path -LiteralPath $desktop)) {
        $lnkPath = Join-Path $desktop 'iBoard (UIAccess).lnk'
        $ws = New-Object -ComObject WScript.Shell
        $lnk = $ws.CreateShortcut($lnkPath)
        $lnk.TargetPath = $dstExe
        $lnk.WorkingDirectory = $DeployDir
        $lnk.IconLocation = "$dstExe,0"
        $lnk.Save()
    }

    Write-Host ''
    Write-Host "部署完成：$dstExe" -ForegroundColor Green
    Write-Host '请通过该文件或桌面快捷方式“iBoard (UIAccess)”启动；在 Program Files 下运行才具备 UIAccess。' -ForegroundColor Yellow
} else {
    Write-Warning '未找到已编译的 iBoard.exe。证书与信任已就绪；在 VS 中编译后会自动签名，然后重新运行本脚本即可部署到 Program Files。'
}
