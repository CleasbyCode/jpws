function New-TerminationGuard {
	# PowerShell does not unwind finally on SIGTERM. The callbacks only set flags.
	# Keep this helper embedded: generated jpws images have no companion files.
	if ($PSVersionTable.PSEdition -eq 'Desktop' -or $IsWindows) { return }
	if ($PSVersionTable.PSVersion -lt [version]'7.2') { throw 'Linux/macOS requires PowerShell 7.2 or newer.' }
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

# matrix_rain.ps1 - Matrix Rain
#
# Half-width Katakana, alphanumeric, and special characters.
# Colour gradient trail on a black background: bright white head, green body,
# dark green tail that smears into shade blocks before it is erased.
#   - Per-stream variable speed and random gaps between streams
#   - Buffered frame output (one write per frame)
#   - Follows terminal resizes
#   - Shimmer effect: trail characters change at random as the colour stages pass them
#   - Blur effect: mid-trail characters occasionally smear into a shade block for a frame
#   - Bleed effect: a faint copy of the head character flashes in a neighbouring column
# Press any key to exit.
# Run with -Music to stream background audio (Linux/macOS only, needs mpv or cvlc).

# NOTE: no param() block. In the jpws JPG-PowerShell polyglot the embedded script
# runs after a leading "cls;", so a param() block would not be the first statement.
# Read $args directly instead; this works both standalone (pwsh matrix_rain.ps1 -Music)
# and embedded (pwsh image.jpg -Music).
# PowerShell passes -Music:$false as '-Music' (or '-Music:') and then a boolean.
$Music = $false
$previous = $null
foreach ($arg in $args) {
	if ($arg -is [bool] -and $previous -match '^-Music:?$') { $Music = $arg }
	elseif ($arg -match '^-Music:?$') { $Music = $true }
	else { throw 'Usage: matrix_rain.ps1 [-Music]' }
	$previous = $arg
}

# KeyAvailable throws when console input is redirected, so a real terminal is required
if ([Console]::IsInputRedirected -or [Console]::IsOutputRedirected -or -not $Host.UI.SupportsVirtualTerminal) {
	Write-Error "matrix_rain.ps1 must be run from an interactive terminal."
	exit 1
}

# Matrix character set. The Katakana are built from code points (U+FF66..U+FF9D)
# so this file stays plain ASCII whatever encoding it is read with.
$chars = @(0xFF66..0xFF9D | ForEach-Object { [char]$_ })
$chars += '0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz'.ToCharArray()
$chars += '!@#$%^&*()+=<>?/{}[]|:;~'.ToCharArray()
$nchars = $chars.Count

# Trail colour gradient (head to tail) and the chance (1 in N) that each one
# is painted as it passes a cell. The 1-in-2 and 1-in-3 entries give the shimmer:
# a cell that misses a stage keeps its earlier character and colour.
$esc = [char]27
$colours = @(
	"$esc[1;97m"       # bold bright white  (leading character)
	"$esc[1;92m"       # bold bright green  (just behind head)
	"$esc[22;38;5;46m"    # bright green       (upper trail)
	"$esc[22;38;5;34m"    # medium green       (mid trail)
	"$esc[22;38;5;22m"    # dark green         (lower trail)
	"$esc[22;38;5;22m"    # dark green         (tail smear, three stages)
	"$esc[22;38;5;22m"
	"$esc[22;38;5;22m"
)
$odds = 1, 1, 2, 3, 3, 1, 1, 1
$stages = $colours.Count

# Shade blocks: light, medium, dark.
$shades = [char]0x2591, [char]0x2592, [char]0x2593

# Tail smear: the trail ends in six cells of shade blocks (two dark, two medium,
# two light). $null means a random character is drawn for that stage.
$glyphs = $null, $null, $null, $null, $null, $shades[2], $shades[1], $shades[0]
$smear = 5   # rows the smear runs past the trail length before the erase

# Blur: each frame a stream has a 1 in $blurOdds chance of smearing one random
# mid-trail character into a shade block for one frame.
$blurOdds = 6

# Bleed: each frame a stream has a 1 in $bleedOdds chance of flashing a faint
# copy of its head character in the column to its left or right for one frame.
# It only happens where that neighbouring cell is known to be empty, and only
# on even rows so that it never wipes out a ghost (see below).
$bleedOdds = 4

# Ghosts: a fast stream leaves a near-black character behind on half the odd rows
# instead of erasing it. They stay in the background until the next stream
# comes down that column, which gives the rain some depth.
$ghost = "$esc[22;38;5;234m"
$black = "$esc[40m"

# Rows behind the head at which each colour is drawn, for every trail length.
$minLen = 6
$maxLen = 19
$offsets = @{}
for ($l = $minLen; $l -le $maxLen; $l++) {
	$offsets[$l] = [int[]]@(0, 1, [Math]::Floor($l / 4), [Math]::Floor($l / 2), [Math]::Floor(3 * $l / 4), ($l - 1), ($l + 1), ($l + 3))
}

$rng = [System.Random]::new()
$frameMs = 50

# Windows PowerShell 5.1 ('Desktop' edition) only runs on Windows and has no $IsWindows
$isWindowsOS = $PSVersionTable.PSEdition -eq 'Desktop' -or $IsWindows

# Background audio is not implemented on Windows
$url = "https://cleasbycode.co.uk/media/matrix2.webm"
$player = $null

$guard = $null
$notice = $null
$entered = $false
$encoding = [Console]::OutputEncoding
try {
	$guard = New-TerminationGuard
	# The Katakana need UTF-8 output (already the default outside Windows)
	try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch { }

	# Notices wait until the end, because the rain would paint over them.
	if ($Music -and $isWindowsOS) { $notice = 'Music is not supported on Windows.' }
	elseif ($Music) {
		$player = Start-Music $url
		if ($null -eq $player) { $notice = 'Music needs a working mpv or cvlc on PATH.' }
	}
	# The alternate screen keeps the user's screen and scrollback intact.
	$entered = $true
	[Console]::Out.Write("$esc[?1049h")

	$cols = 0
	$rows = 0
	$frame = [System.Text.StringBuilder]::new()
	$undo = [System.Text.StringBuilder]::new()   # puts back last frame's blur and bleed cells
	$clock = [System.Diagnostics.Stopwatch]::StartNew()

	while ($null -eq $guard -or -not $guard.Requested) {
		# After Ctrl+Z and fg the screen holds the shell's text, so repaint it all.
		if ($null -ne $guard -and $guard.Resumed) { $guard.Resumed = $false; $cols = 0 }

		# One stream per column. Start over whenever the window size changes.
		$windowWidth = [Math]::Max(1, [Console]::WindowWidth)
		$windowHeight = [Math]::Max(1, [Console]::WindowHeight)
		if ($windowWidth -ne $cols -or $windowHeight -ne $rows) {
			$cols = $windowWidth
			$rows = $windowHeight
			$head = [int[]]::new($cols)   # row of the leading character
			$len = [int[]]::new($cols)    # trail length
			$spd = [int[]]::new($cols)    # rows moved per frame
			$gap = [int[]]::new($cols)    # frames left before restarting
			for ($i = 0; $i -lt $cols; $i++) {
				$gap[$i] = 1
			}
			# Paint the whole window black. Spaces are written explicitly
			# because not every terminal clears to the background colour.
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
			# Handle inactive streams (gap countdown)
			if ($gap[$i] -gt 0) {
				if (--$gap[$i] -eq 0) {
					$head[$i] = -$rng.Next([int]($rows / 2) + 1)   # start above screen
					$len[$i] = $rng.Next($minLen, $maxLen + 1)
					$spd[$i] = $rng.Next(1, 3)                     # 1-2 rows/frame
				}
				continue
			}

			$c = $i + 1   # 1-based terminal column
			$l = $len[$i]
			$offset = $offsets[$l]

			# Move one row at a time, even for fast streams, so every stage gets
			# its chance at every cell and each cell is erased at the end.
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

				# Erase: clear the end of the smear, or leave a ghost behind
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

			# Blur: smear one character between the head and the fading tail,
			# in the colour that part of the trail normally has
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

			# Bleed: the neighbouring cell is empty if that stream is resting,
			# has not reached this row yet, or has already erased it
			$j = $i + 2 * $rng.Next(2) - 1
			$p = $head[$i] - 1
			if ($rng.Next($bleedOdds) -eq 0 -and $p % 2 -eq 0 -and $j -ge 0 -and $j -lt $cols -and $p -ge 1 -and $p -le $rows -and
				($gap[$j] -gt 0 -or $p -gt $head[$j] + 2 -or $p -lt $head[$j] - $len[$j] - $smear - 1)) {
				$glyph = $chars[$rng.Next($nchars)]
				$at = "$esc[$p;$($j + 1)H"
				[void]$frame.Append("$esc[$p;${c}H").Append($colours[0]).Append($glyph).Append($at).Append($colours[4]).Append($glyph)
				[void]$undo.Append($at).Append(' ')
			}

			# Deactivate when fully off-screen
			if ($head[$i] - $l - $smear -gt $rows) {
				$gap[$i] = $rng.Next(5, 45)   # pause 5-44 frames before restart
			}
		}

		[Console]::Out.Write($frame.ToString())
		[void]$frame.Clear()

		# Exit on any key press
		if ([Console]::KeyAvailable) {
			# Clear the whole key sequence from the buffer (arrow keys send several bytes)
			while ([Console]::KeyAvailable) {
				$null = [Console]::ReadKey($true)
			}
			break
		}

		# Pace against a clock so the frame rate does not depend on window size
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
