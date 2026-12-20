$ErrorActionPreference = "Continue"
$ProgressPreference = "SilentlyContinue"

function Say($m) { Write-Host "### $m" }

$root = $PSScriptRoot
$outDir = Join-Path $root "out"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
Say "workspace = $root"

# ---------- 1. nuget.exe ----------
$nuget = Join-Path $root "nuget.exe"
if (-not (Test-Path $nuget)) {
    Say "downloading nuget.exe"
    Invoke-WebRequest -Uri "https://dist.nuget.org/win-x86-commandline/latest/nuget.exe" -OutFile $nuget -TimeoutSec 180
}

# ---------- 2. WDK via NuGet ----------
$wdkDir = Join-Path $root "wdk"
New-Item -ItemType Directory -Force -Path $wdkDir | Out-Null
foreach ($pkg in @("Microsoft.Windows.WDK.x64", "Microsoft.Windows.WDK.ARM64")) {
    Say "installing $pkg"
    & $nuget install $pkg -Version 10.0.28000.3231 -OutputDirectory $wdkDir -NonInteractive -DirectDownload 2>&1 | Select-Object -Last 3
}

# ---------- 3. headers ----------
$ntddk = Get-ChildItem $wdkDir -Recurse -Filter "ntddk.h" -ErrorAction SilentlyContinue |
         Where-Object { $_.DirectoryName -like "*\km" } | Select-Object -First 1
if (-not $ntddk) { Say "ntddk.h NOT FOUND"; exit 1 }
$kmInc = $ntddk.DirectoryName
$verDir = Split-Path $kmInc -Parent
Say "km inc  = $kmInc"
Say "ver dir = $verDir"

$sharedInc = (Get-ChildItem $wdkDir -Recurse -Filter "spb.h" -ErrorAction SilentlyContinue |
              Where-Object { $_.DirectoryName -like "*\shared" } | Select-Object -First 1).DirectoryName
Say "shared  = $sharedInc"

# ---------- 4. libs ----------
$kmLib = (Get-ChildItem $wdkDir -Recurse -Filter "ntoskrnl.lib" -ErrorAction SilentlyContinue |
          Where-Object { $_.DirectoryName -like "*\km\arm64" } | Select-Object -First 1).DirectoryName
Say "km lib  = $kmLib"
if (-not $kmLib) { Say "MISSING ntoskrnl.lib"; exit 1 }

# ---------- 5. MSVC arm64 ----------
$cl = Get-ChildItem "C:\Program Files\Microsoft Visual Studio" -Recurse -Filter "cl.exe" -ErrorAction SilentlyContinue |
      Where-Object { $_.FullName -match "Hostx64\\arm64\\cl\.exe$" } | Select-Object -First 1
if (-not $cl) { Say "arm64 cl.exe NOT FOUND"; exit 1 }
$clDir = $cl.DirectoryName
$link = Join-Path $clDir "link.exe"
Say "cl = $($cl.FullName)"

# ---------- 6. compile ----------
$objDir = Join-Path $root "obj"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$msvcInc = $null
$p = $clDir
for ($k = 0; $k -lt 4 -and $p; $k++) {
    if ((Split-Path $p -Leaf) -eq "bin") { $msvcInc = Join-Path (Split-Path $p -Parent) "include"; break }
    $p = Split-Path $p -Parent
}
Say "msvc inc = $msvcInc"
if (-not $msvcInc -or -not (Test-Path (Join-Path $msvcInc "excpt.h"))) {
    $e = Get-ChildItem "C:\Program Files\Microsoft Visual Studio" -Recurse -Filter "excpt.h" -ErrorAction SilentlyContinue |
         Where-Object { $_.FullName -notmatch "Hostx64\\x86" } | Select-Object -First 1
    if ($e) { $msvcInc = $e.DirectoryName }
    Say "msvc inc fallback = $msvcInc"
}

$incArgs = @("/I$kmInc", "/I$sharedInc", "/I$verDir\ucrt")
$ucrtInc = (Get-ChildItem $wdkDir -Recurse -Filter "ctype.h" -ErrorAction SilentlyContinue |
            Where-Object { $_.DirectoryName -like "*\ucrt" } | Select-Object -First 1).DirectoryName
