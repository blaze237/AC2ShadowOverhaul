# Carries the settings of the previous release's AC2ShadowOverhaul.ini (commit a68bf15) over to this
# version's (run it with UpdateSettings.bat).
#
# The result is this version's ini, comments and all, with the settings you had changed put into it. A
# setting still at that release's default counts as never changed and gets the new default. Settings
# that release didn't have (all of the water's, for example) are not carried over. The result replaces
# the old ini, which is kept beside it as a backup.
param([string]$OldIni = '', [string]$NewIni = '')

$ErrorActionPreference = 'Stop'

# The previous release's ini: only these settings are carried over, where they differ from these values.
$PreviousRelease = @'
[Shadows]
ShadowDistanceScale=1.0
ShadowCascadeSplitScale=6.0
ShadowCasterDistanceScale=10.0
DetailDrawDistanceScale=20.0
[SoftShadows]
FilterWidth=4
ContactHardening=0
PenumbraScale=0.04
MinWidth=1.0
MaxWidth=4.0
[AmbientOcclusion]
Enabled=1
Radius=1.00
Strength=0.50
StartEnabled=1
DebugView=0
ShadingNormals=1
[ContactShadows]
Enabled=1
Length=0.5
StartEnabled=1
[SSGI]
Enabled=1
StartEnabled=1
Intensity=2.0
Radius=7.0
MaxScreenRadius=1.0
Thickness=0.5
Slices=1
Steps=8
QuarterResTrace=1
TemporalBlend=0.1
RadianceClamp=4.0
HistoryClamp=1.5
DebugView=0
[VolumetricFog]
Enabled=1
StartEnabled=1
Density=0.00120
HeightFalloff=0.02
BaseHeight=-5.0
SunIntensity=0.30
Anisotropy=0.60
AmbientIntensity=0.20
SkyOcclusion=0.8
SkyFog=0.50
NoiseAmount=1.00
NoiseSize=15
WindSpeed=1.5
WindDirection=30
MaxDistance=300
Steps=40
Resolution=2
Placement=0
DebugView=0
[SunShafts]
Enabled=1
StartEnabled=1
Intensity=0.35
Length=0.75
Threshold=0.5
SunFalloff=12
Decay=0.93
[TAA]
Enabled=1
StartEnabled=1
Feedback=0.95
MotionFeedback=0.8
Sharpness=0.25
MipBias=-0.5
AssistEffects=1
JitterScale=1
ClipBox=1.25
DepthTolerance=0.05
DebugView=0
[MotionBlur]
Enabled=1
StartEnabled=1
Strength=2.00
Shutter=0.50
MaxBlur=32
Samples=16
NearFadeStart=3.0
NearFadeEnd=7.0
DebugView=0
[Menu]
MenuKey=0x78
SSGIMenuKey=0x72
TAAMenuKey=0x70
VolumetricsMenuKey=0x7A
MotionBlurMenuKey=0x75
AllEffectsKey=0x74
FrameTimesKey=0xDE
StartVisible=0
[Debug]
EnableLogging=0
HookWarning=1
HookRepair=1
ShowFrameTimes=0
FrameDump=0
FrameDumpKey=0
FrameDumpFrames=1
FrameDumpDepth=1
'@

# The inis are plain ASCII; Latin-1 gives back whatever else someone typed into one unchanged.
$Encoding = [Text.Encoding]::GetEncoding(28591)

function ConvertTo-Number([string]$Text)
{
	$t = $Text.Trim().Replace(',', '.') # the mod takes a decimal comma too
	if ($t -match '^0[xX][0-9a-fA-F]{1,8}$') { return [double][Convert]::ToInt64($t.Substring(2), 16) }
	$v = 0.0
	if ([double]::TryParse($t, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$v)) { return $v }
	return $null
}

function Test-SameValue([string]$A, [string]$B)
{
	$x = ConvertTo-Number $A
	$y = ConvertTo-Number $B
	return $null -ne $x -and $null -ne $y -and [Math]::Abs($x - $y) -lt 1e-6
}

# 'Section|Key' -> value, in the file's order. As Windows reads it: case ignored, the first of two counts.
function Read-Ini([string[]]$Lines)
{
	$ini = New-Object Collections.Specialized.OrderedDictionary ([StringComparer]::OrdinalIgnoreCase)
	$section = ''
	foreach ($line in $Lines)
	{
		$l = $line.Trim()
		if ($l -match '^\[([^\]]*)\]') { $section = $Matches[1].Trim() }
		elseif ($l -match '^([^;=]+)=(.*)$')
		{
			$key = $section + '|' + $Matches[1].Trim()
			if (-not $ini.Contains($key)) { $ini[$key] = $Matches[2].Trim() }
		}
	}
	return $ini
}

function Get-Label([string]$Id) { $s, $k = $Id.Split('|'); return "[$s] $k" }

