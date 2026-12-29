# Run with -Music to stream background audio (Linux/macOS only, needs mpv or cvlc).
function Fail { foreach ($m in $args) { [Console]::Error.WriteLine($m) }; exit 1 }
function New-TerminationGuard {
	if ($PSVersionTable.PSEdition -eq 'Desktop' -or $IsWindows) { return }
	if ($PSVersionTable.PSVersion -lt [version]'7.2') { Fail 'Linux/macOS requires PowerShell 7.2 or newer.' }
	if (-not ('Jpws.RainGuard' -as [type])) {
		Add-Type -ErrorAction Stop -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
namespace Jpws {
	public sealed class RainGuard : IDisposable {
		public volatile bool Requested, Resumed;
		private readonly PosixSignalRegistration term, cont;
		public RainGuard() {
			term = PosixSignalRegistration.Create(PosixSignal.SIGTERM,
				context => { context.Cancel = true; Requested = true; });
			cont = PosixSignalRegistration.Create(PosixSignal.SIGCONT, context => { Resumed = true; });
		}
		public void Dispose() { term.Dispose(); cont.Dispose(); }
	}
}
'@
	}
	return [Jpws.RainGuard]::new()
}
function Start-AudioProcess {
	param([string]$Path, [string]$Options)
	$info = [Diagnostics.ProcessStartInfo]::new($Path, $Options)
	$info.UseShellExecute = $false
	$info.RedirectStandardInput = $info.RedirectStandardOutput = $info.RedirectStandardError = $true
	$process = [Diagnostics.Process]::Start($info)
	try {
		# Drain bytes rather than lines: even newline-free output uses bounded memory.
		$null = $process.StandardOutput.BaseStream.CopyToAsync([IO.Stream]::Null)
		$null = $process.StandardError.BaseStream.CopyToAsync([IO.Stream]::Null)
		return $process
	} catch {
		try { if (-not $process.HasExited) { $process.Kill() } } finally { $process.Dispose() }
		throw
	}
}
function Stop-AudioProcess {
	param($Process)
	if ($null -eq $Process) { return }
	try {
		if (-not $Process.HasExited) { $Process.Kill(); $null = $Process.WaitForExit(1000) }
	} finally { $Process.Dispose() }
}
function Start-Music {
	param([string]$Url)
	$options = [ordered]@{
		mpv = '--no-terminal --no-config --load-scripts=no --ytdl=no --no-video'
		cvlc = '--ignore-config --no-lua --intf=dummy --extraintf= --no-one-instance --quiet --no-video --play-and-exit'
	}
	foreach ($name in $options.Keys) {
		$command = Get-Command $name -CommandType Application -ErrorAction Ignore | Select-Object -First 1
		if (-not $command) { continue }
		$process = $null
		try {
			$process = Start-AudioProcess $command.Source "$($options[$name]) $Url"
			$process.StandardInput.Close()
			# A player that cannot start properly exits at once; try the next.
			if (-not $process.WaitForExit(300)) { return $process }
		} catch { }
		Stop-AudioProcess $process
	}
}
$scriptName = if ($PSCommandPath) { Split-Path -Leaf $PSCommandPath } else { 'matrix_rain.ps1' }
$Music = $false
$previous = $null
$bad = @()
foreach ($arg in $args) {
	if ($arg -is [bool] -and $previous -match '^-Music:?$') { $Music = $arg }
	elseif ($arg -match '^-Music:?$') { $Music = $true }
	else { $bad += $arg }
	$previous = $arg
}
if ($bad) {
	$usage = "Usage: $scriptName [-Music]"
	if ($bad.Count -eq 1 -and $bad[0] -match '^(-h|--help|-\?)$') { Write-Host $usage; exit 0 }
	Fail "Unknown argument: $($bad -join ', ')" $usage
}
if ([Console]::IsInputRedirected -or [Console]::IsOutputRedirected -or -not $Host.UI.SupportsVirtualTerminal) {
	Fail "$scriptName must be run from an interactive terminal."
}
$chars = @(0xFF66..0xFF9D | ForEach-Object { [char]$_ })
$chars += '0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz'.ToCharArray()
$chars += '!@#$%^&*()+=<>?/{}[]|:;~'.ToCharArray()
$nchars = $chars.Count
$esc = [char]27
$colours = @(
	"$esc[1;97m"
	"$esc[1;92m"
	"$esc[22;38;5;46m"
	"$esc[22;38;5;34m"
	"$esc[22;38;5;22m"
	"$esc[22;38;5;22m"
	"$esc[22;38;5;22m"
	"$esc[22;38;5;22m"
)
$odds = 1, 1, 2, 3, 3, 1, 1, 1
$stages = $colours.Count
$shades = [char]0x2591, [char]0x2592, [char]0x2593
$glyphs = $null, $null, $null, $null, $null, $shades[2], $shades[1], $shades[0]
$smear = 5
$blurOdds = 6
$bleedOdds = 4
$ghost = "$esc[22;38;5;234m"
$black = "$esc[40m"
$minLen = 6
$maxLen = 19
$offsets = @{}
for ($l = $minLen; $l -le $maxLen; $l++) {
	$offsets[$l] = [int[]]@(0, 1, [Math]::Floor($l / 4), [Math]::Floor($l / 2), [Math]::Floor(3 * $l / 4), ($l - 1), ($l + 1), ($l + 3))
}
$rng = [System.Random]::new()
$frameMs = 50
$isWindowsOS = $PSVersionTable.PSEdition -eq 'Desktop' -or $IsWindows
$url = "https://cleasbycode.co.uk/media/matrix2.webm"
$player = $null
$guard = $null
$notice = $null
$entered = $false
$encoding = [Console]::OutputEncoding
try {
	$guard = New-TerminationGuard
	try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch { }
	if ($Music -and $isWindowsOS) { $notice = 'Music is not supported on Windows.' }
	elseif ($Music) {
		$player = Start-Music $url
		if ($null -eq $player) { $notice = 'Music needs a working mpv or cvlc on PATH.' }
	}
	$entered = $true
	[Console]::Out.Write("$esc[?1049h")
	$cols = 0
	$rows = 0
	$frame = [System.Text.StringBuilder]::new()
	$undo = [System.Text.StringBuilder]::new()
	$clock = [System.Diagnostics.Stopwatch]::StartNew()
	while ($null -eq $guard -or -not $guard.Requested) {
		if ($null -ne $guard -and $guard.Resumed) { $guard.Resumed = $false; $cols = 0 }
		$windowWidth = [Math]::Max(1, [Console]::WindowWidth)
		$windowHeight = [Math]::Max(1, [Console]::WindowHeight)
		if ($windowWidth -ne $cols -or $windowHeight -ne $rows) {
			$cols = $windowWidth
			$rows = $windowHeight
			$head = [int[]]::new($cols)
			$len = [int[]]::new($cols)
			$spd = [int[]]::new($cols)
			$gap = [int[]]::new($cols)
			for ($i = 0; $i -lt $cols; $i++) {
				$gap[$i] = 1
			}
			[void]$frame.Append("$esc[?25l$esc[0m$black$esc[2J")
			$blank = ' ' * $cols
			for ($r = 1; $r -le $rows; $r++) {
				[void]$frame.Append("$esc[$r;1H").Append($blank)
			}
			[void]$undo.Clear()
		}
		[void]$frame.Append($undo.ToString())
		[void]$undo.Clear()
		for ($i = 0; $i -lt $cols; $i++) {
			if ($gap[$i] -gt 0) {
				if (--$gap[$i] -eq 0) {
					$head[$i] = -$rng.Next([int]($rows / 2) + 1)
					$len[$i] = $rng.Next($minLen, $maxLen + 1)
					$spd[$i] = $rng.Next(1, 3)
				}
				continue
			}
			$c = $i + 1
			$l = $len[$i]
			$offset = $offsets[$l]
			for ($step = 0; $step -lt $spd[$i]; $step++) {
				$h = $head[$i]
				for ($k = 0; $k -lt $stages; $k++) {
					$p = $h - $offset[$k]
					if ($p -ge 1 -and $p -le $rows -and ($odds[$k] -eq 1 -or $rng.Next($odds[$k]) -eq 0)) {
						$glyph = $glyphs[$k]
						if ($null -eq $glyph) {
							$glyph = $chars[$rng.Next($nchars)]
						}
						[void]$frame.Append("$esc[$p;${c}H").Append($colours[$k]).Append($glyph)
					}
				}
				$p = $h - $l - $smear
				if ($p -ge 1 -and $p -le $rows) {
					if ($spd[$i] -eq 2 -and $p % 2 -eq 1 -and $rng.Next(2) -eq 0) {
						[void]$frame.Append("$esc[$p;${c}H$ghost").Append($chars[$rng.Next($nchars)])
					}
					else {
						[void]$frame.Append("$esc[$p;${c}H ")
					}
				}
				$head[$i]++
			}
			if ($rng.Next($blurOdds) -eq 0) {
				$d = $rng.Next(2, $l - 2)
				$p = $head[$i] - 1 - $d
				if ($p -ge 1 -and $p -le $rows) {
					$k = 4
					if ($d -lt $offset[2]) { $k = 1 } elseif ($d -lt $offset[3]) { $k = 2 } elseif ($d -lt $offset[4]) { $k = 3 }
					[void]$frame.Append("$esc[$p;${c}H").Append($colours[$k]).Append($shades[$rng.Next(3)])
					[void]$undo.Append("$esc[$p;${c}H").Append($colours[$k]).Append($chars[$rng.Next($nchars)])
				}
			}
			$j = $i + 2 * $rng.Next(2) - 1
			$p = $head[$i] - 1
			if ($rng.Next($bleedOdds) -eq 0 -and $p % 2 -eq 0 -and $j -ge 0 -and $j -lt $cols -and $p -ge 1 -and $p -le $rows -and
				($gap[$j] -gt 0 -or $p -gt $head[$j] + 2 -or $p -lt $head[$j] - $len[$j] - $smear - 1)) {
				$glyph = $chars[$rng.Next($nchars)]
				$at = "$esc[$p;$($j + 1)H"
				[void]$frame.Append("$esc[$p;${c}H").Append($colours[0]).Append($glyph).Append($at).Append($colours[4]).Append($glyph)
				[void]$undo.Append($at).Append(' ')
			}
			if ($head[$i] - $l - $smear -gt $rows) {
				$gap[$i] = $rng.Next(5, 45)
			}
		}
		[Console]::Out.Write($frame.ToString())
		[void]$frame.Clear()
		if ([Console]::KeyAvailable) {
			while ([Console]::KeyAvailable) {
				$null = [Console]::ReadKey($true)
			}
			break
		}
		$wait = $frameMs - $clock.ElapsedMilliseconds
		if ($wait -gt 0) {
			Start-Sleep -Milliseconds $wait
		}
		$clock.Restart()
	}
	if ($null -ne $player -and $player.HasExited -and $player.ExitCode -ne 0) {
		$notice = 'The music player stopped with an error.'
	}
}
finally {
	try { Stop-AudioProcess $player } finally {
		try {
			if ($entered) { [Console]::Out.Write("$esc[0m$esc[?25h$esc[?1049l") }
		} finally {
			try { [Console]::OutputEncoding = $encoding } finally {
				if ($null -ne $guard) { $guard.Dispose() }
			}
		}
	}
}
if ($null -ne $guard -and $guard.Requested) { exit 143 }
if ($notice) { Write-Warning $notice }
