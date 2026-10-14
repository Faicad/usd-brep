// Drive the WeChat devtools simulator via miniprogram-automator to reproduce
// the white-screen error locally.
const automator = require("miniprogram-automator");
const cli = "C:\\Program Files (x86)\\Tencent\\微信web开发者工具\\cli.bat";
const project = "C:\\git\\new\\usd-brep\\wechat-demo";

(async () => {
  console.log("launching devtools automator...");
  const mini = await automator.launch({
    cliPath: cli,
    projectPath: project,
    port: 9420,
  });
  console.log("launched.");

  mini.on("console", (msg) => {
    console.log("[console." + msg.type + "]", (msg.args || []).map((a) => (typeof a === "string" ? a : JSON.stringify(a))).join(" ").slice(0, 500));
  });
  mini.on("exception", (err) => {
    console.log("[exception]", err && err.message, "\n", err && err.stack ? String(err.stack).slice(0, 800) : "");
  });

  const page = await mini.currentPage();
  console.log("currentPage path:", page && page.path);
  const sys = await mini.systemInfo();
  console.log("SDKVersion:", sys.SDKVersion, "platform:", sys.platform);

  // Try tapping the button if the page rendered
  try {
    const btn = await page.$("button");
    console.log("button found:", !!btn);
    if (btn) {
      await btn.tap();
      await new Promise((r) => setTimeout(r, 12000));
      const data = await page.data();
      console.log("page data lines:", JSON.stringify(data.lines, null, 1).slice(0, 1200));
    }
  } catch (e) {
    console.log("tap failed:", e.message);
  }

  await mini.close();
  process.exit(0);
})().catch((e) => {
  console.error("AUTOMATOR FAIL:", e.message);
  process.exit(1);
});
