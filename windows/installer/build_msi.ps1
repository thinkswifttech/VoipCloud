[CmdletBinding()]
param(
  [string]$Configuration = "Release",
  [string]$CertificateThumbprint = $env:VOIPCLOUD_WINDOWS_SIGNING_THUMBPRINT,
  [string]$TimestampUrl = "http://timestamp.digicert.com",
  [string]$ShortBuildDrive = "V:",
  # Extra build-time flags on top of config\production.json, e.g.
  # -AdditionalDefines "BLF_FEED_ENABLED=true"
  [string[]]$AdditionalDefines = @()
)

$ErrorActionPreference = "Stop"
$projectRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$productionConfig = Join-Path $projectRoot "config\production.json"
$pubspec = Join-Path $projectRoot "pubspec.yaml"
$linphoneDll = Join-Path $projectRoot `
  "windows\third_party\linphone\linphone-sdk\win64\bin\liblinphone.dll"

if (-not (Test-Path -LiteralPath $linphoneDll)) {
  throw "The pinned Linphone Windows SDK is missing. Follow windows/third_party/linphone/README.md before packaging."
}
if (-not (Test-Path -LiteralPath $productionConfig)) {
  throw "The required Windows production configuration is missing: $productionConfig"
}
if (-not (Test-Path -LiteralPath $pubspec)) {
  throw "The Flutter package manifest is missing: $pubspec"
}
$pubspecText = Get-Content -LiteralPath $pubspec -Raw
$versionMatch = [regex]::Match(
  $pubspecText,
  '(?m)^version:\s*(?<version>\d+\.\d+\.\d+)\+(?<build>\d+)\s*$'
)
if (-not $versionMatch.Success) {
  throw "pubspec.yaml must use the release version format x.y.z+build."
}
$releaseVersion = $versionMatch.Groups['version'].Value
$releaseBuild = $versionMatch.Groups['build'].Value
$releaseFileName = "VoipCloud-$releaseVersion+$releaseBuild-windows-x64-user.msi"
$productionValues = Get-Content -LiteralPath $productionConfig -Raw |
  ConvertFrom-Json -AsHashtable
if ($productionValues["APP_ENV"] -ne "production") {
  throw "config\production.json must set APP_ENV to production."
}

function Resolve-Executable {
  param(
    [Parameter(Mandatory = $true)][string]$Name,
    [string[]]$Candidates = @()
  )

  $command = Get-Command $Name -ErrorAction SilentlyContinue
  if ($null -ne $command) { return $command.Source }
  foreach ($candidate in $Candidates) {
    if (-not [string]::IsNullOrWhiteSpace($candidate) -and
        (Test-Path -LiteralPath $candidate)) {
      return $candidate
    }
  }
  return $null
}

$programFilesX86 = ${env:ProgramFiles(x86)}
if ([string]::IsNullOrWhiteSpace($programFilesX86)) {
  $programFilesX86 = [Environment]::GetFolderPath(
    [Environment+SpecialFolder]::ProgramFilesX86
  )
}
if ([string]::IsNullOrWhiteSpace($programFilesX86) -and
    (Test-Path -LiteralPath "C:\Program Files (x86)")) {
  $programFilesX86 = "C:\Program Files (x86)"
}
if ([string]::IsNullOrWhiteSpace($programFilesX86)) {
  throw "Unable to locate the 32-bit Program Files directory."
}
if ([string]::IsNullOrWhiteSpace(${env:ProgramFiles(x86)})) {
  Set-Item -Path 'Env:ProgramFiles(x86)' -Value $programFilesX86
}

$vswhere = Join-Path $programFilesX86 `
  "Microsoft Visual Studio\Installer\vswhere.exe"
$visualStudio = $null
if (Test-Path -LiteralPath $vswhere) {
  $visualStudio = & $vswhere -latest -products * `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
    -property installationPath
}

$flutter = Resolve-Executable "flutter" @(
  $(if ($env:FLUTTER_ROOT) {
      Join-Path $env:FLUTTER_ROOT "bin\flutter.bat"
    }),
  "D:\coding\Flutter_SDK\flutter\bin\flutter.bat"
)
$cmakeBin = if ($visualStudio) {
  Join-Path $visualStudio `
    "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
} else { $null }
$cmake = Resolve-Executable "cmake" @(
  $(if ($cmakeBin) { Join-Path $cmakeBin "cmake.exe" })
)
$cpack = Resolve-Executable "cpack" @(
  $(if ($cmakeBin) { Join-Path $cmakeBin "cpack.exe" })
)

