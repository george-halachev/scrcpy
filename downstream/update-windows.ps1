<#
Move our commits onto an upstream scrcpy release, rebuild, and deploy, in one step:

    pwsh -File downstream\update-windows.ps1              # latest upstream release
    pwsh -File downstream\update-windows.ps1 -Tag v5.1    # a specific release
    pwsh -File downstream\update-windows.ps1 -NoRebase    # just rebuild and deploy the current master
    pwsh -File downstream\update-windows.ps1 -NoRebase -NoDeploy   # only build, into %TEMP%\scrcpy-downstream\staging

1. Fetches upstream tags and rebases master (upstream tag + our commits) onto the release tag, then
   force-pushes master to origin. On a conflict it stops: resolve, `git rebase --continue`, rerun with -NoRebase.
2. Downloads the official Windows release into <DeployRoot>\official-<version> (its DLLs are reused).
3. Builds the server (Gradle) and the client (MSYS2 UCRT64), hidden and at below-normal priority.
4. Deploys into <DeployRoot>\custom. Files in use are renamed to *.old first; our hidden "Phone" session is
   closed so that Phone.ahk restarts it on the new build within seconds.
#>
param(
    [string]$Tag,
    [switch]$NoRebase,
    [switch]$NoDeploy,
    [string]$DeployRoot = 'D:\Software\Portable\Android-tools\scrcpy',
    [string]$Msys2 = 'D:\Software\Portable\msys64'
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
Set-Location $repo

function Invoke-Hidden([string]$file, [string[]]$arguments, [string]$log) {
    $p = Start-Process -FilePath $file -ArgumentList $arguments -WorkingDirectory $repo -WindowStyle Hidden `
        -RedirectStandardOutput $log -RedirectStandardError "$log.err" -PassThru
    try { $p.PriorityClass = 'BelowNormal' } catch {}
    $p.WaitForExit()
    if ($p.ExitCode -ne 0) {
        Get-Content $log, "$log.err" -Tail 30 | Write-Host
        throw "$file failed with exit code $($p.ExitCode) (log: $log)"
    }
}

$logDir = Join-Path ([IO.Path]::GetTempPath()) 'scrcpy-downstream'
New-Item -ItemType Directory -Force $logDir | Out-Null

# 1. Rebase onto the release
git fetch -q upstream --tags
if (-not $Tag) {
    $Tag = git tag -l 'v*' | Where-Object { $_ -match '^v\d+(\.\d+)*$' } |
        Sort-Object { [version]($_.TrimStart('v') + ('.0' * (3 - ($_.Split('.').Count - 1)))) } | Select-Object -Last 1
}
$base = git describe --tags --abbrev=0 master
Write-Host "Upstream release: $Tag (current base: $base)"
if (-not $NoRebase -and $Tag -ne $base) {
    git checkout -q master
    git rebase --onto $Tag $base master
    if ($LASTEXITCODE -ne 0) { throw "Rebase conflict: resolve it, git rebase --continue, then rerun with -NoRebase" }
    git push -q --force-with-lease origin master
    Write-Host "master rebased onto $Tag and pushed"
}
$version = (git describe --tags --abbrev=0 master).TrimStart('v')

# 2. Official release (for its DLLs)
$official = Join-Path $DeployRoot "official-$version"
if (-not (Test-Path (Join-Path $official 'scrcpy.exe'))) {
    $zip = Join-Path $logDir "scrcpy-win64-v$version.zip"
    Invoke-WebRequest "https://github.com/Genymobile/scrcpy/releases/download/v$version/scrcpy-win64-v$version.zip" -OutFile $zip
    $tmp = Join-Path $logDir "official-$version"
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    Expand-Archive $zip $tmp
    $inner = Get-ChildItem $tmp -Directory | Select-Object -First 1
    New-Item -ItemType Directory -Force $official | Out-Null
    Copy-Item (Join-Path $inner.FullName '*') $official -Recurse -Force
    Write-Host "Official release extracted to $official"
}

# 3. Build into a staging directory
$staging = Join-Path $logDir 'staging'
Remove-Item $staging -Recurse -Force -ErrorAction SilentlyContinue
$env:MSYSTEM = 'UCRT64'
$buildScript = Join-Path $logDir 'build.sh'
$fwd = { param($p) $p -replace '\\', '/' }
[IO.File]::WriteAllText($buildScript, @"
set -e
cd "`$(cygpath -u '$(& $fwd $repo)')"
OFFICIAL="`$(cygpath -u '$(& $fwd $official)')" downstream/build-windows.sh "`$(cygpath -u '$(& $fwd $staging)')"
"@.Replace("`r`n", "`n"))
Invoke-Hidden (Join-Path $Msys2 'usr\bin\bash.exe') @('-l', (& $fwd $buildScript)) (Join-Path $logDir 'build.log')
Start-Process -FilePath (Join-Path $repo 'gradlew.bat') -ArgumentList '--stop' -WorkingDirectory $repo -WindowStyle Hidden -Wait
Write-Host "Built into $staging"
if ($NoDeploy) { return }

# 4. Deploy
$custom = Join-Path $DeployRoot 'custom'
New-Item -ItemType Directory -Force $custom | Out-Null
Get-CimInstance Win32_Process -Filter "Name='scrcpy.exe'" | Where-Object { $_.CommandLine -match 'window-title=Phone' } |
    ForEach-Object { Stop-Process -Id $_.ProcessId -Force }
Get-ChildItem $custom -Filter '*.old' | Remove-Item -Force -ErrorAction SilentlyContinue
foreach ($f in Get-ChildItem $staging -File) {
    $dest = Join-Path $custom $f.Name
    if (Test-Path $dest) {
        try { Remove-Item $dest -Force } catch { Move-Item $dest "$dest.$([DateTime]::Now.Ticks).old" -Force }
    }
    Copy-Item $f.FullName $dest
}
Write-Host "Deployed scrcpy $version (our build) to $custom"
