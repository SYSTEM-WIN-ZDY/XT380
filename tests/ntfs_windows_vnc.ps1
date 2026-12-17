# SPDX-License-Identifier: Apache-2.0
# Original loopback-only RFB keyboard client for the runner's disposable VM.
param([Parameter(Mandatory=$true)][int]$Port, [Parameter(Mandatory=$true)][string]$Password,
      [string]$Text = "", [string]$Capture = "", [switch]$ShiftF10, [switch]$Enter)
$ErrorActionPreference = "Stop"
if ($Port -lt 5900 -or $Port -gt 5999) { throw "Test VNC port out of range" }
$client = [System.Net.Sockets.TcpClient]::new()
$client.Connect("127.0.0.1", $Port)
$stream = $client.GetStream()
$stream.ReadTimeout = 5000
$stream.WriteTimeout = 5000
function Read-Exact([int]$Count) {
    $bytes = [byte[]]::new($Count)
    $offset = 0
    while ($offset -lt $Count) {
        $read = $stream.Read($bytes, $offset, $Count - $offset)
        if ($read -eq 0) { throw "VNC disconnected" }
        $offset += $read
    }
    return ,$bytes
}
function Send-Key([uint32]$Symbol, [bool]$Down) {
    $message = [byte[]]::new(8)
    $message[0] = 4
    $message[1] = [byte]$Down
    $message[4] = [byte](($Symbol -shr 24) -band 255)
    $message[5] = [byte](($Symbol -shr 16) -band 255)
    $message[6] = [byte](($Symbol -shr 8) -band 255)
    $message[7] = [byte]($Symbol -band 255)
    $stream.Write($message, 0, $message.Length)
    Start-Sleep -Milliseconds 45
}
try {
    $version = [Text.Encoding]::ASCII.GetString((Read-Exact 12))
    if (-not $version.StartsWith("RFB 003.")) { throw "Unexpected VNC version" }
    $response = [Text.Encoding]::ASCII.GetBytes("RFB 003.003`n")
    $stream.Write($response, 0, $response.Length)
    $security = Read-Exact 4
    if ($security[0] -ne 0 -or $security[1] -ne 0 -or $security[2] -ne 0 -or $security[3] -ne 2) {
        throw ("Unexpected VNC security: " + [BitConverter]::ToString($security))
    }
    if ($Password.Length -ne 8) { throw "An owned eight-byte test password is required" }
    $challenge = Read-Exact 16
    $key = [byte[]]::new(8)
    for ($n = 0; $n -lt 8; ++$n) {
        $value = [byte][char]$Password[$n]
        $reversed = 0
        for ($bit = 0; $bit -lt 8; ++$bit) { $reversed = ($reversed -shl 1) -bor (($value -shr $bit) -band 1) }
        $key[$n] = [byte]$reversed
    }
    $cipher = [Security.Cryptography.DES]::Create()
    $cipher.Mode = [Security.Cryptography.CipherMode]::ECB
    $cipher.Padding = [Security.Cryptography.PaddingMode]::None
    $cipher.Key = $key
    $transform = $cipher.CreateEncryptor()
    $answer = $transform.TransformFinalBlock($challenge, 0, 16)
    $stream.Write($answer, 0, $answer.Length)
    $transform.Dispose()
    $cipher.Dispose()
    $status = Read-Exact 4
    if (($status | Where-Object { $_ -ne 0 }).Count -ne 0) { throw "Owned VNC authentication failed" }
    $stream.WriteByte(1)
    $initial = Read-Exact 24
    $nameLength = ([uint32]$initial[20] -shl 24) -bor ([uint32]$initial[21] -shl 16) -bor `
                  ([uint32]$initial[22] -shl 8) -bor [uint32]$initial[23]
    if ($nameLength -gt 4096) { throw "Unexpected VNC server name" }
    $null = Read-Exact $nameLength
    if ($Capture) {
        Add-Type -AssemblyName System.Drawing
        $width = ([int]$initial[0] -shl 8) -bor [int]$initial[1]
        $height = ([int]$initial[2] -shl 8) -bor [int]$initial[3]
        if ($width -lt 1 -or $width -gt 4096 -or $height -lt 1 -or $height -gt 4096) { throw "Invalid VNC dimensions" }
        $format = [byte[]]::new(20)
        $format[4]=32; $format[5]=24; $format[7]=1
        $format[9]=255; $format[11]=255; $format[13]=255; $format[14]=16; $format[15]=8
        $stream.Write($format,0,$format.Length)
        $encodings = [byte[]]::new(8); $encodings[0]=2; $encodings[3]=1
        $stream.Write($encodings,0,$encodings.Length)
        $request = [byte[]]::new(10); $request[0]=3
        $request[6]=[byte](($width -shr 8) -band 255); $request[7]=[byte]($width -band 255)
        $request[8]=[byte](($height -shr 8) -band 255); $request[9]=[byte]($height -band 255)
        $stream.Write($request,0,$request.Length)
        $bitmap = [Drawing.Bitmap]::new($width,$height,[Drawing.Imaging.PixelFormat]::Format32bppRgb)
        $locked = $bitmap.LockBits([Drawing.Rectangle]::new(0,0,$width,$height),
                                  [Drawing.Imaging.ImageLockMode]::WriteOnly,[Drawing.Imaging.PixelFormat]::Format32bppRgb)
        try {
            $type = (Read-Exact 1)[0]
            if ($type -ne 0) { throw "Unexpected VNC framebuffer message" }
            $header = Read-Exact 3
            $count = ([int]$header[1] -shl 8) -bor [int]$header[2]
            for ($n=0; $n -lt $count; ++$n) {
                $rectangle=Read-Exact 12
                $x=([int]$rectangle[0] -shl 8) -bor [int]$rectangle[1]
                $y=([int]$rectangle[2] -shl 8) -bor [int]$rectangle[3]
                $rw=([int]$rectangle[4] -shl 8) -bor [int]$rectangle[5]
                $rh=([int]$rectangle[6] -shl 8) -bor [int]$rectangle[7]
                if (($rectangle[8..11] | Where-Object { $_ -ne 0 }).Count -ne 0 -or
                    $x+$rw -gt $width -or $y+$rh -gt $height) { throw "Unexpected VNC rectangle" }
                $pixels=Read-Exact ($rw*$rh*4)
                for ($row=0; $row -lt $rh; ++$row) {
                    [Runtime.InteropServices.Marshal]::Copy($pixels,$row*$rw*4,
                        [IntPtr]::Add($locked.Scan0,($y+$row)*$locked.Stride+$x*4),$rw*4)
                }
            }
        } finally { $bitmap.UnlockBits($locked) }
        $bitmap.Save($Capture,[Drawing.Imaging.ImageFormat]::Png)
        $bitmap.Dispose()
    }
    if ($ShiftF10) {
        Send-Key 0xffe1 $true
        Send-Key 0xffc7 $true
        Send-Key 0xffc7 $false
        Send-Key 0xffe1 $false
        Start-Sleep -Seconds 2
    }
    foreach ($character in $Text.ToCharArray()) {
        $symbol = [uint32][char]$character
        if ($symbol -lt 32 -or $symbol -gt 126) { throw "Only ASCII test commands are accepted" }
        $shift = "%:()>`"&".Contains([string]$character) -or ($symbol -ge 65 -and $symbol -le 90)
        if ($shift) { Send-Key 0xffe1 $true }
        Send-Key $symbol $true
        Send-Key $symbol $false
        if ($shift) { Send-Key 0xffe1 $false }
    }
    if ($Enter) { Send-Key 0xff0d $true; Send-Key 0xff0d $false }
} finally {
    $stream.Dispose()
    $client.Dispose()
}
