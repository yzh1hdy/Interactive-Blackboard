param()
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$subDirs = @('x64\Debug', 'x64\Release', 'Debug', 'Release')

$exes = foreach ($d in $subDirs) {
    $p = Join-Path $root "$d\iBoard.exe"
    if (Test-Path -LiteralPath $p) { Get-Item -LiteralPath $p }
}
if (-not $exes) {
    Write-Error '未找到已编译的 iBoard.exe，请先在 VS 中执行“生成解决方案”。'
    exit 1
}

# 自动挑选四个输出目录中最新生成的 exe，避免 Debug 编译后误部署旧的 Release
$latest = $exes | Sort-Object LastWriteTime -Descending | Select-Object -First 1
Write-Host "准备部署最新编译产物：$($latest.FullName)（$($latest.LastWriteTime)）" -ForegroundColor Cyan

# 调用原安装脚本：内部会自动 UAC 提权 -> 签名源文件 -> 部署到 C:\Program Files\iBoard 并再次签名 -> 更新桌面快捷方式
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'Setup-UIAccess.ps1') -SourceExe $latest.FullName
exit $LASTEXITCODE
