# Read only. Prints text facts about how the programs in a game folder reach PhysX and CUDA: import tables,
# who loads nvcuda/nvapi/PhysX by which call, GPU code kinds, and PhysX runtime ids. It writes nothing,
# copies nothing and prints no code bytes.
#   powershell -ExecutionPolicy Bypass -File inspect-game.ps1 -Dir "<game>\Binaries\Win32"
param([Parameter(Mandatory = $true)][string]$Dir)

$latin = [Text.Encoding]::GetEncoding(28591)
$names = 'nvcuda', 'nvapi', 'cudart', 'PhysXCore', 'PhysXDevice', 'PhysXUpdateLoader', 'PhysXCore Path', 'AGEIA Technologies', 'enableLocalPhysXCore'
# PhysXUpdateLoader's table: which System Software runtime a game asks for.
$ids = '1F0D3CC8-ADDF-49b3-87B3-F232A762B0C8', '26097F37-C68B-4fc0-AA37-6FE164B5308A', '351C9090-206D-4915-AF80-86C5F4F22ECD',
       '3F527913-C421-4c9b-BDBA-C22346819C37', '56C8B958-C577-4BC6-AEB7-4F8D3BB436C7', '5A9F1682-9FE0-4c7f-A50E-5182B3C9EFEC',
       '62849F71-B304-487f-BA78-82D8704BAB07', '7E3AE57C-FA76-4bd3-9CC6-A0A1369354E1', '844243E3-18C6-4CF2-86FB-73BE2921551D',
       '974EB307-2545-477A-90DA-07022E82A068', 'B1BD90FB-BC49-428a-8FF1-549B931E903E', 'B7525822-D374-43c2-8843-B1E4CC1EB042'

function U16($o) { [BitConverter]::ToUInt16($script:b, $o) }
function U32($o) { [BitConverter]::ToUInt32($script:b, $o) }
function CStr($o) { $e = $script:t.IndexOf([char]0, $o); $script:t.Substring($o, $e - $o) }
function Off($rva) {
    foreach ($s in $script:secs) { if ($rva -ge $s.va -and $rva -lt $s.va + [Math]::Max($s.vs, $s.rs)) { return [int]($s.ro + $rva - $s.va) } }
    return -1
}
function Va($o) {
    foreach ($s in $script:secs) { if ($o -ge $s.ro -and $o -lt $s.ro + $s.rs) { return [uint32]($script:base + $s.va + $o - $s.ro) } }
    return 0
}
function Hits($needle) {
    $at = 0
    while (($at = $script:t.IndexOf($needle, $at, [StringComparison]::Ordinal)) -ge 0) { $at; $at += 1 }
}

