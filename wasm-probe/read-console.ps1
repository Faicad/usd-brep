# Re-trigger remote debug, wait, dump console + screenshot.
$wechatide = "C:\Program Files (x86)\Tencent\微信web开发者工具\wechatide.cmd"
$project = "C:\git\new\usd-brep\wechat-demo"

Write-Host "== re-trigger remote debug =="
& $wechatide -c AtomCode automation_viewport_action --project $project --action remote --auto

Write-Host "== wait =="
Start-Sleep -Seconds 30

Write-Host "== console full =="
& $wechatide -c AtomCode get_simulator_console --project $project --command "grep ."

Write-Host "== screenshot =="
& $wechatide -c AtomCode simulator_screenshot --project $project --path "C:\git\new\usd-brep\wechat-demo\device-screen.png"