function Update-Settings
{
	if (-not $NewIni)
	{
		$NewIni = @("$PSScriptRoot\scripts\AC2ShadowOverhaul.ini", "$PSScriptRoot\AC2ShadowOverhaul.ini", "$PSScriptRoot\..\AC2ShadowOverhaul.ini") |
			Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
	}
	if (-not $NewIni -or -not (Test-Path -LiteralPath $NewIni))
	{
		throw "This version's AC2ShadowOverhaul.ini wasn't found. Unpack the whole download first and run this from there."
	}
	if (-not $OldIni)
	{
		Write-Host "Choose your old AC2ShadowOverhaul.ini (in the game's scripts folder)..."
		Add-Type -AssemblyName System.Windows.Forms
		$dialog = New-Object Windows.Forms.OpenFileDialog
		$dialog.Title = "Your old AC2ShadowOverhaul.ini (in the game's scripts folder)"
		$dialog.Filter = 'Settings (*.ini)|*.ini|All files|*.*'
		if ($dialog.ShowDialog() -ne 'OK') { Write-Host 'Nothing chosen, nothing changed.'; return }
		$OldIni = $dialog.FileName
	}
	if (-not (Test-Path -LiteralPath $OldIni -PathType Leaf)) { throw "There is no file $OldIni." }
	$OldIni = (Resolve-Path -LiteralPath $OldIni).ProviderPath
	$NewIni = (Resolve-Path -LiteralPath $NewIni).ProviderPath
	if ($OldIni -eq $NewIni) { throw "That is this version's own ini. Choose your old one, in the game's scripts folder." }

	$newLines = [IO.File]::ReadAllLines($NewIni, $Encoding)
	$old = Read-Ini ([IO.File]::ReadAllLines($OldIni, $Encoding))
	$previous = Read-Ini ($PreviousRelease -split '\r?\n')
	$new = Read-Ini $newLines
	if (-not (@($old.Keys) | Where-Object { $previous.Contains($_) })) { throw "$OldIni doesn't look like an AC2 Shadow Overhaul ini." }

	$kept = @(); $moved = @(); $dropped = @(); $notes = @()
	$values = New-Object Collections.Hashtable ([StringComparer]::OrdinalIgnoreCase) # what goes into the new ini
	foreach ($id in @($old.Keys))
	{
		$value = $old[$id]
		$untouched = $previous.Contains($id) -and (Test-SameValue $value $previous[$id])
		if (-not $previous.Contains($id) -or -not $new.Contains($id) -or $null -eq (ConvertTo-Number $value))
		{
			if (-not $untouched) { $dropped += "$(Get-Label $id) = $value" }
		}
		elseif (Test-SameValue $value $new[$id]) { continue }
		elseif ($untouched) { $moved += "$(Get-Label $id): $value -> $($new[$id])" }
		else
		{
			$values[$id] = $value.Replace(',', '.')
			$kept += "$(Get-Label $id) = $value (default $($new[$id]))"
		}
	}

	# This version's ini line by line, with the values put in.
	$section = ''
	$out = foreach ($line in $newLines)
	{
		$l = $line.Trim()
		if ($l -match '^\[([^\]]*)\]') { $section = $Matches[1].Trim() }
		elseif ($l -match '^([^;=]+)=')
		{
			$key = $Matches[1].Trim()
			if ($values.ContainsKey("$section|$key")) { $line = "$key=$($values["$section|$key"])" }
		}
		$line
	}

	foreach ($k in 'AllEffectsKey', 'FrameTimesKey')
	{
		if ($values.ContainsKey("Menu|$k") -and (Test-SameValue $values["Menu|$k"] $new['Menu|MainMenuKey']))
		{
			$notes += "[Menu] $k is the same key as the main menu's (MainMenuKey): change one of them."
		}
	}

	$lists = @(
		@('Your settings, kept:', $kept),
		@('Were at the old default, now at the new one (change them back if you had chosen that value):', $moved),
		@('Not carried over (new since the previous release, gone from this one, or not a number):', $dropped),
		@('Please note:', $notes))
	foreach ($list in $lists)
	{
		if ($list[1].Count)
		{
			Write-Host ''
			Write-Host $list[0] -ForegroundColor Cyan
			$list[1] | ForEach-Object { Write-Host "  $_" }
		}
	}
	Write-Host ''

	$backup = "$OldIni.old"
	for ($n = 2; Test-Path -LiteralPath $backup; $n++) { $backup = "$OldIni.old$n" }
	try
	{
		[IO.File]::Copy($OldIni, $backup)
		[IO.File]::WriteAllLines($OldIni, [string[]]$out, $Encoding)
		Write-Host "Done: $OldIni" -ForegroundColor Green
		Write-Host "Your old ini is kept as $backup"
	}
	catch [UnauthorizedAccessException]
	{
		$other = Join-Path $PSScriptRoot 'AC2ShadowOverhaul.updated.ini'
		[IO.File]::WriteAllLines($other, [string[]]$out, $Encoding)
		Write-Host "Windows doesn't let this script change $OldIni." -ForegroundColor Yellow
		Write-Host "The updated ini is $other instead: rename it to AC2ShadowOverhaul.ini and copy it over the old one."
	}
}

try { Update-Settings }
catch
{
	Write-Host $_.Exception.Message -ForegroundColor Red
	Write-Host 'Nothing was changed.'
	exit 1
}
