# Generates justcount.ico: JustPlay's rounded square in orange, with a white
# metronome. Run from PowerShell 7 on Windows:  ./res/make-icon.ps1
Add-Type -AssemblyName System.Drawing

$sizes = 16, 24, 32, 48, 64, 128, 256
$out = Join-Path $PSScriptRoot 'justcount.ico'

function New-IconPng([int]$s) {
    $bmp = New-Object System.Drawing.Bitmap $s, $s, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'
    $g.PixelOffsetMode = 'HighQuality'

    # Background: rounded square with a top-to-bottom gradient, the same
    # shape as JustPlay's icon but orange instead of blue.
    $m = [Math]::Max(1, $s * 0.04)
    $w = $s - 2 * $m
    $r = $w * 0.22
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $path.AddArc($m, $m, 2 * $r, 2 * $r, 180, 90)
    $path.AddArc($m + $w - 2 * $r, $m, 2 * $r, 2 * $r, 270, 90)
    $path.AddArc($m + $w - 2 * $r, $m + $w - 2 * $r, 2 * $r, 2 * $r, 0, 90)
    $path.AddArc($m, $m + $w - 2 * $r, 2 * $r, 2 * $r, 90, 90)
    $path.CloseFigure()
    $rect = New-Object System.Drawing.RectangleF $m, $m, $w, $w
    $top = [System.Drawing.Color]::FromArgb(255, 255, 160, 64)
    $bottom = [System.Drawing.Color]::FromArgb(255, 214, 84, 22)
    $bg = New-Object System.Drawing.Drawing2D.LinearGradientBrush $rect, $top, $bottom, 90
    $g.FillPath($bg, $path)

    $small = $s -lt 32

    # Metronome body: a white trapezoid, narrow at the top.
    $bh = $s * ($(if ($small) { 0.50 } else { 0.46 }))
    $bw = $bh * 0.78
    $bx = $s / 2
    $by = $s / 2 + $bh * 0.69          # bottom edge; body + pendulum tip are centred
    $body = New-Object System.Drawing.Drawing2D.GraphicsPath
    $body.AddPolygon([System.Drawing.PointF[]]@(
        (New-Object System.Drawing.PointF ($bx - $bw * 0.28), ($by - $bh)),
        (New-Object System.Drawing.PointF ($bx + $bw * 0.28), ($by - $bh)),
        (New-Object System.Drawing.PointF ($bx + $bw / 2), $by),
        (New-Object System.Drawing.PointF ($bx - $bw / 2), $by)))
    $g.FillPath([System.Drawing.Brushes]::White, $body)

    # Pendulum: swung to the right, pivoting near the base. Dark where it
    # crosses the body, white where it sticks out over the background.
    $len = $bh * 1.25
    $ang = 12 * [Math]::PI / 180
    $px = $bx; $py = $by - $bh * 0.16
    $ex = $px + $len * [Math]::Sin($ang); $ey = $py - $len * [Math]::Cos($ang)
    $pw = [Math]::Max(1.5, $s * 0.075)
    $dark = New-Object System.Drawing.Pen $bottom, $pw
    $light = New-Object System.Drawing.Pen ([System.Drawing.Color]::White), $pw
    foreach ($p in $dark, $light) { $p.StartCap = 'Round'; $p.EndCap = 'Round' }
    $g.SetClip($body)
    $g.DrawLine($dark, $px, $py, $ex, $ey)
    $g.ResetClip()
    $g.SetClip($body, [System.Drawing.Drawing2D.CombineMode]::Exclude)
    $g.DrawLine($light, $px, $py, $ex, $ey)
    $g.ResetClip()

    # Sliding weight on the pendulum (32px and up).
    if (-not $small) {
        $f = 0.45
        $wx = $px + ($ex - $px) * $f; $wy = $py + ($ey - $py) * $f
        $ws = $s * 0.13
        $wb = New-Object System.Drawing.SolidBrush $bottom
        $g.FillEllipse($wb, $wx - $ws / 2, $wy - $ws / 2, $ws, $ws)
        $wb.Dispose()
    }
    $dark.Dispose(); $light.Dispose(); $body.Dispose()

    $g.Dispose()
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    , $ms.ToArray()
}

# ICO container: header, one 16-byte directory entry per image, then PNG data.
$images = foreach ($s in $sizes) { , (New-IconPng $s) }
$ms = New-Object System.IO.MemoryStream
$bw = New-Object System.IO.BinaryWriter $ms
$bw.Write([UInt16]0); $bw.Write([UInt16]1); $bw.Write([UInt16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $dim = $(if ($sizes[$i] -ge 256) { 0 } else { $sizes[$i] })
    $bw.Write([byte]$dim); $bw.Write([byte]$dim)
    $bw.Write([byte]0); $bw.Write([byte]0)
    $bw.Write([UInt16]1); $bw.Write([UInt16]32)
    $bw.Write([UInt32]$images[$i].Length); $bw.Write([UInt32]$offset)
    $offset += $images[$i].Length
}
foreach ($img in $images) { $bw.Write($img) }
$bw.Flush()
[System.IO.File]::WriteAllBytes($out, $ms.ToArray())
"Wrote $out ($($ms.Length) bytes, sizes: $($sizes -join ', '))"
