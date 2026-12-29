# This is an updated version of text-sine.ps1 by Darren Shaw | https://x.com/gierrofo | https://www.anexium.com/bits/bits.html
# Self-contained for jpws: $args works after its leading "cls;". -Music is opt-in.
# PowerShell passes -Music:$false as '-Music' (or '-Music:') and then a boolean.
# $ pwsh jpws_image.jpg -Music

function Fail { foreach ($m in $args) { [Console]::Error.WriteLine($m) }; exit 1 }

function New-TerminationGuard {
	# PowerShell does not unwind finally on SIGTERM. The callback only sets a flag.
	# Keep this helper embedded: generated jpws images have no companion files.
	if ($PSVersionTable.PSEdition -eq 'Desktop' -or $IsWindows) { return }
	if ($PSVersionTable.PSVersion -lt [version]'7.2') { Fail 'Linux/macOS requires PowerShell 7.2 or newer.' }
	if (-not ('Jpws.Termination' -as [type])) {
		Add-Type -ErrorAction Stop -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
namespace Jpws {
	public sealed class Termination : IDisposable {
		public volatile bool Requested;
		private readonly PosixSignalRegistration registration;
		public Termination() {
			registration = PosixSignalRegistration.Create(PosixSignal.SIGTERM,
				context => { context.Cancel = true; Requested = true; });
		}
		public void Dispose() { registration.Dispose(); }
	}
}
'@
	}
	return [Jpws.Termination]::new()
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
	# Returns nothing if no installed player keeps running.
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

$scriptName = if ($PSCommandPath) { Split-Path -Leaf $PSCommandPath } else { 'text-sine.ps1' }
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
	Fail "$scriptName requires an interactive terminal."
}
$isWindowsOS = $PSVersionTable.PSEdition -eq 'Desktop' -or $IsWindows
$motif = '.-=:' + [char]0xA7 + '[#]' + [char]0xA7 + ':=-.'
$colours = [ConsoleColor[]]@('DarkGreen', 'DarkCyan', 'DarkYellow', 'Gray', 'DarkGray', 'Green', 'Cyan', 'Red', 'Magenta', 'Yellow', 'White')
$rng = [Random]::new()
$speed = 2
$increment = 1
$player = $null
$guard = $null
$notice = $null
$entered = $false
$esc = [char]27
$originalColour = [Console]::ForegroundColor
try {
	$guard = New-TerminationGuard
	# Notices wait until the end, because the animation would hide them.
	if ($Music -and $isWindowsOS) { $notice = 'Music is not supported on Windows.' }
	elseif ($Music) {
		$player = Start-Music 'https://cleasbycode.co.uk/media/circles.mp3'
		if ($null -eq $player) { $notice = 'Music needs a working mpv or cvlc on PATH.' }
	}
	# The alternate screen keeps the user's screen and scrollback intact.
	$entered = $true
	[Console]::Write("$esc[?1049h$esc[?25l$esc[H$esc[2J")
	:animation while ($true) {
		for ($i = $colours.Length - 1; $i -gt 0; $i--) {
			$j = $rng.Next($i + 1)
			$swap = $colours[$i]; $colours[$i] = $colours[$j]; $colours[$j] = $swap
		}
		for ($deg = -90; $deg -lt 270; $deg += $speed) {
			if ($null -ne $guard -and $guard.Requested) { break animation }
			if ([Console]::KeyAvailable) { $null = [Console]::ReadKey($true); break animation }
			# Recheck each frame. Shorten the motif and leave one column for wrapping.
			$available = [Math]::Max(0, [Console]::WindowWidth - 1)
			if ($available -gt 0) {
				$text = $motif.Substring(0, [Math]::Min($motif.Length, $available))
				$centre = ($available - $text.Length) / 2
				$length = [int][Math]::Round($centre * (1 + [Math]::Sin($deg * [Math]::PI / 180)) + $text.Length)
				[Console]::ForegroundColor = $colours[[int][Math]::Floor(($deg + 90) * $colours.Length / 360)]
				[Console]::WriteLine($text.PadLeft($length))
			}
			Start-Sleep -Milliseconds 15
		}
		$speed += $increment
		if ($speed -eq 18 -or $speed -eq 2) { $increment = -$increment }
	}
	if ($null -ne $player -and $player.HasExited -and $player.ExitCode -ne 0) {
		$notice = 'The music player stopped with an error.'
	}
} finally {
	try { Stop-AudioProcess $player } finally {
		try {
			[Console]::ForegroundColor = $originalColour
			if ($entered) { [Console]::Write("$esc[?25h$esc[?1049l") }
		} finally { if ($null -ne $guard) { $guard.Dispose() } }
	}
}
if ($null -ne $guard -and $guard.Requested) { exit 143 }
if ($notice) { Write-Warning $notice }