foreach ($tool in @{
    flutter = $flutter
    cmake = $cmake
    cpack = $cpack
  }.GetEnumerator()) {
  if ([string]::IsNullOrWhiteSpace($tool.Value)) {
    throw "Required command '$($tool.Key)' was not found."
  }
}

$windowsKitBin = Join-Path $programFilesX86 "Windows Kits\10\bin"
$signToolCandidates = @()
if (Test-Path -LiteralPath $windowsKitBin) {
  $signToolCandidates = Get-ChildItem -LiteralPath $windowsKitBin `
    -Directory -ErrorAction SilentlyContinue |
    Sort-Object Name -Descending |
    ForEach-Object { Join-Path $_.FullName "x64\signtool.exe" }
}
$signTool = Resolve-Executable "signtool" $signToolCandidates

$wixRoots = @(
  "$programFilesX86\WiX Toolset v3.14",
  "$programFilesX86\WiX Toolset v3.11",
  "$env:ProgramFiles\WiX Toolset v3.14",
  "$env:ProgramFiles\WiX Toolset v3.11"
)
$wixRoot = $wixRoots | Where-Object {
  (Test-Path -LiteralPath (Join-Path $_ "bin\candle.exe")) -and
  (Test-Path -LiteralPath (Join-Path $_ "bin\light.exe"))
} | Select-Object -First 1
if ([string]::IsNullOrWhiteSpace($wixRoot)) {
  throw "WiX Toolset 3.14 was not found. Install WiXToolset.WiXToolset before packaging."
}
$env:WIX = $wixRoot

$buildProjectRoot = $projectRoot
$mappedDrive = $false
if ($projectRoot.Length -gt 100) {
  if (Get-PSDrive -Name $ShortBuildDrive.TrimEnd(':') `
      -ErrorAction SilentlyContinue) {
    throw "$ShortBuildDrive is already in use; pass a free -ShortBuildDrive."
  }
  $projectParent = Split-Path -Parent $projectRoot
  & subst.exe $ShortBuildDrive $projectParent
  if ($LASTEXITCODE -ne 0) {
    throw "Unable to create temporary $ShortBuildDrive build mapping."
  }
  $mappedDrive = $true
  $buildProjectRoot = Join-Path `
    "$ShortBuildDrive\" (Split-Path -Leaf $projectRoot)

  # MSVC still applies a 260-character limit to some generated object paths.
  # Flutter also records the temporary drive letter in its generated state.
  # Clear only known generated locations before configuring against the new
  # mapping so a previous W:/V: build cannot poison this release.
  $generatedPaths = @(
    (Join-Path $projectRoot "build\windows"),
    (Join-Path $projectRoot ".dart_tool\flutter_build"),
    (Join-Path $projectRoot ".dart_tool\hooks_runner"),
    (Join-Path $projectParent "VoipCloud\windows")
  )
  $allowedRoots = @(
    ([IO.Path]::GetFullPath($projectRoot).TrimEnd('\') + '\'),
    ([IO.Path]::GetFullPath(
        (Join-Path $projectParent "VoipCloud")
      ).TrimEnd('\') + '\')
  )
  foreach ($generatedPath in $generatedPaths) {
    $resolvedGeneratedPath = [IO.Path]::GetFullPath($generatedPath)
    $allowed = $false
    foreach ($allowedRoot in $allowedRoots) {
      if ($resolvedGeneratedPath.StartsWith(
          $allowedRoot,
          [System.StringComparison]::OrdinalIgnoreCase)) {
        $allowed = $true
        break
      }
    }
    if (-not $allowed) {
      throw "Refusing to clean generated path outside approved roots: $resolvedGeneratedPath"
    }
    if (Test-Path -LiteralPath $resolvedGeneratedPath) {
      Remove-Item -LiteralPath $resolvedGeneratedPath -Recurse -Force
    }
  }
}

# Flutter 3.41 can omit the C++ wrapper sources when a project is reached via
# SUBST. Keep the SDK source ready, but copy it only after Flutter's configure
# pass because that pass recreates the ephemeral directory.
$flutterRoot = Split-Path -Parent (Split-Path -Parent $flutter)
$wrapperSource = Join-Path $flutterRoot `
  "bin\cache\artifacts\engine\windows-x64\cpp_client_wrapper"

