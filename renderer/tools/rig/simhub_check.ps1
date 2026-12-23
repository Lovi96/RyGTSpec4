# FEAT-GT7-793: has SimHub's own code read RyGT's definition file and one datagram, in this process only
# (SimHub itself is not touched). Run it with the 32-bit Windows PowerShell:
#   simhub_check.ps1 <definition.simdef> <datagram: "rig_tests <file>" writes one> [SimHub's folder]
param([string]$Definition, [string]$Datagram, [string]$SimHub = 'C:\Program Files (x86)\SimHub')
$ErrorActionPreference = 'Stop'
[AppDomain]::CurrentDomain.add_AssemblyResolve({
    param($s, $e)
    $file = $SimHub + '\' + $e.Name.Split(',')[0] + '.dll' # no cmdlets here: they ask for assemblies too
    if ([IO.File]::Exists($file)) { [Reflection.Assembly]::LoadFrom($file) }
})
$plugins = [Reflection.Assembly]::LoadFrom("$SimHub\SimHub.Plugins.dll")
$space = 'SimHub.Plugins.ExternalSims'
$manifestType = $plugins.GetType("$space.ExternalSimManifest", $true)
# SimHub reads the file with converters it sets up at its own start: the same object is filled by hand here.
$file = [IO.File]::ReadAllText($Definition) | ConvertFrom-Json
$manifest = $manifestType.GetMethod('CreateNew').Invoke($null, @())
$manifest.Name = $file.Name
$manifest.UniqueId = [guid]$file.UniqueId
$manifest.DefaultUDPPort = $file.DefaultUDPPort
$fieldType = $plugins.GetType("$space.Fields.StandardFields.StandardField", $true)
$kind = $plugins.GetType("$space.Fields.StandardFields.StandardFieldType", $true)
$manifest.TelemetryDefinition.Fields.Clear()
foreach ($entry in $file.TelemetryDefinition.Fields) {
    $field = [Activator]::CreateInstance($fieldType)
    $fieldType.GetProperty('FieldType').SetValue($field, [Enum]::Parse($kind, $entry.FieldType))
    $manifest.TelemetryDefinition.Fields.Add($field)
}
$runtimeType = $plugins.GetType("$space.Runtime.RuntimeExternalSimManifest")
$all = [Reflection.BindingFlags]'Public,NonPublic,Instance'
$constructor = $runtimeType.GetConstructors($all) | Select-Object -First 1
$arguments = @($constructor.GetParameters() | ForEach-Object {
    if ($_.ParameterType -eq $manifestType) { $manifest } elseif ($_.ParameterType -eq [string]) { $Definition } elseif ($_.ParameterType -eq [bool]) { $false } else { $null }
})
$runtime = $constructor.Invoke($arguments)
$parser = $plugins.GetType("$space.Parser.ExternalSimTelemetryParser").GetConstructors($all)[0].Invoke(@($runtime))
"SimHub: game $($parser.ExpectedGameSignature), telemetry $($parser.ExpectedTelemetrySignature); file: game $($file.GameSignature), telemetry $($file.TelemetrySignature); $($parser.ExpectedPacketLength) bytes, $($manifest.TelemetryDefinition.Fields.Count) fields, UDP $($manifest.DefaultUDPPort)"
$parse = $parser.GetType().GetMethods($all) | Where-Object { $_.Name -eq 'Parse' -and $_.GetParameters()[0].ParameterType -eq [byte[]] }
$result = $parse.Invoke($parser, @(, [IO.File]::ReadAllBytes($Datagram)))
"datagram: $($result.ParseStatus)"
if ("$($result.ParseStatus)" -ne 'Valid') { exit 1 }
$result.Header | Format-List | Out-String -Width 200
foreach ($pair in $result.Telemetry.Telemetry.GetEnumerator()) { '{0} = {1}' -f $pair.Key, $pair.Value.Value }
