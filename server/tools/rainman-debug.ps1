<#
  Rainman debug tool

  Show what the server knows (no traffic to the box):
      .\rainman-debug.ps1

  Ask the box for a full debug report and wait until it arrives:
      .\rainman-debug.ps1 -Request

  Change box settings (picked up at the next report):
      .\rainman-debug.ps1 -SetHeartbeat 15
      .\rainman-debug.ps1 -SetNight 18,7

  The secret is read from the environment variable RAINMAN_SECRET
  (DEBUG_SECRET from the server's .env, or UPDATE_SECRET if that is not set):
      $env:RAINMAN_SECRET = "..."
#>

param(
    [string]$Device = "arduino-a",
    [string]$Server = "https://rainman-server.duckdns.org",
    [switch]$Request,
    [int]$WaitMinutes = 40,
    [int]$SetHeartbeat = 0,
    [int[]]$SetNight,
    [switch]$Json
)

$ErrorActionPreference = "Stop"

if (-not $env:RAINMAN_SECRET) {
    Write-Error 'Bitte zuerst $env:RAINMAN_SECRET = "..." setzen.'
}

$headers = @{ Authorization = "Bearer $($env:RAINMAN_SECRET)" }

function Get-Debug {
    Invoke-RestMethod -Uri "$Server/api/debug/$Device" -Headers $headers -Method Get
}

# ---------- change settings ----------

if ($SetHeartbeat -gt 0 -or $SetNight) {
    $config = @{}
    if ($SetHeartbeat -gt 0) { $config.hb = $SetHeartbeat }
    if ($SetNight) { $config.ns = $SetNight[0]; $config.ne = $SetNight[1] }

    $answer = Invoke-RestMethod -Uri "$Server/api/config/$Device" -Headers $headers `
        -Method Put -ContentType "application/json" -Body ($config | ConvertTo-Json)
    $answer | ConvertTo-Json -Depth 5
    return
}

# ---------- request a fresh debug report ----------

if ($Request) {
    $before = (Get-Debug).lastDebugReport.receivedAt

    $answer = Invoke-RestMethod -Uri "$Server/api/debug/$Device/request" -Headers $headers -Method Post
    Write-Host $answer.message
    if ($answer.expectedAt) {
        Write-Host ("Nächste Meldung der Box erwartet gegen {0:HH:mm} Uhr." -f ([datetime]$answer.expectedAt).ToLocalTime())
    }

    $deadline = (Get-Date).AddMinutes($WaitMinutes)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Seconds 30
        $now = (Get-Debug).lastDebugReport.receivedAt
        if ($now -and $now -ne $before) { break }
        Write-Host -NoNewline "."
    }
    Write-Host ""
}

# ---------- show ----------

$debug = Get-Debug

if ($Json) {
    $debug | ConvertTo-Json -Depth 10
    return
}

$d = $debug.device
Write-Host ""
Write-Host "===== Rainman $Device =====" -ForegroundColor Cyan
Write-Host ("Zustand:          {0}  ({1} %)" -f $d.state, $d.prob)
Write-Host ("Verbindung:       {0}" -f $d.connection)
if ($d.lastSeen)     { Write-Host ("Letzte Meldung:   {0:dd.MM. HH:mm:ss}" -f ([datetime]$d.lastSeen).ToLocalTime()) }
if ($d.nextExpected) { Write-Host ("Nächste Meldung:  {0:dd.MM. HH:mm}" -f ([datetime]$d.nextExpected).ToLocalTime()) }
Write-Host ("Uhr der Box:      {0} s Abweichung" -f $d.clockOffsetS)
Write-Host ("Signal:           {0} (0-31)" -f $d.signal)
Write-Host ("Akku:             {0} mV" -f $d.batteryMv)
Write-Host ("Firmware:         {0}" -f $d.firmware)
Write-Host ("Einstellungen:    Heartbeat {0} min, Nacht {1}-{2} Uhr (Version {3})" -f $d.config.hb, $d.config.ns, $d.config.ne, $d.configVersion)
if ($d.errors.Count) { Write-Host ("Fehler:           {0}" -f (($d.errors | ForEach-Object { $_.text }) -join ", ")) -ForegroundColor Yellow }
if ($debug.debugRequestPending) { Write-Host "Debug-Bericht ist angefordert, aber noch nicht da." -ForegroundColor Yellow }

$s = $debug.last24h
Write-Host ""
Write-Host "--- Letzte 24 Stunden ---" -ForegroundColor Cyan
Write-Host ("Meldungen: {0}, davon Regen: {1}, Regenbeginne: {2}, Neustarts: {3}" -f $s.reports, $s.rain_reports, $s.rain_starts, $s.reboots)
Write-Host ("Wahrscheinlichkeit: Mittel {0} %, Maximum {1} %, Signal im Mittel {2}" -f $s.avg_prob, $s.max_prob, $s.avg_signal)

$r = $debug.lastDebugReport
if ($r) {
    Write-Host ""
    Write-Host ("--- Letzter Debug-Bericht ({0:dd.MM. HH:mm:ss}) ---" -f ([datetime]$r.receivedAt).ToLocalTime()) -ForegroundColor Cyan
    Write-Host ("Uhr der Box:     {0}  (synchronisiert: {1})" -f $r.time.local, $r.time.synced)
    Write-Host ("Laufzeit:        {0} s seit dem Aufwachen, Weckgrund: {1}" -f $r.uptimeS, $r.wake)
    Write-Host ("Modell roh:      {0}" -f $r.ml.raw)
    Write-Host ("Nach Filter:     {0}  (an ab {1}, aus unter {2})" -f $r.ml.filtered, $r.ml.thrOn, $r.ml.thrOff)
    Write-Host ("Entscheidung:    {0}" -f $r.decision.state)
    Write-Host ("Rechenzeit:      Merkmale {0} ms, Modell {1} us" -f $r.ml.featureMs, $r.ml.modelUs)
    Write-Host ("Audio:           Spitze {0}, Gleichanteil {1}" -f $r.audio.peak, $r.audio.dc)
    Write-Host ("Letzte Rohwerte: {0}" -f ($r.ml.history -join ", "))
    Write-Host ""
    Write-Host "Merkmale:"
    $r.features.PSObject.Properties | ForEach-Object { Write-Host ("  {0,-14} {1}" -f $_.Name, $_.Value) }

    $a = $debug.analysis
    Write-Host ""
    Write-Host "--- Auswertung des Servers ---" -ForegroundColor Cyan
    Write-Host ("Bericht ist {0} s alt, Uhr der Box weicht {1} s ab." -f $a.reportAgeS, $a.clockOffsetS)
    Write-Host ("Der Filter hat den Rohwert um {0} verändert, Abstand bis zum Umschalten: {1}" -f $a.filterEffect, $a.distanceToSwitch)
}
