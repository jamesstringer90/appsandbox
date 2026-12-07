# Embedded in the Windows GUI. The caller supplies two GUIDs, never script text
# from a VM or adapter name. All switch changes run locally even if Wi-Fi drops.
function Show-WifiPrompt($Text, $Seconds = 0, $Question = $false) {
    Add-Type -AssemblyName System.Windows.Forms
    $title = 'App Sandbox | External Wi-Fi'
    if (!$Seconds) {
        if (!$Question) {
            return [int][Windows.Forms.MessageBox]::Show($Text, $title, 'OK', 'Information', 'Button1', 'DefaultDesktopOnly')
        }
        return [int][Windows.Forms.MessageBox]::Show($Text, $title, 'YesNo', 'Warning', 'Button2', 'DefaultDesktopOnly')
    }
    # The countdown runs in this local process, independently of the app,
    # DNS and the network. Closing the window has the same effect as Undo.
    $form = New-Object Windows.Forms.Form
    $timer = New-Object Windows.Forms.Timer
    try {
        $form.Text = $title
        $form.TopMost = $true
        $form.StartPosition = 'CenterScreen'
        $form.FormBorderStyle = 'FixedDialog'
        $form.MaximizeBox = $false
        $form.MinimizeBox = $false
        $form.AutoScaleMode = 'Dpi'
        $form.ClientSize = New-Object Drawing.Size(470, 190)
        $label = New-Object Windows.Forms.Label
        $label.SetBounds(20, 18, 430, 112)
        $label.Text = $Text
        $undo = New-Object Windows.Forms.Button
        $undo.SetBounds(130, 140, 145, 32)
        $undo.Text = "Undo ($Seconds s)"
        $undo.DialogResult = 'Cancel'
        $keep = New-Object Windows.Forms.Button
        $keep.SetBounds(285, 140, 165, 32)
        $keep.Text = 'Keep connection'
        $keep.DialogResult = 'Yes'
        $form.Controls.AddRange(@($label, $undo, $keep))
        $form.CancelButton = $undo
        $form.AcceptButton = $undo
        $clock = [Diagnostics.Stopwatch]::StartNew()
        $timer.Interval = 250
        $timer.Add_Tick({
            $left = [Math]::Ceiling($Seconds - $clock.Elapsed.TotalSeconds)
            if ($left -le 0) { $form.Close() } else { $undo.Text = "Undo ($left s)" }
        })
        $timer.Start()
        return [int]$form.ShowDialog()
    } finally {
        $timer.Dispose()
        $form.Dispose()
    }
}

function Get-WifiUplink([guid]$Id) {
    $nic = @(Get-NetAdapter | Where-Object { [guid]$_.InterfaceGuid -eq $Id })
    if ($nic.Count -ne 1 -or $nic[0].InterfaceType -ne 71 -or $nic[0].Status -ne 'Up') {
        throw 'The selected Wi-Fi adapter is no longer connected. Reconnect it and try again.'
    }
    $nic[0]
}

function Enable-WifiRequirements {
    # Query both before enabling either. Unsupported editions must stay untouched.
    $features = [ordered]@{
        'Microsoft-Hyper-V' = 'Hyper-V Platform'
        'Microsoft-Hyper-V-Management-PowerShell' = 'Hyper-V PowerShell module'
    }
    $missing = @()
    foreach ($key in $features.Keys) {
        try { $featureState = (Get-WindowsOptionalFeature -Online -FeatureName $key -ErrorAction Stop).State }
        catch { throw "Windows cannot provide $($features[$key]). Use an existing switch or NAT. $($_.Exception.Message)" }
        switch ($featureState) {
            'Enabled' { continue }
            'EnablePending' { return 3010 }
            'DisablePending' { return 3010 }
            'Disabled' { $missing += $key }
            'DisabledWithPayloadRemoved' { $missing += $key }
            default { throw "Unsupported state for $($features[$key]) ($featureState)." }
        }
    }
    if (!$missing.Count) { return 0 }
    $names = ($missing | ForEach-Object { '  - ' + $features[$_] }) -join "`n"
    $text = "Enable these optional Windows components?`n`n$names`n`nWindows may download files and require a restart. These components stay enabled even if you later remove the switch. App Sandbox will never restart Windows automatically."
    if ((Show-WifiPrompt $text 0 $true) -ne 6) { return 2 }
    $reboot = $false
    foreach ($key in $missing) {
        $result = Enable-WindowsOptionalFeature -Online -FeatureName $key -All -NoRestart -ErrorAction Stop
        if ($result.RestartNeeded) { $reboot = $true }
    }
    if ($reboot) { return 3010 }
    return 0
}

