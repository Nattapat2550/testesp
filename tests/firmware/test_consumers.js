const assert = require("node:assert/strict");
const { spawnSync } = require("node:child_process");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { pathToFileURL } = require("node:url");

const ROOT = path.resolve(__dirname, "../..");
const BROWSERS = {
  win32: [
    String.raw`C:\Program Files\Google\Chrome\Application\chrome.exe`,
    String.raw`C:\Program Files (x86)\Google\Chrome\Application\chrome.exe`,
    String.raw`C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe`,
  ],
  darwin: [
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    "/Applications/Chromium.app/Contents/MacOS/Chromium",
    "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
  ],
  linux: ["/usr/bin/google-chrome", "/usr/bin/chromium", "/usr/bin/chromium-browser", "/usr/bin/microsoft-edge"],
};

const browser = (BROWSERS[process.platform] ?? []).find(executable => fs.existsSync(executable));
assert(browser, "Install Google Chrome, Chromium, or Microsoft Edge to run the web consumer tests.");

const PREPARE_PAGE = [
  '<meta http-equiv="Content-Security-Policy" content="default-src \'none\'; script-src file: \'unsafe-inline\'; style-src \'unsafe-inline\'; img-src data:">',
  '<script src="consumer_fixture.js"></script>',
].join("\n");

function checkPage(directory, name, html) {
  assert(html.includes("<head>"), "Expected an HTML page with a head");
  const file = path.join(directory, name);
  fs.writeFileSync(file, html.replace("<head>", "<head>\n" + PREPARE_PAGE), "utf8");
  const result = spawnSync(browser, [
    "--headless",
    "--disable-background-networking",
    "--disable-gpu",
    "--enable-logging=stderr",
    "--no-first-run",
    "--user-data-dir=" + path.join(directory, "profile"),
    "--dump-dom",
    pathToFileURL(file).href,
  ], { encoding: "utf8", timeout: 20_000, windowsHide: true });
  if (result.error) throw result.error;
  assert.equal(result.status, 0, result.stderr);
  assert.match(result.stdout, /data-consumer-test="passed"/, name + " failed:\n" + result.stderr);
}

const tempRoot = fs.realpathSync(os.tmpdir());
const directory = fs.mkdtempSync(path.join(tempRoot, "testesp-consumers-"));
try {
  fs.copyFileSync(path.join(__dirname, "consumer_fixture.js"), path.join(directory, "consumer_fixture.js"));
  const dashboard = fs.readFileSync(path.join(ROOT, "docs/dashboard.html"), "utf8")
    .replace("__DB_URL__", "  https://fixture.invalid/robot/db///  ");
  checkPage(directory, "dashboard.html", dashboard);

  const header = fs.readFileSync(path.join(ROOT, "arduino/sensor_node/control_page.h"), "utf8");
  const start = header.indexOf('R"rawliteral(');
  const end = header.lastIndexOf(')rawliteral"');
  assert(start >= 0 && end > start, "Expected the robot control page as a C++ raw string");
  checkPage(directory, "sensor_node.html", header.slice(start + 'R"rawliteral('.length, end));
  console.log("Passed cloud dashboard and robot local web compatibility tests.");
} finally {
  assert.equal(path.dirname(fs.realpathSync(directory)), tempRoot);
  fs.rmSync(directory, { recursive: true, force: true, maxRetries: 5 });
}
