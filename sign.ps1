# 给 donsole-t.exe 做 Authenticode 签名（拿到代码签名证书后用）
#
# 用法：
#   .\sign.ps1 -File dist\donsole-t.exe -Pfx mycert.pfx -PfxPassword '***'
#   .\sign.ps1 -File dist\donsole-t.exe -Thumbprint A1B2...      # 证书已装进 CurrentUser\My
#   .\sign.ps1 -SelfSign -File dist\donsole-t.exe                # 只做本地测试（自签名）
#
# 注意：域名（TLS）证书不能用于签名——它没有 Code Signing EKU，CA 也不会签发。

param(
    [Parameter(Mandatory = $true)][string]$File,
    [string]$Pfx = '',
    [string]$PfxPassword = $env:DONSOLE_PFX_PASSWORD,
    [string]$Thumbprint = '',
    [string]$TimestampUrl = 'http://timestamp.digicert.com',
    [switch]$SelfSign
)

$ErrorActionPreference = 'Stop'

function Find-SignTool {
    $cands = @()
    $kits = 'C:\Program Files (x86)\Windows Kits\10\bin'
    if (Test-Path $kits) {
        $cands += Get-ChildItem $kits -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match 'x64' } | Sort-Object FullName -Descending |
            Select-Object -ExpandProperty FullName
    }
    $vs = 'C:\Program Files\Microsoft Visual Studio\2022'
    if (Test-Path $vs) {
        $cands += Get-ChildItem $vs -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
            Select-Object -ExpandProperty FullName
    }
    return ($cands | Select-Object -First 1)
}

$signtool = Find-SignTool
if (-not $signtool) { throw '找不到 signtool.exe（装 Windows SDK 或 VS 的「Windows 应用程序打包」组件）' }
Write-Host "signtool: $signtool" -ForegroundColor DarkGray

if (-not (Test-Path $File)) { throw "找不到要签名的文件：$File" }

if ($SelfSign) {
    Write-Host '生成自签名证书（仅本地测试，别人看到仍是「未知发布者」）...' -ForegroundColor Yellow
    $cert = New-SelfSignedCertificate -Type CodeSigningCert `
        -Subject 'CN=donsole (self-signed)' `
        -CertStoreLocation 'Cert:\CurrentUser\My' `
        -NotAfter (Get-Date).AddYears(2)
    $Thumbprint = $cert.Thumbprint
    Write-Host "自签名证书指纹: $Thumbprint" -ForegroundColor DarkGray
}

if ($Pfx) {
    if (-not (Test-Path $Pfx)) { throw "找不到 PFX：$Pfx" }
    & $signtool sign /fd SHA256 /td SHA256 /tr $TimestampUrl /f $Pfx /p $PfxPassword $File
}
elseif ($Thumbprint) {
    & $signtool sign /fd SHA256 /td SHA256 /tr $TimestampUrl /sha1 $Thumbprint $File
}
else {
    throw '请给 -Pfx（含密码）或 -Thumbprint，或用 -SelfSign 做本地测试'
}

if ($LASTEXITCODE -ne 0) { throw "签名失败（signtool 退出码 $LASTEXITCODE）" }

& $signtool verify /pa /v $File | Out-Null
$sig = Get-AuthenticodeSignature $File
Write-Host ("签名状态: {0}" -f $sig.Status) -ForegroundColor Green
Write-Host ("签名者  : {0}" -f $sig.SignerCertificate.Subject)
