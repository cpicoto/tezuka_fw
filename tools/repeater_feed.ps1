<#
.SYNOPSIS
  Repeater PC -> transmitter: send the spectrum-analyzer screen and the IAX (AllStar) audio as one MPEG-TS
  program over UDP to the board's multiplexer (mux mode source 1, default UDP :5002).

.DESCRIPTION
  Uses ffmpeg (in PATH) to capture a window (gdigrab, by its title) or the whole desktop, plus an audio
  capture device (DirectShow: e.g. the Voicemeeter / VB-Cable output that carries the IAX audio from
  HiDesReceiver), encodes H.264 + AAC at a low rate and sends it as TS over UDP. The board's multiplexer
  turns it into DVB service 2 ("<callsign> Spectrum") next to the RTMP feed (service 1).

  This only *receives* audio from the IAX side; nothing is sent to IAX.

.EXAMPLE
  .\repeater_feed.ps1 -ListAudio
  .\repeater_feed.ps1 -Board <sdr-ip> -Window "SDR++" -Audio "CABLE Output (VB-Audio Virtual Cable)"
  .\repeater_feed.ps1 -Board <sdr-ip> -Desktop -Audio "Voicemeeter Out B1 (VB-Audio Voicemeeter VAIO)"

  Video follows the repeater IRD profile (docs/ARCHITECTURE.md): the screen is captured at -Fps, then sent as
  29.97 fps CFR, single-slice H.264 (never -tune zerolatency), Constrained Baseline 4.0, CBR HRD, AUD.
#>
param(
    [string]$Board = "",               # transmitter address (required unless -ListAudio)
    [int]$Port = 5002,
    [string]$Window = "",              # window title for gdigrab (e.g. "SDR++", a browser tab title)
    [switch]$Desktop,                  # capture the whole desktop instead of one window
    [string]$Audio = "",               # DirectShow audio device carrying the IAX audio ("" = silence)
    [int]$Fps = 5,                     # capture rate; the output is always 29.97 fps CFR
    [string]$Size = "640:360",
    [int]$VideoKbps = 300,
    [int]$AudioKbps = 64,
    [int]$Seconds = 0,                 # > 0: stop after this many seconds (tests)
    [switch]$ListAudio
)

$ErrorActionPreference = "Stop"
if (-not (Get-Command ffmpeg -ErrorAction SilentlyContinue)) { throw "ffmpeg not found in PATH" }

if ($ListAudio) {
    # ffmpeg prints the device list on stderr
    & ffmpeg -hide_banner -list_devices true -f dshow -i dummy 2>&1 | Select-String '"' | ForEach-Object { $_.Line }
    return
}
if (-not $Board) { throw "give -Board <sdr-ip> (the transmitter's address)" }
if (-not $Desktop -and -not $Window) { throw "give -Window <title> or -Desktop" }

$video = @("-f", "gdigrab", "-framerate", "$Fps", "-draw_mouse", "0", "-i")
$video += $(if ($Desktop) { "desktop" } else { "title=$Window" })
if ($Audio) {
    $audioIn = @("-f", "dshow", "-audio_buffer_size", "50", "-i", "audio=$Audio")
} else {
    $audioIn = @("-f", "lavfi", "-i", "anullsrc=r=48000:cl=mono")
}
$gop = 60                              # an IDR every 2 s at 29.97 fps: receivers join quickly
$ffArgs = @("-hide_banner", "-loglevel", "warning") + $video + $audioIn + @(
    "-map", "0:v", "-map", "1:a",
    "-vf", "scale=${Size}:force_original_aspect_ratio=decrease,pad=${Size}:(ow-iw)/2:(oh-ih)/2,fps=30000/1001,format=yuv420p",
    "-fps_mode", "cfr", "-r", "30000/1001",
    # repeater IRD profile: single slice (never -tune zerolatency: it turns on sliced threads), CBR HRD, AUD
    "-c:v", "libx264", "-preset", "veryfast", "-profile:v", "baseline", "-level:v", "4.0",
    "-g", "$gop", "-keyint_min", "$gop", "-sc_threshold", "0", "-bf", "0",
    "-x264-params", "slices=1:sliced-threads=0:nal-hrd=cbr:pic-struct=1:aud=1:rc-lookahead=0:sync-lookahead=0",
    "-b:v", "${VideoKbps}k", "-minrate", "${VideoKbps}k", "-maxrate", "${VideoKbps}k", "-bufsize", "${VideoKbps}k",
    "-bsf:v", "h264_metadata=tick_rate=60000/1001:fixed_frame_rate_flag=1",
    "-c:a", "aac", "-b:a", "${AudioKbps}k", "-ac", "1", "-ar", "48000",
    "-f", "mpegts", "-mpegts_service_id", "1", "-pcr_period", "20", "-muxdelay", "0.3"
)
if ($Seconds -gt 0) { $ffArgs += @("-t", "$Seconds") }
$ffArgs += @(
    "udp://${Board}:${Port}?pkt_size=1316"
)
Write-Host "Sending to udp://${Board}:${Port} (captured at $Fps fps, sent 29.97 fps $Size, $VideoKbps + $AudioKbps kbit/s). Ctrl+C to stop."
& ffmpeg @ffArgs
