// Read the devtools console buffer (device debug session) filtered for errors.
const { execFileSync } = require("child_process");
const wechatide = "C:\\Program Files (x86)\\Tencent\\微信web开发者工具\\wechatide.cmd";
const project = "C:\\git\\new\\usd-brep\\wechat-demo";
const grep = process.argv[2] || "grep -iE 'error|not found|fail|Component'";
const cmdLine = `""${wechatide}" -c AtomCode get_simulator_console --project "${project}" --command "${grep}""`;
const out = execFileSync("cmd.exe", ["/d", "/s", "/c", cmdLine], {
  encoding: "utf8",
  timeout: 60000,
});
console.log(out);
