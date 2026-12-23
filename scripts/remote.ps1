<#
.SYNOPSIS
  Run a command on the remote Linux test machine / sync the workspace.

.DESCRIPTION
  This Windows workstation has no sshpass; OpenSSH's SSH_ASKPASS_REQUIRE=force
  is used to feed the password to ssh.

  Usage:
    scripts\remote.ps1 -Target x86    -Command "uname -a"
    scripts\remote.ps1 -Target jetson -Command "g++ --version"
    scripts\remote.ps1 -Target x86    -Push
    scripts\remote.ps1 -Target x86    -Push -Fresh -Dir /tmp/keel
    scripts\remote.ps1 -Target x86    -Dir /tmp/keel -InRepo -Command "bash scripts/build_linux.sh"

  Targets: x86 | rk3588 | jetson | host171

  NOTE: keep this file ASCII-only. If it is edited with a tool that decodes it
  using the ANSI code page and rewrites it as UTF-8, non-ASCII comments can lose
  their line breaks and silently comment out the following statements.
#>
param(
  [Parameter(Mandatory = $true)][ValidateSet('x86', 'rk3588', 'jetson', 'host171')][string]$Target,
  [string]$Command,
  [switch]$Push,
  [switch]$Fresh,
  [string]$Dir = '/tmp/keel',
  [switch]$InRepo
)

# The remote login shell writes a welcome banner to stderr; PowerShell would
# treat that as a terminating NativeCommandError. Failures are checked through
# $LASTEXITCODE explicitly.
$ErrorActionPreference = 'Continue'

# $PSScriptRoot is empty in some -File invocation contexts; fall back to
# $MyInvocation.
$selfDir = $PSScriptRoot
if (-not $selfDir) { $selfDir = Split-Path -Parent $MyInvocation.MyCommand.Path }
if (-not $selfDir) { throw 'cannot locate script directory' }
$root = Split-Path -Parent $selfDir

$hosts = @{
  x86    = @{ user = 'breton';   ip = '172.30.2.34' }
  rk3588 = @{ user = 'orangepi'; ip = '172.30.3.55' }
  jetson  = @{ user = 'nvidia';   ip = '172.30.13.200' }
  host171 = @{ user = 'media';    ip = '172.30.2.171' }
}
$h = $hosts[$Target]
$pw = $null
$specificName = "KEEL_SSH_PASSWORD_$($Target.ToUpper())"
$specific = [Environment]::GetEnvironmentVariable($specificName)
if ($specific) {
  $pw = $specific
} elseif ($env:KEEL_SSH_PASSWORD) {
  $pw = $env:KEEL_SSH_PASSWORD
} else {
  $machineFile = Join-Path $root 'docs\test-machine'
  if (Test-Path -LiteralPath $machineFile) {
    foreach ($line in Get-Content -LiteralPath $machineFile) {
      $pattern = '^' + [regex]::Escape($h.user) + '@' + [regex]::Escape($h.ip) + '\s+(.+)$'
      if ($line -match $pattern) {
        $rest = $Matches[1].Trim()
        if ($rest -match '空格') { $pw = ' ' } else { $pw = ($rest -split '\s+')[-1] }
        break
      }
    }
  }
}
if ($null -eq $pw) {
  throw "missing SSH password: set $specificName or KEEL_SSH_PASSWORD, or keep local docs/test-machine"
}
$h = @{ user = $h.user; ip = $h.ip; pw = $pw }
$remote = "$($h.user)@$($h.ip)"

# askpass: its own stdout is the password.
# Do not use $env:TEMP: it can be empty in some powershell.exe -File contexts.
$askDir = Join-Path $root 'build\ssh'
New-Item -ItemType Directory -Force -Path $askDir | Out-Null
$ask = Join-Path $askDir 'askpass.cmd'
@'
@echo off
powershell -NoProfile -Command "Write-Output $env:KEEL_SSH_PW"
'@ | Set-Content -Encoding ascii $ask
$env:SSH_ASKPASS = $ask
$env:SSH_ASKPASS_REQUIRE = 'force'
$env:DISPLAY = 'localhost:0'
$env:KEEL_SSH_PW = $h.pw

