// Connect to an already-running devtools automation port and inspect the page.
const automator = require("miniprogram-automator");

(async () => {
  const mini = await automator.connect({ wsEndpoint: "ws://localhost:9420" });
  console.log("connected.");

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
  process.exit(0);
})().catch((e) => {
  console.error("CONNECT FAIL:", e.message);
  process.exit(1);
});
