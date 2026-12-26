# Conway's Game of Life: [width] [height] [steps] [-Sound]
function Fail { $args | % { [Console]::Error.WriteLine($_) }; exit 1 }
function Stop-Audio($p, $drain) {
	if (!$p) { return }
	try {
		if ($drain -and !$p.HasExited) { try { $p.StandardInput.Close(); $null = $p.WaitForExit(1500) } catch [IO.IOException] {} }
	} finally {
		try { if (!$p.HasExited) { $p.Kill(); $null = $p.WaitForExit(1000) } } finally { $p.Dispose() }
	}
}
function Read-Val($prompt, $def, $max, $given) {
	$v = 0
	for ($first = $null -ne $given; ; $first = $false) {
		if ($first) { $t = [string]$given } else {
			if ([Console]::IsInputRedirected) { Fail "Supply a valid $prompt when input is redirected." }
			$t = Read-Host "Enter the $prompt (1-$max, default $def)"
			if ("$t" -notmatch '\S') { return $def }
		}
		if ([int]::TryParse($t, [ref]$v) -and $v -ge 1 -and $v -le $max) { return $v }
		Write-Host "$(if ($first) { "Ignoring '$given': $prompt must be" } else { 'Please enter' }) a whole number from 1 to $max."
	}
}
function Get-Key {
	[Buffer]::BlockCopy($board, 0, $hbuf, 0, $hbuf.Length)
	[Convert]::ToBase64String($sha.ComputeHash($hbuf))
}
function Show-Board($gen) {
	$a = $age; $f = $frame.Clear(); $p = $pal; $an = $animate; $w = $Width; $h = $Height; $s = $stride
	$alive = 0; $cur = ''
	$vw, $vh, $sw = $w, $h, [Math]::Max($w, 40)
	if ($an) {
		$sw = [Math]::Max(0, [Console]::WindowWidth - 1); $wh = [Console]::WindowHeight - 2
		if ($sw -eq 0 -or $wh -lt 0) { return }
		$vw = [Math]::Min($w, $sw); $vh = [Math]::Min($h, $wh)
		[void]$f.Append("$esc[H")
	}
	for ($r = 1; $r -le $h; $r++) {
		$i = $r * $s + 1
		for ($c = 0; $c -lt $w; $c++) {
			$ag = $a[$i++]
			if ($ag) { $alive++ }
			if ($r -gt $vh -or $c -ge $vw) { continue }
			if ($an) {
				$k = $ag; if ($k -gt 10) { $k = 10 }
				$col = $p[$k]
				if ($col -ne $cur) { [void]$f.Append($col); $cur = $col }
			}
			if ($ag) { [void]$f.Append('#') } else { [void]$f.Append('.') }
		}
		if ($r -le $vh) { if ($an) { [void]$f.Append("$esc[K") }; [void]$f.AppendLine() }
	}
	if ($an) { [void]$f.Append("$esc[0m") }
	$st = "Generation $gen/$Steps  Alive: $alive"
	if ($vw -lt $w -or $vh -lt $h) { $st += ' (clipped)' }
	[void]$f.Append($st.Substring(0, [Math]::Min($st.Length, $sw)).PadRight($sw))
	if ($an) { [void]$f.Append("$esc[J") }
	[Console]::Out.Write($f.AppendLine().ToString())
}
$Sound = $prev = $null
$values = @()
foreach ($arg in $args) {
	if ($arg -is [bool] -and $prev -match '^-Sound:?$') { $Sound = $arg }
	elseif ($arg -match '^-Sound:?$') { $Sound = $true }
	else { $values += $arg }
	$prev = $arg
}
$bad = @($values -match '^-(?:\D|$)')
if ($bad -or $values.Count -gt 3) {
	$n = if ($PSCommandPath) { Split-Path -Leaf $PSCommandPath } else { 'game_of_life.ps1' }
	$u = "Usage: $n [width] [height] [steps] [-Sound]"
	if ($values.Count -eq 1 -and $bad -match '^(-h|--help|-\?)$') { Write-Host $u; exit 0 }
	Fail $(if ($bad) { "Unknown option: $($bad -join ', ')" } else { 'Too many arguments.' }) $u
}
$given = $values + @($null, $null, $null)
$animate = ![Console]::IsOutputRedirected -and $Host.UI.SupportsVirtualTerminal
$Width = Read-Val 'board width' 20 200 $given[0]
$Height = Read-Val 'board height' 10 60 $given[1]
$Steps = Read-Val 'number of steps' 50 100000 $given[2]
if ($null -eq $Sound -and $values.Count -lt 3 -and ![Console]::IsInputRedirected) { $Sound = (Read-Host 'Enable sound? (Y/N, default N)') -match '^\s*y' }
$stride = $Width + 2; $len = $stride * ($Height + 2)
$board = [int[]]::new($len); $scratch = [int[]]::new($len); $age = [int[]]::new($len)
$rng = [Random]::new()
for ($r = 1; $r -le $Height; $r++) {
	$i = $r * $stride + 1; $end = $i + $Width
	for (; $i -lt $end; $i++) { if ($rng.NextDouble() -lt 0.2) { $board[$i] = $age[$i] = 1 } }
}
$esc = [char]27
$pal = foreach ($c in 37, 92, 32, 32, 32, 36, 36, 36, 36, 36, 91) { "$esc[${c}m" }
$onWindows = $PSVersionTable.PSEdition -eq 'Desktop' -or $IsWindows
$frameMs = 200; $notice = @()
$player = $guard = $sha = $null
$hid = $closed = $false
$frame = [Text.StringBuilder]::new($stride * ($Height + 1) * 8 + 80)
$hbuf = [byte[]]::new($len * 4)
try {
	if (!$onWindows) {
		if ($PSVersionTable.PSVersion -lt [version]'7.2') { Fail 'Linux/macOS requires PowerShell 7.2 or newer.' }
		if (!('Jpws.LifeGuard' -as [type])) {
			Add-Type -EA Stop 'using System;using System.Runtime.InteropServices;namespace Jpws{public sealed class LifeGuard:IDisposable{public volatile bool Requested;readonly PosixSignalRegistration r;public LifeGuard(){r=PosixSignalRegistration.Create(PosixSignal.SIGTERM,c=>{c.Cancel=true;Requested=true;});}public void Dispose()=>r.Dispose();[StructLayout(LayoutKind.Sequential)]struct P{public int f;public short ev,rv;}[DllImport("libc")]static extern int poll(ref P p,UIntPtr n,int t);public bool OutputClosed(){var s=new P{f=1};return poll(ref s,(UIntPtr)1,0)>0&&(s.rv&24)!=0;}}}'
		}
		$guard = [Jpws.LifeGuard]::new()
	}
	if ($Sound) {
		$freqs = foreach ($s in 0, 3, 5, 7, 10, 12, 15, 17, 19, 22, 24) { 220 * [Math]::Pow(2, $s / 12) }
		$weights = [int[]]::new(11)
		$num, $den = 11, $Height
		if ($Height -lt 11) { $num, $den = 10, [Math]::Max(1, $Height - 1) }
		if (!$onWindows) {
			$rate = 11025; $samples = [int]($rate * $frameMs / 1000)
			$mix = [int16[]]::new($samples); $pcm = [byte[]]::new($samples * 2)
			$players = [ordered]@{
				aplay = "-q -t raw -f S16_LE -c 1 -r $rate -B 100000 -"
				paplay = "--raw --format=s16le --channels=1 --rate=$rate --latency-msec=100"
				play = "-q -t raw -e signed -L -b 16 -c 1 -r $rate -"
			}
			foreach ($k in $players.Keys) {
				$cmd = gcm $k -Type Application -TotalCount 1 -EA Ignore
				if (!$cmd) { continue }
				try {
					$si = [Diagnostics.ProcessStartInfo]::new($cmd.Source, $players[$k])
					$si.UseShellExecute = $false
					$si.RedirectStandardInput = $si.RedirectStandardOutput = $si.RedirectStandardError = $true
					$p = [Diagnostics.Process]::Start($si)
					try {
						foreach ($s in $p.StandardOutput, $p.StandardError) { $null = $s.BaseStream.CopyToAsync([IO.Stream]::Null) }
						if (!$p.WaitForExit(300)) { $player = $p; break }
					} finally {
						if (!$player) { try { if (!$p.HasExited) { $p.Kill() } } finally { $p.Dispose() } }
					}
				} catch {}
			}
			if (!$player) {
				$Sound = $false; $notice += 'No working audio player found (aplay, paplay or play), so there was no sound.'
			} else {
				$tables = foreach ($freq in $freqs) {
					$tbl = [int16[]]::new($samples)
					for ($j = 0; $j -lt $samples; $j++) {
						$t = $j / $rate
						$ev = [Math]::Min(1, $t / 0.01) * [Math]::Exp(-12 * $t) * [Math]::Min(1, ($samples - $j) / ($rate * 0.02))
						$ang = 2 * [Math]::PI * $freq * $t
						$tbl[$j] = 5000 * $ev * ([Math]::Sin($ang) + 0.3 * [Math]::Sin(2 * $ang))
					}
					, $tbl
				}
			}
		}
	}
	if ($animate) { $hid = $true; [Console]::Write("$esc[?25l$esc[H$esc[2J") }
	Show-Board 0
	$clock = [Diagnostics.Stopwatch]::StartNew(); $due = 0
	$sha = [Security.Cryptography.SHA256]::Create(); $seen = @{ (Get-Key) = 0 }
	for ($gen = 1; $gen -le $Steps; $gen++) {
		if ($animate -or $Sound) {
			$due += $frameMs; $wait = $due - $clock.ElapsedMilliseconds
			if ($wait -gt 0) { Start-Sleep -m $wait }
			elseif ($wait -lt -$frameMs) { $due -= $wait }
		}
		if ($guard) { if ($guard.Requested) { break }; $closed = $guard.OutputClosed(); if ($closed) { break } }
		for ($r = 1; $r -le $Height; $r++) {
			$i = $r * $stride + 1; $u = $i - $stride; $d = $i + $stride; $end = $i + $Width
			for (; $i -lt $end; $i++) {
				$n = $board[$u - 1] + $board[$u] + $board[$u + 1] + $board[$i - 1] + $board[$i + 1] + $board[$d - 1] + $board[$d] + $board[$d + 1]
				$v = [int](($n -bor $board[$i]) -eq 3)
				$scratch[$i] = $v
				$age[$i] = ($age[$i] + 1) * $v
				$u++; $d++
			}
		}
		$board, $scratch = $scratch, $board
		$key = Get-Key
		$period = if ($seen.ContainsKey($key)) { $gen - $seen[$key] } else { 0 }
		if ($period -eq 1) { $notice += "Board stopped changing after generation $($gen - 1)."; break }
		Show-Board $gen
		if ($Sound) {
			[Array]::Clear($weights, 0, 11)
			for ($r = 1; $r -le $Height; $r++) {
				$i = $r * $stride + 1; $end = $i + $Width
				$note = [int][Math]::Floor(($Height - $r) * $num / $den)
				for (; $i -lt $end; $i++) { if ($age[$i] -eq 1) { $weights[$note]++ } }
			}
			if (!$onWindows) { [Array]::Clear($mix, 0, $samples) }
			for ($v = 0; $v -lt 4; $v++) {
				$best = 0
				for ($n = 1; $n -lt 11; $n++) { if ($weights[$n] -gt $weights[$best]) { $best = $n } }
				if (!$weights[$best]) { break }
				$weights[$best] = 0
				if ($onWindows) { [Console]::Beep([int]$freqs[$best], 120); break }
				$tbl = $tables[$best]
				for ($j = 0; $j -lt $samples; $j++) { $mix[$j] += $tbl[$j] }
			}
			if (!$onWindows) {
				[Buffer]::BlockCopy($mix, 0, $pcm, 0, $pcm.Length)
				try {
					if (!$player.StandardInput.BaseStream.WriteAsync($pcm, 0, $pcm.Length).Wait(1000)) { throw }
				} catch {
					$Sound = $false; $notice += 'Audio stopped because the player failed or stalled.'
					try { Stop-Audio $player } finally { $player = $null }
				}
			}
		}
		if ($period -gt 1) { $notice += "Board is repeating every $period generations (since generation $($seen[$key])). Stopping."; break }
		$seen[$key] = $gen
	}
} finally {
	try { Stop-Audio $player 1 } finally {
		try { if ($hid) { [Console]::Write("$esc[?25h") } } finally {
			if ($sha) { $sha.Dispose() }; if ($guard) { $guard.Dispose() }
		}
	}
}
if ($guard -and $guard.Requested) { exit 143 }
if ($closed) { exit 141 }
foreach ($line in $notice) {
	if ($animate) { $l = [Math]::Max(0, [Console]::WindowWidth - 1); $line = $line.Substring(0, [Math]::Min($line.Length, $l)) }
	Write-Host $line
}
