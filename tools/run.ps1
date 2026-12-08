# Launch style9-os in an interactive QEMU window while also mirroring
# every COM1 byte into a host file -- so the assistant can read what
# happened by tailing serial.log instead of asking for screenshots.
#
# The kernel's tty already mirrors to UART (see dev/tty.c + dev/uart.c),
# so kprintf / printf / klog / driver banners ALL land in serial.log.
# Display window stays interactive so you can type into the shell.
#
# Usage:
#   .\tools\run.ps1                          # default kernel.elf + disk.img
#   .\tools\run.ps1 -Disk path\to\other.img  # alternate disk image
#   .\tools\run.ps1 -NoDisk                  # no -hda at all
#   .\tools\run.ps1 -KillExisting            # kill stale qemu first
#   .\tools\run.ps1 -MonitorPort 4444        # expose the QEMU monitor on TCP
#
# -MonitorPort opens QEMU's monitor on a local TCP socket so tools\sendkeys.ps1
# can inject real PS/2 keystrokes.  That is the only way to exercise the
# keyboard path without a human at the keyboard: sendkey goes in at the
# controller, through IRQ1, through the driver, through the line discipline --
# the same road a finger takes.

[CmdletBinding()]
param(
    [string] $Kernel       = 'D:\style9\os\kernel.elf',
    [string] $Disk         = 'D:\style9\os\disk.img',
    [string] $LogFile      = 'D:\style9\os\serial.log',
    [string] $Qemu         = 'C:\Program Files\qemu\qemu-system-x86_64.exe',
    [string] $Cpu          = 'Nehalem',  # measured: gls needs SSE4.2 (pcmpgtq), nothing needs AVX -- see QEMU_CPU in the Makefile
    # Empty is QEMU's own choice, its emulator (TCG).  'whpx' runs the guest on
    # the host's processor: four CPUs truly in parallel, and features TCG does
    # not model -- PCID and INVPCID above all.  Under whpx name a model that
    # has them, e.g. -Cpu Skylake-Client-v1; 'host' and 'max' do not boot.
    [string] $Accel        = '',
    # Four processors because a machine with one has no MADT worth reading and
    # no application processor to start.  The kernel brings up as many as it
    # can and reports the ones it did not, so a guest with more vCPUs than the
    # kernel's MAXCPU is a tested case rather than a broken boot.  The three
    # extra vCPUs sit in the firmware's halt loop until the kernel starts them,
    # which costs the host nothing.
    #
    # A string, so a topology can be given too.  With -Cpu max,
    #   -Smp '3,maxcpus=512,sockets=2,cores=256,threads=1'
    #   -Extra '-device','max-x86_64-cpu,socket-id=1,core-id=0,thread-id=0'
    # puts a fourth processor at APIC id 256: the firmware then hands the
    # machine over in x2APIC mode and lists that one in an x2APIC MADT entry.
    [string] $Smp          = '4',
    # More of QEMU's command line, an element per word.
    [string[]] $Extra      = @(),
    # q35 puts the disks on an AHCI controller (PCIe, ECAM, MSI); 'pc' puts
    # them on the PIIX's legacy IDE channels, the ATA PIO driver's ground.
    [string] $Machine      = 'q35',
    # A second disk the kernel's write tests may destroy, made here if absent
    # and marked in sector 0 (DISK_SCRATCH_MAGIC, dev/disk.h); the kernel
    # writes no disk without that mark.
    [string] $Scratch      = 'D:\style9\os\obj\scratch.img',
    [int]    $MonitorPort  = 0,
    [switch] $NoDisk,
    [switch] $NoScratch,
    [switch] $KillExisting
)

if ($KillExisting) {
    Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue |
        Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 200
}

if (-not (Test-Path $Kernel)) {
    Write-Error "kernel not built: $Kernel  (run 'make' in WSL first)"
    exit 1
}

# Fresh log each boot.  QEMU opens the file truncating, but explicitly
# removing here means stale bytes from a previous run never linger if
# this script is interrupted before QEMU touches the file.
Remove-Item $LogFile -ErrorAction SilentlyContinue

# QEMU on Windows is happier with forward-slash paths in chardev specs.
$logFwd = $LogFile.Replace('\','/')

$qemuArgs = @(
    '-M',       $Machine,
    '-cpu',     $Cpu,
    '-smp',     $Smp,
    '-kernel',  $Kernel,
    '-no-reboot',
    '-serial',  "file:$logFwd"
)
if ($Accel -ne '') {
    $qemuArgs += @('-accel', $Accel)
}
if (-not $NoDisk -and (Test-Path $Disk)) {
    # format=raw is stated rather than left to QEMU's probing, and the reason
    # is specific: when QEMU guesses the format it protects block 0 against
    # writes, on the theory that a guessed image might have a header there.
    # An APFS container keeps its anchor superblock in block 0 and the kernel
    # rewrites it at the end of every checkpoint, so under probing that write
    # is the one QEMU is most likely to refuse.
    $qemuArgs += @('-drive', "file=$Disk,format=raw,if=ide,index=0")
}
if (-not $NoDisk -and -not $NoScratch) {
    if (-not (Test-Path $Scratch)) {
        $magic = [System.Text.Encoding]::ASCII.GetBytes(
            'style9 scratch disk: the kernel writes here')
        $fs = [System.IO.File]::Create($Scratch)
        try {
            $fs.SetLength(16MB)
            $fs.Write($magic, 0, $magic.Length)
        } finally {
            $fs.Close()
        }
    }
    # index=1: the second AHCI port on q35, the primary slave on pc.
    $qemuArgs += @('-drive', "file=$Scratch,format=raw,if=ide,index=1")
}
if ($MonitorPort -gt 0) {
    $qemuArgs += @('-monitor', "tcp:127.0.0.1:$MonitorPort,server,nowait")
}
if ($Extra.Count -gt 0) {
    $qemuArgs += $Extra
}

Write-Host "starting QEMU; serial -> $LogFile"
Start-Process -FilePath $Qemu -ArgumentList $qemuArgs `
    -WorkingDirectory (Split-Path $Kernel)