function New-SharedWifiSwitch([guid]$AdapterId, $Name, $Check, $Visible) {
    $nic = Get-WifiUplink $AdapterId
    $existing = @(Get-VMSwitch -ErrorAction Stop)
    if ($existing | Where-Object { $_.Name -eq $Name -or $_.NetAdapterInterfaceDescription -eq $nic.InterfaceDescription }) {
        throw 'A switch already uses this name or adapter. Check the existing switches in External. No switch was changed.'
    }
    $text = "Create '$Name' on '$($nic.Name)' and share it with Windows?`n`nWi-Fi may disconnect. Run this locally and save your work first. The VM will be exposed to your LAN.`n`nAfter creation, check your connection and confirm within 60 seconds. Otherwise App Sandbox will try to remove the new switch. Recovery is not guaranteed."
    if ((Show-WifiPrompt $text 0 $true) -ne 6) { return 2 }
    $nic = Get-WifiUplink $AdapterId
    $created = $null
    $keep = $false
    $marker = 'App Sandbox Wi-Fi setup ' + [guid]::NewGuid().ToString()
    try {
        try {
            $created = New-VMSwitch -Name $Name -NetAdapterName $nic.Name -AllowManagementOS $true -Notes $marker -ErrorAction Stop
        } catch {
            # A driver can fail after Windows registers the switch. Only claim
            # a partial result bearing this exact attempt's ownership marker.
            $partial = @(Get-VMSwitch -ErrorAction SilentlyContinue | Where-Object {
                $_.Name -eq $Name -and $_.Notes -eq $marker
            })
            if ($partial.Count -eq 1) { $created = $partial[0] }
            throw
        }
        if (!$created.Id) { throw "Windows did not return a switch ID. Check '$Name' in Windows." }
        # Only the desktop process can confirm that its own HCN enumeration sees
        # the switch. A Hyper-V switch ID is not an HCN network ID.
        $null = $Check.Set()
        if (!$Visible.WaitOne(30000)) {
            throw 'App Sandbox could not see the new switch as a Transparent HCN network.'
        }
        $text = "Does your Windows connection still work?`n`nCheck Wi-Fi and open a website. Keep '$Name' only if the connection works. Otherwise the new switch will be removed when the countdown ends."
        if ((Show-WifiPrompt $text 60 $true) -ne 6) { return 4 }
        $keep = $true
        return 0
    } finally {
        if (!$keep -and $created.Id) {
            try {
                $owned = Get-VMSwitch -Id $created.Id -ErrorAction Stop
                if ($owned.Name -ne $Name) { throw 'The switch was renamed.' }
                Remove-VMSwitch -VMSwitch $owned -Force -ErrorAction Stop
            } catch {
                throw "Automatic removal failed. Check '$Name' (ID $($created.Id)) locally. $($_.Exception.Message)"
            }
        }
    }
}

function Invoke-WifiRecovery([guid]$AdapterId, [guid]$Attempt) {
    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'
    $visible = $check = $null
    try {
        $visible = [Threading.EventWaitHandle]::OpenExisting("Local\AppSandboxWifi-$Attempt")
        $check = [Threading.EventWaitHandle]::OpenExisting("Local\AppSandboxWifi-$Attempt-check")
        $null = Get-WifiUplink $AdapterId
        $status = Enable-WifiRequirements
        if ($status) { return $status }
        Import-Module Hyper-V -ErrorAction Stop
        $name = 'AppSandbox Wi-Fi ' + $Attempt.ToString().Substring(0, 8)
        return New-SharedWifiSwitch $AdapterId $name $check $visible
    } catch {
        $null = Show-WifiPrompt ("External Wi-Fi setup could not finish.`n`n" + $_.Exception.Message)
        return 3
    } finally {
        if ($visible) { $visible.Dispose() }
        if ($check) { $check.Dispose() }
    }
}
