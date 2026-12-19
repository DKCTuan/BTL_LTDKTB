# Không có -Auto: mở shell trong guest. Dùng exit để lưu log vào payload.
# -Auto 0 chạy bản chuẩn, -Auto 1 và 2 chạy hai bản lỗi trong máy ảo.
# Rootfs dùng snapshot. Chỉ đĩa payload giữ thay đổi sau khi tắt máy.
param(
    [ValidateRange(-1,2)][int]$Auto = -1,
    [ValidateRange(1,99999)][int]$Secs = 60,
    [ValidateRange(2,64)][int]$Smp = 4,
    [string]$Dir = "",
    [string]$Qemu = "C:\Program Files\qemu\qemu-system-aarch64.exe"
)
if (-not $Dir) {
    # Đường dẫn Windows của ~/sbpipe-arm64 trong distro WSL mặc định.
    $Dir = (wsl -e bash -c 'wslpath -w ~/sbpipe-arm64').Trim()
}
$kernel = Join-Path $Dir "linux\arch\arm64\boot\Image"
foreach ($f in @($Qemu, $kernel, "$Dir\rootfs-arm64.img", "$Dir\payload.img")) {
    if (-not (Test-Path -LiteralPath $f -PathType Leaf)) { Write-Error "Không tìm thấy $f"; exit 2 }
}
$append = "root=/dev/vda rw console=ttyAMA0 loglevel=4 panic=-1 init=/sbin/sbpipe-init"
if ($Auto -ge 0) { $append += " sbpipe.auto=$Auto sbpipe.secs=$Secs" }

$vmArgs = @('-M','virt','-cpu','cortex-a57','-smp',"$Smp",'-m','2048',
    '-accel','tcg,thread=multi','-no-reboot','-nic','none',
    '-kernel',$kernel,'-append',$append,
    '-drive',"file=$Dir\rootfs-arm64.img,format=raw,if=virtio,snapshot=on",
    '-drive',"file=$Dir\payload.img,format=raw,if=virtio")
if ($Auto -lt 0) {
    & $Qemu @vmArgs -nographic
    exit $LASTEXITCODE
}

# Đọc trạng thái từ console của chính phiên này, không dùng kết quả cũ.
$ErrorActionPreference = 'Stop'
$logDir = Join-Path (Split-Path $PSScriptRoot -Parent) 'logs'
New-Item -ItemType Directory -Path $logDir -Force | Out-Null
$serial = Join-Path $logDir ("serial_{0}_bug{1}.log" -f (Get-Date -Format yyyyMMdd_HHmmss_fff), $Auto)
$vmArgs += @('-display','none','-monitor','none','-serial',"file:$serial")
$quoted = $vmArgs | ForEach-Object { '"' + $_ + '"' }
Write-Output "Console: $serial"
$vm = Start-Process -FilePath $Qemu -ArgumentList ($quoted -join ' ') -WindowStyle Hidden -PassThru
if (-not $vm.WaitForExit(($Secs + 2400) * 1000)) {
    $vm.Kill()
    Write-Error 'QEMU timeout. Kiem tra serial log truoc khi chay lai.' -ErrorAction Continue
    exit 2
}
if ($vm.ExitCode -ne 0 -or !(Test-Path $serial)) { exit 2 }
$consoleText = Get-Content -LiteralPath $serial -Raw -Encoding UTF8
$result = [regex]::Match($consoleText, 'sbpipe-init: run_tests.sh EXIT=([0-3])')
if ($consoleText -notmatch 'sbpipe-init: .* /root/sbpipe .*payload' -or !$result.Success) {
    Write-Error 'Thieu ket qua hoac khong luu duoc payload. Xem serial log.' -ErrorAction Continue
    exit 2
}
$rc = [int]$result.Groups[1].Value
Write-Output "Guest run_tests.sh EXIT=$rc"
exit $rc
