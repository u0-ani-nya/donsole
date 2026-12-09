# Self-sign / sign donsole-t.exe with an Authenticode certificate.
#
# 三种用法（都在普通 cmd / PowerShell 里跑，不要通过任何沙箱）：
#   1) 自签名（测试用，会生成证书并加进当前用户证书库，可选 -Trust 让它在本机变"受信任"）：
#        powershell -ExecutionPolicy Bypass -File selfsign.ps1 -Trust
#   2) 用 PFX（CA 签发的代码签名证书，最常见）：
#        powershell -ExecutionPolicy Bypass -File selfsign.ps1 -Pfx mycert.pfx -PfxPassword '***'
#   3) 用 PEM（证书 + 私钥），会自动用 openssl 转成临时 PFX：
#        powershell -ExecutionPolicy Bypass -File selfsign.ps1 -Pem cert.pem -Key key.pem
#
# 说明：Authenticode 需要「代码签名证书」(EKU = 1.3.6.1.5.5.7.3.3) + 私钥。
#       域名的 TLS 证书（serverAuth）不能用来签 exe。
param(
    [string]$Exe = "",
    [string]$Pfx = "",
    [string]$PfxPassword = $env:DONSOLE_PFX_PASSWORD,
    [string]$Pem = "",
    [string]$Key = "",
    [string]$Thumbprint = "",
    [switch]$Trust,
    [string]$Subject = "CN=donsole (self-signed)",
    [string]$TimestampUrl = "http://timestamp.digicert.com"
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $Exe) { $Exe = Join-Path $root 'dist\donsole-t.exe' }
if (-not (Test-Path $Exe)) { throw "exe not found: $Exe" }

function Find-SignTool {
    foreach ($base in @("$env:ProgramFiles(x86)\Windows Kits\10\bin", 'C:\Program Files (x86)\Windows Kits\10\bin')) {
        if (Test-Path $base) {
            $t = Get-ChildItem $base -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
                 Where-Object { $_.FullName -match 'x64' } |
                 Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
            if ($t) { return $t }
        }
    }
    return $null
}

function Find-OpenSsl {
    $c = Get-Command openssl.exe -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    $git = Get-ChildItem 'C:\Program Files\Git' -Recurse -Filter openssl.exe -ErrorAction SilentlyContinue |
           Select-Object -First 1 -ExpandProperty FullName
    return $git
}

$signtool = Find-SignTool
if (-not $signtool) { throw "signtool.exe not found (install Windows SDK signing tools)" }
Write-Host "signtool: $signtool" -ForegroundColor DarkGray

$cert = $null
$tempPfx = $null

if ($Pem) {
    if (-not (Test-Path $Pem)) { throw "pem not found: $Pem" }
    if (-not $Key) { throw "-Pem 需要同时给 -Key（私钥 PEM）" }
    if (-not (Test-Path $Key)) { throw "key not found: $Key" }
    $openssl = Find-OpenSsl
    if (-not $openssl) { throw "openssl 不可用，无法把 PEM 转成 PFX（装 Git for Windows 或 OpenSSL 后重试）" }
    if (-not $PfxPassword) {
        $PfxPassword = [Guid]::NewGuid().ToString('N')
        Write-Host "临时 PFX 密码（本次会话自动生成）" -ForegroundColor DarkGray
    }
    $tempPfx = Join-Path $env:TEMP ("donsole-" + [Guid]::NewGuid().ToString('N') + ".pfx")
    & $openssl pkcs12 -export -out $tempPfx -inkey $Key -in $Pem -passout ("pass:" + $PfxPassword)
    if ($LASTEXITCODE -ne 0) { throw "openssl 转换 PEM -> PFX 失败" }
    $Pfx = $tempPfx
    Write-Host "PEM -> PFX: $tempPfx" -ForegroundColor DarkGray
}

if ($Pfx) {
    if (-not (Test-Path $Pfx)) { throw "pfx not found: $Pfx" }
    & $signtool sign /fd SHA256 /td SHA256 /tr $TimestampUrl /f $Pfx /p $PfxPassword $Exe
    if ($LASTEXITCODE -ne 0) {
        Write-Host "时间戳服务器失败，改为不带时间戳签名..." -ForegroundColor Yellow
        & $signtool sign /fd SHA256 /f $Pfx /p $PfxPassword $Exe
    }
} else {
    # 自签名 / 指定指纹
    if ($Thumbprint) {
        $cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Thumbprint -eq $Thumbprint } | Select-Object -First 1
        if (-not $cert) { throw "证书库里找不到指纹 $Thumbprint" }
    } else {
        $cert = Get-ChildItem Cert:\CurrentUser\My |
                Where-Object { $_.Subject -eq $Subject -and $_.HasPrivateKey } |
                Sort-Object NotAfter -Descending | Select-Object -First 1
        if (-not $cert) {
            Write-Host "creating self-signed code signing certificate..." -ForegroundColor Yellow
            $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $Subject `
                -CertStoreLocation 'Cert:\CurrentUser\My' -NotAfter (Get-Date).AddYears(3)
        } else {
            Write-Host "reusing certificate: $($cert.Thumbprint)" -ForegroundColor DarkGray
        }
    }
    & $signtool sign /fd SHA256 /td SHA256 /tr $TimestampUrl /sha1 $cert.Thumbprint $Exe
    if ($LASTEXITCODE -ne 0) {
        Write-Host "时间戳服务器失败，改为不带时间戳签名..." -ForegroundColor Yellow
        & $signtool sign /fd SHA256 /sha1 $cert.Thumbprint $Exe
    }
}

$sig = Get-AuthenticodeSignature $Exe
Write-Host ("signature: {0}" -f $sig.Status) -ForegroundColor $(if ($sig.Status -eq 'Valid') { 'Green' } else { 'Yellow' })
Write-Host ("signer   : {0}" -f $sig.SignerCertificate.Subject)

# 自签名证书：导出公钥证书，可选加入本机信任
if ($cert) {
    $cerPath = Join-Path $root 'donsole-selfsigned.cer'
    Export-Certificate -Cert $cert -FilePath $cerPath -Force | Out-Null
    Write-Host "public cert: $cerPath" -ForegroundColor Green
    if ($Trust) {
        certutil -addstore -user Root $cerPath | Out-Null
        certutil -addstore -user TrustedPublisher $cerPath | Out-Null
        Write-Host "certificate added to Trusted Root + Trusted Publishers (current user)" -ForegroundColor Green
        $sig = Get-AuthenticodeSignature $Exe
        Write-Host ("signature after trust: {0}" -f $sig.Status) -ForegroundColor Green
    }
    Write-Host "thumbprint: $($cert.Thumbprint)"
}

if ($tempPfx -and (Test-Path $tempPfx)) { Remove-Item $tempPfx -Force -ErrorAction SilentlyContinue }
