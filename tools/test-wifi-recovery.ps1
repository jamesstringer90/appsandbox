# Run with Windows PowerShell 5.1. All network and servicing operations below
# are local test doubles. No elevation, switch or Windows feature is needed.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\src\app_win\wifi_recovery.ps1')

function Assert($condition, $message) { if (!$condition) { throw $message } }
function Reset-Test {
    $script:state = @{
        platform = 'Enabled'; module = 'Enabled'; installs = @()
        consent = 6; keep = 6; reboot = $false; prompts = @()
        created = 0; removed = 0; existing = $false; failRemove = $false
    }
}
$nicId = [guid]::NewGuid()
$switchId = [guid]::NewGuid()
function Get-NetAdapter {
    [pscustomobject]@{ InterfaceGuid = $nicId.ToString('B'); InterfaceType = 71
        Status = 'Up'; Name = "Office Wi-Fi ' 5G"; InterfaceDescription = 'Mock WLAN' }
}
function Show-WifiPrompt($Text, $Seconds, $Question) {
    $state.prompts += $Text
    if ($Seconds) { Assert ($Seconds -eq 60) 'Wrong timeout'; return $state.keep }
    return $state.consent
}
function Get-WindowsOptionalFeature($FeatureName, [switch]$Online, $ErrorAction) {
    Assert $Online 'Expected online servicing'
    $value = switch ($FeatureName) {
        'Microsoft-Hyper-V' { $state.platform }
        'Microsoft-Hyper-V-Management-PowerShell' { $state.module }
        default { throw 'Unexpected Windows feature' }
    }
    [pscustomobject]@{ State = $value }
}
function Enable-WindowsOptionalFeature($FeatureName, [switch]$Online, [switch]$All, [switch]$NoRestart, $ErrorAction) {
    Assert ($Online -and $All -and $NoRestart) 'Automatic restart must be disabled'
    $state.installs += $FeatureName
    [pscustomobject]@{ RestartNeeded = $state.reboot }
}
function Get-VMSwitch($Id, $ErrorAction) {
    if ($Id) {
        Assert ($Id -eq $switchId) 'Looked up an unrelated switch'
        return [pscustomobject]@{ Name = 'Test'; Id = $switchId }
    }
    if ($state.existing) { [pscustomobject]@{ Name = 'Other'; NetAdapterInterfaceDescription = 'Mock WLAN' } }
    if ($state.partial) { $state.partial }
}
function New-VMSwitch($Name, $NetAdapterName, $AllowManagementOS, $Notes, $ErrorAction) {
    Assert ($AllowManagementOS -and $NetAdapterName -eq (Get-NetAdapter).Name) 'Invalid uplink or host sharing'
    $state.created++
    if ($state.failCreate) {
        $state.partial = [pscustomobject]@{ Name = $Name; Id = $switchId; Notes = $Notes }
        throw 'Driver failed'
    }
    [pscustomobject]@{ Name = $Name; Id = $switchId }
}
function Remove-VMSwitch($VMSwitch, [switch]$Force, $ErrorAction) {
    Assert ($VMSwitch.Id -eq $switchId) 'Attempt to remove an unrelated switch'
    if ($state.failRemove) { throw 'Removal failed' }
    $state.removed++
}
function Expect-Failure([scriptblock]$Action, $Pattern) {
    try { & $Action | Out-Null } catch {
        if ($_.Exception.Message -like $Pattern) { return }
        throw
    }
    throw "Expected failure matching $Pattern"
}
Reset-Test
Assert ((Enable-WifiRequirements) -eq 0 -and !$state.installs.Count -and !$state.prompts.Count) 'Already enabled'
$state.module = 'DisabledWithPayloadRemoved'
$state.consent = 7
Assert ((Enable-WifiRequirements) -eq 2 -and !$state.installs.Count) 'Declined installation'
$state.consent = 6
$state.reboot = $true
Assert ((Enable-WifiRequirements) -eq 3010) 'Restart required'
Assert (($state.installs -join ',') -eq 'Microsoft-Hyper-V-Management-PowerShell') 'Install only missing components'
Reset-Test
$state.platform = 'Disabled'
$state.module = 'EnablePending'
Assert ((Enable-WifiRequirements) -eq 3010 -and !$state.installs.Count) 'Pending reboot'
$state.module = 'Unknown'
Expect-Failure { Enable-WifiRequirements } '*Unsupported state*'
Assert (!$state.installs.Count) 'Unsupported feature must not partially install'
$state.module = 'Disabled'
Assert ((Enable-WifiRequirements) -eq 0 -and $state.installs.Count -eq 2) 'Both missing'

$check = [Threading.ManualResetEvent]::new($false)
$visible = [pscustomobject]@{ Ready = $true }
$visible | Add-Member ScriptMethod WaitOne { param($ms) $this.Ready }
function Run-Switch { New-SharedWifiSwitch $nicId Test $check $visible }
try {
    Reset-Test
    $state.existing = $true
    Expect-Failure { Run-Switch } '*already uses*'
    Assert (!$state.created -and !$state.removed) 'Existing switch changed'
    Reset-Test
    $state.consent = 7
    Assert ((Run-Switch) -eq 2 -and !$state.created) 'Declined switch creation'
    Reset-Test
    Assert ((Run-Switch) -eq 0 -and $check.WaitOne(0) -and !$state.removed) 'Confirmed switch'
    foreach ($answer in 2, 7, -1) {
        Reset-Test
        $state.keep = $answer
        Assert ((Run-Switch) -eq 4 -and $state.removed -eq 1) 'Undo or timeout'
    }
    Reset-Test
    $visible.Ready = $false
    Expect-Failure { Run-Switch } '*Transparent HCN*'
    Assert ($state.removed -eq 1) 'Missing HCN network must trigger removal'
    $state.failRemove = $true
    Expect-Failure { Run-Switch } '*Automatic removal failed*'
    Reset-Test
    $state.failCreate = $true
    Expect-Failure { Run-Switch } '*Driver failed*'
    Assert ($state.removed -eq 1) 'Partial switch was left behind'
} finally { $check.Dispose() }

# Exercise the same named-event handshake and exit values as the executable.
function Import-Module($Name, $ErrorAction) {
    Assert ($Name -eq 'Hyper-V') 'Unexpected module'
}
$attempt = [guid]::NewGuid()
$eventName = "Local\AppSandboxWifi-$attempt"
$ready = [Threading.EventWaitHandle]::new($true, 'ManualReset', $eventName)
$requested = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$eventName-check")
try {
    Reset-Test
    $state.module = 'Disabled'
    $state.reboot = $true
    Assert ((Invoke-WifiRecovery $nicId $attempt) -eq 3010) 'Restart status lost'
    Assert (!$state.created -and !$requested.WaitOne(0)) 'Created switch before reboot'
    Reset-Test
    Assert ((Invoke-WifiRecovery $nicId $attempt) -eq 0) 'Recovery did not finish'
    Assert ($requested.WaitOne(0) -and $state.created -eq 1) 'Missing HCN verification request'
    Reset-Test
    Assert ((Invoke-WifiRecovery ([guid]::NewGuid()) $attempt) -eq 3) 'Missing adapter accepted'
    Assert (!$state.created -and !$state.installs.Count) 'Changed Windows for missing adapter'
} finally {
    $ready.Dispose()
    $requested.Dispose()
}
Write-Output 'Wi-Fi recovery tests passed'