foreach ($file in Get-ChildItem -LiteralPath $Dir -File | Where-Object { $_.Extension -in '.dll', '.exe' } | Sort-Object Name) {
    ""
    "=== $($file.Name)  $($file.Length) bytes  version $($file.VersionInfo.FileVersion)"
    try { $script:b = [IO.File]::ReadAllBytes($file.FullName) } catch { "  unreadable: $($_.Exception.Message)"; continue }
    $script:t = $latin.GetString($b)
    if ($b.Length -lt 512 -or (U16 0) -ne 0x5a4d) { "  not a PE file"; continue }
    $pe = U32 0x3c; $opt = $pe + 24
    if ((U16 $opt) -ne 0x10b) { "  not 32-bit"; continue }
    $script:base = U32 ($opt + 28)
    $script:secs = for ($i = 0; $i -lt (U16 ($pe + 6)); $i++) {
        $h = $opt + (U16 ($pe + 20)) + 40 * $i
        [pscustomobject]@{ vs = U32 ($h + 8); va = U32 ($h + 12); rs = U32 ($h + 16); ro = U32 ($h + 20) }
    }
    $iat = @{}
    $d = Off (U32 ($opt + 104))
    while ($d -ge 0 -and (U32 ($d + 12)) -ne 0) {
        $dll = CStr (Off (U32 ($d + 12))); $lookup = U32 $d; $first = U32 ($d + 16)
        if ($lookup -eq 0) { $lookup = $first }
        $funcs = @()
        for ($k = 0; ; $k++) {
            $e = U32 ((Off $lookup) + 4 * $k)
            if ($e -eq 0) { break }
            $n = if ($e -ge 2147483648) { "#$($e -band 0xffff)" } else { CStr ((Off $e) + 2) }
            $funcs += $n
            $iat[[uint32]($base + $first + 4 * $k)] = $n
        }
        if ($dll -match 'cud|nvcuda|nvapi|PhysX|Apex|Nx') { "  import $dll ($($funcs.Count)): $($funcs -join ' ')" } else { "  import $dll ($($funcs.Count))" }
        $d += 20
    }
    $delay = U32 ($opt + 96 + 8 * 13)
    if ($delay -ne 0) {
        for ($d = Off $delay; $d -ge 0 -and (U32 ($d + 4)) -ne 0; $d += 32) {
            $r = U32 ($d + 4); if ($r -ge $base) { $r -= $base }
            "  delay import $(CStr (Off $r))"
        }
    }
    $loaders = $iat.Values | Where-Object { $_ -match 'LoadLibrary|GetSystemDirectory|GetModuleHandle|SetDllDirectory|AddDllDirectory|WinVerifyTrust' } | Sort-Object -Unique
    if ($loaders) { "  loader calls imported: $($loaders -join ' ')" }
    foreach ($n in $names) {
        $a = @(Hits $n).Count
        $w = @(Hits ([string]::Join([string][char]0, $n.ToCharArray()))).Count
        if ($a + $w) { "  string '$n': $a ascii, $w utf-16" }
    }
    foreach ($dllName in 'nvcuda.dll', 'nvapi.dll', 'PhysXCore.dll', 'PhysXDevice.dll', 'cudart32_41_22.dll', 'cudart32_30_9.dll', 'cudart32_65.dll', 'cudart.dll', 'PhysXUpdateLoader.dll') {
        foreach ($o in @(Hits ($dllName + [char]0))) {
            if ($o -gt 0 -and $b[$o - 1] -ne 0) { continue }   # the tail of a longer string
            $va = Va $o
            if ($va -eq 0) { continue }
            $ptr = $latin.GetString([BitConverter]::GetBytes([uint32]$va))
            foreach ($r in @(Hits $ptr)) {
                # the first call after the instruction that names the string
                $what = 'no call within 40 bytes'
                for ($p = $r + 4; $p -lt $r + 44 -and $p + 6 -lt $b.Length; $p++) {
                    if ($b[$p] -eq 0xff -and $b[$p + 1] -eq 0x15 -and $iat.ContainsKey((U32 ($p + 2)))) { $what = $iat[(U32 ($p + 2))]; break }
                    if ($b[$p] -eq 0xe8) { $what = 'a function of its own (helper)'; break }
                }
                "  '$dllName' named in code or data at file offset $r -> $what"
            }
        }
    }
    $ptxText = @(Hits '.address_size').Count
    $elf = @(Hits ([string][char]0x7f + 'ELF')).Count
    $old = @(Hits ($latin.GetString([byte[]](0x01, 0x5a, 0xe5, 0x1e)))).Count
    $kinds = @{}
    $containers = 0
    foreach ($o in @(Hits ($latin.GetString([byte[]](0x50, 0xed, 0x55, 0xba))))) {
        if ($o + 16 -gt $b.Length -or (U16 ($o + 6)) -ne 16) { continue }
        $containers++
        $p = $o + 16; $end = $p + [BitConverter]::ToUInt64($b, $o + 8)
        while ($p + 64 -le $end -and $end -le $b.Length) {
            $head = U32 ($p + 4); $size = U32 ($p + 8)
            if ($head -lt 32) { break }
            $key = "$(if ((U16 $p) -eq 1) { 'PTX' } elseif ((U16 $p) -eq 2) { 'cubin' } else { "kind$(U16 $p)" }) sm_$(U32 ($p + 28))"
            $kinds[$key] = 1 + $kinds[$key]
            $p += $head + $size
        }
    }
    if ($containers + $ptxText + $old) {
        "  GPU code: $containers fatbin containers [$(($kinds.Keys | Sort-Object | ForEach-Object { "$_ x$($kinds[$_])" }) -join ', ')]; plain-text PTX modules $ptxText; old-style fatbin magic $old; ELF images $elf"
    }
    foreach ($id in $ids) {
        $bin = $latin.GetString(([Guid]$id).ToByteArray())
        if (@(Hits $bin).Count -or @(Hits $id).Count -or @(Hits ($id.ToUpper())).Count) { "  PhysX runtime id $id" }
    }
}
""
"=== system"
foreach ($p in "$env:SystemRoot\SysWOW64\nvcuda.dll", "$env:SystemRoot\SysWOW64\nvapi.dll", "${env:ProgramFiles(x86)}\NVIDIA Corporation\PhysX") {
    "  $p exists: $(Test-Path $p)"
}
