# A full memory dump of a game that hangs (FalloutNV.exe), written by 32-bit PowerShell so it's an ordinary 32-bit
# dump that tools/dmp.py reads. Writes NVCoop-crash-hang-<time>.dmp into the folder given (laptop.py fetch copies
# NVCoop-crash-*.dmp). Usage: powershell -File hangdump.ps1 "<game folder>"   (laptop.py hangdump runs it there)
param([string]$Folder)
if ([IntPtr]::Size -ne 4) {
    & "$env:WINDIR\SysWOW64\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath $Folder
    exit $LASTEXITCODE
}
$p = Get-Process FalloutNV -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $p) { 'no FalloutNV running'; exit 1 }
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class HangDump {
    [DllImport("dbghelp.dll", SetLastError = true)]
    public static extern bool MiniDumpWriteDump(IntPtr process, uint pid, IntPtr file, uint type, IntPtr e, IntPtr u,
        IntPtr c);
}
"@
$name = Join-Path $Folder ("NVCoop-crash-hang-" + (Get-Date -Format 'yyyyMMdd-HHmmss') + ".dmp")
$fs = [IO.File]::Create($name)
try {
    # MiniDumpWithFullMemory (2) | MiniDumpWithHandleData (4) | MiniDumpWithThreadInfo (0x1000)
    $ok = [HangDump]::MiniDumpWriteDump($p.Handle, [uint32]$p.Id, $fs.SafeFileHandle.DangerousGetHandle(), 0x1006,
        [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero)
} finally { $fs.Close() }
if ($ok) { "written: " + (Split-Path $name -Leaf) + " (" + [int]((Get-Item $name).Length / 1MB) + " MB)" }
else { "failed: " + [Runtime.InteropServices.Marshal]::GetLastWin32Error(); Remove-Item $name; exit 1 }