if ($ucrtInc -and $ucrtInc -ne (Join-Path $verDir "ucrt")) { $incArgs += "/I$ucrtInc" }
if ($msvcInc) { $incArgs += "/I$msvcInc" }
Say "includes: $($incArgs -join ' ')"

$defs = @("/D_ARM64_", "/DARM64", "/D_WIN64", "/DNT", "/D_WDM", "/D_UNICODE", "/DUNICODE")
$src = Join-Path $root "src\lgv30bl.c"
$compile = @("/c", "/nologo", "/GS-", "/Zl", "/O2", "/W3", "/WX-") + $defs + $incArgs + @("/Fo:$objDir\", $src)
Say "cl $($compile -join ' ')"
& $cl.FullName @compile 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { Say "COMPILE FAILED ($LASTEXITCODE)"; exit 1 }

# ---------- 7. link ----------
$sysPath = Join-Path $outDir "lgv30bl.sys"

$allArmLibDirs = Get-ChildItem $wdkDir -Recurse -Filter "*.lib" -ErrorAction SilentlyContinue |
                 Where-Object { $_.FullName -match "arm64" } |
                 Select-Object -ExpandProperty DirectoryName -Unique
$libPaths = @("/LIBPATH:$kmLib")
foreach ($d in $allArmLibDirs) { if ($d -ne $kmLib) { $libPaths += "/LIBPATH:$d" } }

$libs = @()
foreach ($n in @("ntoskrnl.lib", "hal.lib", "BufferOverflowK.lib", "wdmsec.lib",
                 "libcntpr.lib", "ntstrsafe.lib", "intrincs.lib", "vcruntime.lib")) {
    $f = Get-ChildItem $wdkDir -Recurse -Filter $n -ErrorAction SilentlyContinue |
         Where-Object { $_.FullName -match "arm64" } | Select-Object -First 1
    if ($f) { $libs += $f.Name } else { Say "lib $n MISSING" }
}
Say "libs = $($libs -join ', ')"

$linkArgs = @("/NOLOGO", "/DRIVER", "/SUBSYSTEM:NATIVE", "/MACHINE:ARM64", "/ENTRY:DriverEntry",
              "/NODEFAULTLIB", "/OPT:REF", "/OPT:ICF", "/INCREMENTAL:NO", "/OUT:$sysPath") +
            $libPaths + @("$objDir\lgv30bl.obj") + $libs
Say "link $($linkArgs -join ' ')"
& $link @linkArgs 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { Say "LINK FAILED ($LASTEXITCODE)"; exit 1 }
Say "built: $sysPath ($((Get-Item $sysPath).Length) bytes)"

# ---------- 8. sign ----------
$signtool = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\x64\\" } | Select-Object -First 1
Say "signtool = $($signtool.FullName)"

$pfx = Join-Path $root "bl.pfx"
$cer = Join-Path $root "bl.cer"
$pwdPlain = "lgv30bl"
$pwd = ConvertTo-SecureString -String $pwdPlain -Force -AsPlainText
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=LGV30 Brightness Driver" `
        -CertStoreLocation "Cert:\CurrentUser\My" -HashAlgorithm SHA256 `
        -KeyExportPolicy Exportable -NotAfter (Get-Date).AddYears(5)
Export-PfxCertificate -Cert $cert -FilePath $pfx -Password $pwd | Out-Null
Export-Certificate -Cert $cert -FilePath $cer | Out-Null
Say "cert thumbprint = $($cert.Thumbprint)"
& $signtool.FullName sign /fd SHA256 /f $pfx /p $pwdPlain /v $sysPath 2>&1 | ForEach-Object { Write-Host $_ }

Copy-Item $cer (Join-Path $outDir "bl.cer") -Force
Get-ChildItem $outDir -Recurse -File | ForEach-Object { Say ("artifact: " + $_.FullName + "  " + $_.Length + " bytes") }
