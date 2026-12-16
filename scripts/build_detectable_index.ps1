param(
    [string]$OutPath = (Join-Path (Split-Path -Parent $PSScriptRoot) "dist\detectable_index.txt")
)

$ErrorActionPreference = "Stop"
[System.Net.ServicePointManager]::SecurityProtocol = [System.Net.SecurityProtocolType]::Tls12

function Normalize-DiscordKey([string]$raw) {
    if ([string]::IsNullOrWhiteSpace($raw)) { return "" }
    $clean = $raw.Replace([char]0x2122, ' ').Replace([char]0x00AE, ' ').Replace([char]0x00A9, ' ')
    foreach ($suf in @('(US)', '(EU)', '(JP)', '(ASIA)', '(PS4)', '(EN)')) {
        $clean = $clean.Replace($suf, ' ')
    }
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($clean)
    $sb = New-Object System.Text.StringBuilder
    $prevSpace = $true
    foreach ($b in $bytes) {
        $isAlnum = (($b -ge 48 -and $b -le 57) -or ($b -ge 65 -and $b -le 90) -or ($b -ge 97 -and $b -le 122))
        if ($isAlnum) {
            if ($b -ge 65 -and $b -le 90) { $b = $b + 32 }
            [void]$sb.Append([char]$b)
            $prevSpace = $false
        } else {
            if (-not $prevSpace) {
                [void]$sb.Append(' ')
                $prevSpace = $true
            }
        }
    }
    return $sb.ToString().TrimEnd(' ')
}

function Score-Entry([string]$canonName) {
    $lower = $canonName.ToLowerInvariant()
    $penalty = 0
    if ($lower -match '\b(beta|demo|trial|test|pts|playtest)\b') { $penalty += 1000 }
    return $penalty + $canonName.Length
}

Write-Host "Descargando catalogo detectable de Discord..."
$wc = New-Object System.Net.WebClient
$wc.Encoding = [System.Text.Encoding]::UTF8
$wc.Headers.Add("User-Agent", "PSCordia-IndexBuilder/1.0")
$jsonText = $wc.DownloadString("https://discord.com/api/v10/applications/detectable")

Add-Type -AssemblyName System.Web.Extensions
$ser = New-Object System.Web.Script.Serialization.JavaScriptSerializer
$ser.MaxJsonLength = [int]::MaxValue
$items = $ser.DeserializeObject($jsonText)

$byKey = @{}
foreach ($item in $items) {
    if ($null -eq $item) { continue }
    $id = [string]$item["id"]
    $name = ([string]$item["name"]).Replace("`t", " ").Replace("`r", "").Replace("`n", " ").Trim()
    if (-not ($id -match '^\d+$') -or [string]::IsNullOrWhiteSpace($name)) { continue }

    $key = Normalize-DiscordKey $name
    if ([string]::IsNullOrWhiteSpace($key)) { continue }

    $score = Score-Entry $name
    if ($byKey.ContainsKey($key)) {
        if ($score -lt $byKey[$key].Score) {
            $byKey[$key] = @{ Id = $id; Name = $name; Score = $score }
        }
    } else {
        $byKey[$key] = @{ Id = $id; Name = $name; Score = $score }
    }
}

$outDir = Split-Path -Parent $OutPath
if (-not (Test-Path $outDir)) {
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
}

$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
$sw = New-Object System.IO.StreamWriter($OutPath, $false, $utf8NoBom)
$sw.NewLine = "`n"
foreach ($key in ($byKey.Keys | Sort-Object)) {
    $entry = $byKey[$key]
    $sw.WriteLine("$key`t$($entry.Id)`t$($entry.Name)")
}
$sw.Close()

$fi = Get-Item $OutPath
Write-Host "Generado $OutPath : $($byKey.Count) entradas, $($fi.Length) bytes"
