param($r,[string[]]$keys,$tag,[double]$gap=3)
Add-Type -AssemblyName System.Drawing
$b=New-Object Drawing.Bitmap 1920,1080; $g=[Drawing.Graphics]::FromImage($b); $n=0
foreach($k in $keys){ $o="$r\$tag$n.png"; if($k -eq '-'){ & "$PSScriptRoot\shot.ps1" -Run $r -Wait $gap -Out $o | Out-Null } else { & "$PSScriptRoot\shot.ps1" -Run $r -Press $k -Wait $gap -Out $o | Out-Null }
 $im=[Drawing.Image]::FromFile($o); $g.DrawImage($im,640*($n%3),360*[math]::Floor($n/3),640,360); $im.Dispose(); $n++ }
$b.Save("$r\sheet_$tag.png"); $g.Dispose()