Push-Location $buildProjectRoot
try {
  # Dependencies are resolved before release packaging. Avoid an implicit
  # network-backed `pub get` making an otherwise reproducible MSI build hang.
  $mappedProductionConfig = Join-Path $buildProjectRoot `
    "config\production.json"
  $extraDefineArguments = @($AdditionalDefines | ForEach-Object { "--dart-define=$_" })
  & $flutter build windows --release --no-pub --config-only `
    "--dart-define-from-file=$mappedProductionConfig" @extraDefineArguments
  if ($LASTEXITCODE -ne 0) {
    throw "Flutter Windows release configuration failed."
  }

  # Flutter may honor a configured build directory outside the project root.
  # Search only the mapped project parent and select its newest CPack file,
  # keeping the path on the short drive for CMake consistency. Incremental
  # Flutter builds do not necessarily refresh CPackConfig.cmake's timestamp.
  $buildSearchRoot = Split-Path -Parent $buildProjectRoot
  $cpackConfig = Get-ChildItem -Path $buildSearchRoot `
    -Filter "CPackConfig.cmake" -Recurse -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending |
    Select-Object -First 1
  if ($null -eq $cpackConfig) {
    throw "CPackConfig.cmake was not generated by the Windows build."
  }

  $generatedConfig = Join-Path $buildProjectRoot `
    "windows\flutter\ephemeral\generated_config.cmake"
  if (-not (Test-Path -LiteralPath $generatedConfig)) {
    throw "Flutter did not generate its Windows configuration."
  }
  $generatedConfigText = Get-Content -LiteralPath $generatedConfig -Raw
  foreach ($entry in $productionValues.GetEnumerator()) {
    # JSON booleans must be compared the way Flutter writes them ("true", not
    # PowerShell's "True").
    $entryValue = if ($entry.Value -is [bool]) {
      $entry.Value.ToString().ToLowerInvariant()
    } else {
      $entry.Value
    }
    $define = "$($entry.Key)=$entryValue"
    $encodedDefine = [Convert]::ToBase64String(
      [Text.Encoding]::UTF8.GetBytes($define)
    )
    if (-not $generatedConfigText.Contains($encodedDefine)) {
      throw "Flutter omitted production define '$($entry.Key)'."
    }
  }
  foreach ($define in $AdditionalDefines) {
    $encodedDefine = [Convert]::ToBase64String(
      [Text.Encoding]::UTF8.GetBytes($define)
    )
    if (-not $generatedConfigText.Contains($encodedDefine)) {
      throw "Flutter omitted additional define '$define'."
    }
  }
  Write-Host "Verified config\production.json in generated Windows defines."

  $wrapperTarget = Join-Path $buildProjectRoot `
    "windows\flutter\ephemeral\cpp_client_wrapper"
  if (Test-Path -LiteralPath $wrapperSource) {
    New-Item -ItemType Directory -Force -Path $wrapperTarget | Out-Null
    Copy-Item -Path (Join-Path $wrapperSource "*") `
      -Destination $wrapperTarget -Recurse -Force
  }

  $cmakeBuildDirectory = Split-Path -Parent $cpackConfig.FullName
  & $cmake --build $cmakeBuildDirectory --config $Configuration `
    --target INSTALL
  if ($LASTEXITCODE -ne 0) { throw "Flutter Windows release build failed." }

  $outputDirectory = Join-Path $buildProjectRoot "build\windows\msi"
  New-Item -ItemType Directory -Force -Path $outputDirectory | Out-Null
  & $cmake -S (Join-Path $buildProjectRoot "windows") `
    -B $cmakeBuildDirectory -DVOIPCLOUD_CPACK_INSTALL=ON
  if ($LASTEXITCODE -ne 0) {
    throw "Unable to configure the relative CPack install graph."
  }
  try {
    & $cpack -G WIX -C $Configuration --config $cpackConfig.FullName `
      -B $outputDirectory
    if ($LASTEXITCODE -ne 0) {
      throw "CPack/WiX MSI generation failed. Install WiX Toolset and retry."
    }
  } finally {
    # Leave the generated tree usable by normal `flutter build windows`, whose
    # INSTALL target writes directly to the runner Release directory.
    & $cmake -S (Join-Path $buildProjectRoot "windows") `
      -B $cmakeBuildDirectory -DVOIPCLOUD_CPACK_INSTALL=OFF
    if ($LASTEXITCODE -ne 0) {
      Write-Warning "Unable to restore the normal Flutter install graph."
    }
  }

  $msi = Get-ChildItem -Path $outputDirectory -Filter "*.msi" |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
  if ($null -eq $msi) { throw "MSI generation completed without an MSI output." }

  $releaseMsiPath = Join-Path $outputDirectory $releaseFileName
  if ($msi.FullName -ne $releaseMsiPath) {
    Move-Item -LiteralPath $msi.FullName -Destination $releaseMsiPath -Force
    $msi = Get-Item -LiteralPath $releaseMsiPath
  }

  # A package without these cannot start calls on a clean PC ("calling engine
  # could not be loaded"). Fail here instead of shipping it.
  $requiredFiles = @(
    "liblinphone.dll", "bctoolbox.dll", "belle-sip.dll", "mediastreamer2.dll",
    "ortp.dll", "lime.dll", "belr.dll", "belcard.dll", "xml2.dll",
    "xerces-c.dll", "zlib1.dll", "soci_core_4_0.dll", "sqlite3.dll",
    "ZXing.dll", "hidapi.dll", "jsoncpp.dll", "turbojpeg.dll",
    "msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"
  )
  $installer = New-Object -ComObject WindowsInstaller.Installer
  $database = $installer.GetType().InvokeMember(
    "OpenDatabase", "InvokeMethod", $null, $installer, @($msi.FullName, 0))
  $view = $database.GetType().InvokeMember(
    "OpenView", "InvokeMethod", $null, $database,
    @("SELECT FileName FROM File"))
  $view.GetType().InvokeMember("Execute", "InvokeMethod", $null, $view, $null) |
    Out-Null
  $packaged = @()
  while ($true) {
    $record = $view.GetType().InvokeMember(
      "Fetch", "InvokeMethod", $null, $view, $null)
    if ($null -eq $record) { break }
    $name = $record.GetType().InvokeMember(
      "StringData", "GetProperty", $null, $record, @(1))
    $packaged += (($name -split '\|')[-1]).ToLowerInvariant()
  }
  $view.GetType().InvokeMember("Close", "InvokeMethod", $null, $view, $null) |
    Out-Null
  # Release the package: Windows Installer keeps it open (and unsignable)
  # until these COM objects are freed.
  foreach ($com in @($record, $view, $database, $installer)) {
    if ($null -ne $com) {
      [void][Runtime.InteropServices.Marshal]::ReleaseComObject($com)
    }
  }
  $record = $view = $database = $installer = $null
  [GC]::Collect()
  [GC]::WaitForPendingFinalizers()
  $absent = $requiredFiles | Where-Object { $packaged -notcontains $_.ToLowerInvariant() }
  if ($absent) {
    throw "The MSI is missing required files: $($absent -join ', '). Check windows/third_party/linphone and the Visual C++ runtime, then rebuild."
  }
  Write-Host "MSI contains all $($requiredFiles.Count) required calling-engine and runtime files."

  if (-not [string]::IsNullOrWhiteSpace($CertificateThumbprint)) {
    if ([string]::IsNullOrWhiteSpace($signTool)) {
      throw "signtool is required when a signing thumbprint is supplied."
    }
    # A virus scanner or sync client can hold the new file for a few seconds.
    for ($attempt = 1; $attempt -le 6; $attempt++) {
      & $signTool sign /sha1 $CertificateThumbprint /fd SHA256 `
        /tr $TimestampUrl /td SHA256 $msi.FullName
      if ($LASTEXITCODE -eq 0) { break }
      if ($attempt -eq 6) { throw "MSI Authenticode signing failed." }
      Start-Sleep -Seconds 10
    }
    & $signTool verify /pa /v $msi.FullName
    if ($LASTEXITCODE -ne 0) { throw "MSI signature verification failed." }
  } else {
    Write-Warning "MSI is unsigned. Production distribution requires an Authenticode certificate."
  }

  Get-FileHash -Algorithm SHA256 -LiteralPath $msi.FullName
  Write-Host "MSI: $($msi.FullName)"
} finally {
  Pop-Location
  if ($mappedDrive) {
    & subst.exe $ShortBuildDrive /D
  }
}
