# Tap, drag and type on MOS on the Sony Xperia TX over its USB cable, as `adb shell input` would
# on Android. No login is needed: the script sends escape sequences on the phone's USB serial
# port and MOS's kernel takes them as touches and key presses (the commands are described in
# kernel/arch/armv7/lt29i_usb.cpp). Close any terminal program that has the port open first.
# Coordinates are screen pixels: 720 x 1280 upright, 1280 x 720 for point and click when the
# phone is held sideways (tap X Y stays in the upright panel's pixels). The touch screen works as a touchpad,
# so a tap clicks where the pointer is; a touch that starts on the on-screen keyboard presses
# the key under it.
#
#   powershell -ExecutionPolicy Bypass -File tools\mos-input.ps1 <action> [arguments] [-Port COM5]
#
#   click X Y             puts the pointer at X, Y and clicks there
#   point X Y             puts the pointer at X, Y
#   tap X Y               a short touch (clicks where the pointer is, or presses a keyboard key)
#   move DX DY            slide the pointer by DX, DY pixels
#   drag DX DY            tap, then touch again and slide by DX, DY: holds the button meanwhile
#   text "some text"      types it (ASCII; "\n" is Enter)
#   key NAME              enter, esc, tab, backspace, up, down, left, right, home, end,
#                         pgup, pgdn, delete, f1..f12, or one character
#   combo ctrl|alt|shift NAME   NAME with a modifier held, e.g. combo ctrl c
#
# Several actions can follow one another, separated by ";" in one argument, e.g.
#   tools\mos-input.ps1 "tap 360 600; text root"
#
# Without -Port it uses the COM port of the MOS USB gadget (USB VID 1209, PID 0001).
param(
    [Parameter(Position = 0, Mandatory = $true)][string]$Action,
    [Parameter(Position = 1, ValueFromRemainingArguments = $true)][string[]]$Rest,
    [string]$Port
)
$ErrorActionPreference = 'Stop'

if (-not $Port) {
    $dev = Get-PnpDevice -PresentOnly -Class Ports -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match 'VID_1209&PID_0001' } | Select-Object -First 1
    if (-not $dev -or $dev.FriendlyName -notmatch '\((COM\d+)\)') { throw 'no MOS USB serial port found; give -Port' }
    $Port = $Matches[1]
}

$sp = New-Object System.IO.Ports.SerialPort $Port, 115200
$sp.DtrEnable = $true
$sp.Open()

# One command per USB write; the touch thread samples every 20 ms, so each step waits longer.
function Send-Mos([string]$cmd, [int]$waitMs = 40) {
    $b = [System.Text.Encoding]::ASCII.GetBytes([char]27 + "[mos:$cmd]")
    $sp.Write($b, 0, $b.Length)
    $sp.BaseStream.Flush()
    Start-Sleep -Milliseconds $waitMs
}
function Send-Touch([int]$down, [int]$x, [int]$y, [int]$waitMs = 40) { Send-Mos "t $down $x $y" $waitMs }

$keys = @{ enter = 10; esc = 27; tab = 9; backspace = 8; up = 0x100; down = 0x101; left = 0x102; right = 0x103
           home = 0x104; end = 0x105; pgup = 0x106; pgdn = 0x107; insert = 0x108; delete = 0x109
           shift = 0x120; ctrl = 0x121; alt = 0x122 }
for ($i = 1; $i -le 12; $i++) { $keys["f$i"] = 0x10F + $i }

function Send-Char([char]$c) {
    $ch = [int]$c
    if ($c -eq "`n") { $code = 10; $ch = 10 }
    elseif ($c -cmatch '[A-Z]') { $code = $ch + 32 }
    else { $code = $ch }
    $shift = $c -cmatch '[A-Z~!@#$%^&*()_+{}|:"<>?]'
    if ($shift) { Send-Mos "k $($keys.shift) 0 1" 20 }
    Send-Mos "k $code $ch 1" 20
    Send-Mos "k $code $ch 0" 20
    if ($shift) { Send-Mos "k $($keys.shift) 0 0" 20 }
}

function Send-Key([string]$name, [int]$mod = 0) {
    $ch = 0
    if ($keys.ContainsKey($name.ToLower())) {
        $code = $keys[$name.ToLower()]
        if ($code -lt 0x100) { $ch = $code }
    } elseif ($name.Length -eq 1) {
        $code = [int][char]$name.ToLower(); $ch = [int][char]$name
    } else { throw "unknown key '$name'" }
    if ($mod -eq $keys.ctrl -and $code -ge 97 -and $code -le 122) { $ch = $code - 96 }   # ^A..^Z
    if ($mod) { Send-Mos "k $mod 0 1" 20 }
    Send-Mos "k $code $ch 1" 20
    Send-Mos "k $code $ch 0" 20
    if ($mod) { Send-Mos "k $mod 0 0" 20 }
}

# Slides from the middle of the screen's upper half, in steps of at most 20 pixels a sample.
function Send-Slide([int]$dx, [int]$dy, [bool]$hold) {
    $x = 360; $y = 300
    if ($hold) { Send-Touch 1 $x $y 60; Send-Touch 0 $x $y 80 }   # the tap before a drag
    $steps = [Math]::Max(1, [Math]::Ceiling([Math]::Max([Math]::Abs($dx), [Math]::Abs($dy)) / 20.0))
    # The phone multiplies a slide by 1.5, so the finger moves 2/3 of the wanted distance.
    Send-Touch 1 $x $y 60
    for ($i = 1; $i -le $steps; $i++) {
        Send-Touch 1 ([int]($x + $dx * 2 / 3 * $i / $steps)) ([int]($y + $dy * 2 / 3 * $i / $steps)) 40
    }
    Send-Touch 0 ([int]($x + $dx * 2 / 3)) ([int]($y + $dy * 2 / 3)) 60
}

try {
    $script = (@($Action) + $Rest) -join ' '
    foreach ($step in $script -split ';') {
        $w = @($step.Trim() -split '\s+', 2)
        $verb = $w[0]; $arg = if ($w.Count -gt 1) { $w[1] } else { '' }
        $n = @($arg -split '\s+' | Where-Object { $_ -ne '' })
        switch ($verb) {
            'tap'   { Send-Touch 1 $n[0] $n[1] 60; Send-Touch 0 $n[0] $n[1] 400 }   # past the double-tap time
            'point' { Send-Mos "p $($n[0]) $($n[1]) 0" 40 }
            'click' { Send-Mos "p $($n[0]) $($n[1]) 0" 40; Send-Mos "p $($n[0]) $($n[1]) 1" 60; Send-Mos "p $($n[0]) $($n[1]) 0" 400 }
            'move'  { Send-Slide ([int]$n[0]) ([int]$n[1]) $false }
            'drag'  { Send-Slide ([int]$n[0]) ([int]$n[1]) $true }
            'text'  { foreach ($c in ($arg.Trim('"') -replace '\\n', "`n").ToCharArray()) { Send-Char $c } }
            'key'   { Send-Key $arg.Trim() }
            'combo' { Send-Key $n[1] $keys[$n[0].ToLower()] }
            ''      { }
            default { throw "unknown action '$verb'" }
        }
    }
} finally {
    $sp.Close()
}