$known = Join-Path $askDir 'known_hosts'
New-Item -ItemType Directory -Force -Path (Split-Path $known) | Out-Null
$opts = @(
  '-o', 'StrictHostKeyChecking=no',
  '-o', 'GlobalKnownHostsFile=NUL',
  '-o', "UserKnownHostsFile=$known",
  '-o', 'PreferredAuthentications=password',
  '-o', 'PubkeyAuthentication=no',
  '-o', 'ConnectTimeout=15',
  '-o', 'LogLevel=ERROR'
)

# scp does not go through a shell and does not expand ~ or $HOME, so ask the
# remote side for the absolute home path first.
$remoteHome = (& ssh @opts $remote 'echo $HOME' 2>&1 |
    Where-Object { $_ -match '^/' } | Select-Object -First 1)
if (-not $remoteHome) { throw 'cannot resolve remote $HOME' }
$remoteHome = $remoteHome.Trim()
# A -Dir starting with / is used as an absolute path (parallel agents use
# /tmp/keel-xxx so they do not touch a shared checkout).
if ($Dir.StartsWith('/')) { $remoteDir = $Dir } else { $remoteDir = "$remoteHome/$Dir" }

if ($Push) {
  # Unique tarball per invocation. This used to be a fixed build\ssh\keel.tgz,
  # so two agents pushing at the same time deleted each other's file or packed
  # a half-written one -- the tree that landed remotely was not the one the
  # caller had. That caused repeated misdiagnosis during parallel work.
  # NOTE: keep every comment in this file ASCII. powershell.exe 5.1 reads a
  # BOM-less UTF-8 script as ANSI, and some CJK byte pairs decode to quote
  # characters, which silently changes how the block parses.
  $tar = Join-Path $askDir ("keel-{0}-{1}.tgz" -f $PID, [guid]::NewGuid().ToString('N').Substring(0, 8))
  New-Item -ItemType Directory -Force -Path (Split-Path $tar) | Out-Null
  Write-Host '==> packing workspace' -ForegroundColor Cyan
  Push-Location $root
  try {
    # Source and scripts only; no build products.
    & tar -czf $tar --exclude=build --exclude=.git --exclude=target --exclude=node_modules .
    if ($LASTEXITCODE -ne 0) { throw "tar failed ($LASTEXITCODE)" }
  }
  finally { Pop-Location }

  Write-Host "==> uploading to ${remote}:$remoteDir" -ForegroundColor Cyan
  # Order matters: clean first (-Fresh), then create, upload, extract.
  $prep = "mkdir -p $remoteDir"
  if ($Fresh) { $prep = "rm -rf $remoteDir; mkdir -p $remoteDir" }
  & ssh @opts $remote "$prep && echo prepared"
  if ($LASTEXITCODE -ne 0) { throw "remote prepare failed ($LASTEXITCODE)" }

  # Unique name remotely too, so concurrent pushes to one -Dir cannot overwrite
  # the archive while the other side is still extracting it.
  $remoteTar = "keel-$PID.tgz"
  & scp @opts $tar "${remote}:$remoteDir/$remoteTar"
  if ($LASTEXITCODE -ne 0) { Remove-Item -Force $tar -ErrorAction SilentlyContinue; throw "scp failed ($LASTEXITCODE)" }

  # The remote .bashrc replaces cd with a function that jumps elsewhere, so use
  # builtin cd. Non-interactive ssh usually does not source .bashrc, but this is
  # cheap and removes the dependency.
  & ssh @opts $remote "builtin cd $remoteDir && tar xzf $remoteTar && rm -f $remoteTar && echo pushed"
  $rc = $LASTEXITCODE
  Remove-Item -Force $tar -ErrorAction SilentlyContinue
  if ($rc -ne 0) { throw "remote extract failed ($rc)" }
}

if ($Command) {
  # See above: bypass the remote cd function.
  if ($InRepo) { $Command = "builtin cd $remoteDir && $Command" }
  Write-Host "==> ${Target}: $Command" -ForegroundColor Cyan
  # Do not wrap this in `bash -c "..."`: if quoting is eaten, the remote bash
  # reads stdin (the ssh channel) and never returns. Give the command to ssh
  # directly.
  & ssh @opts $remote $Command
  exit $LASTEXITCODE
}

if (-not $Push -and -not $Command) {
  Write-Host 'nothing to do: pass -Command and/or -Push' -ForegroundColor Yellow
}
