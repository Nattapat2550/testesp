import assert from "node:assert/strict";
import { once } from "node:events";
import { readFile } from "node:fs/promises";
import { createServer } from "node:http";
import test from "node:test";
import { chromium } from "playwright-core";

const root = new URL("../../", import.meta.url);
const configuration = { apiKey: "fixture-key", databaseUrl: "https://database.example.invalid/" };
const sensorBody = {
  dist: null, temp: null, ldr: { raw: null, pct: null },
  hw: { a0: null, pct: null, d0: null }, mpu: { ok: false },
};
const headers = {
  "access-control-allow-origin": "*",
  "access-control-allow-methods": "GET, POST, OPTIONS",
  "access-control-allow-headers": "content-type",
};

async function fixtureServer() {
  const [dashboard, control, firebaseClient, robotHeader] = await Promise.all(
    ["docs/dashboard.html", "docs/index.html", "docs/firebase-browser.js", "arduino/sensor_node/control_page.h"]
      .map(path => readFile(new URL(path, root), "utf8")),
  );
  const robot = robotHeader.match(/R"rawliteral\(([\s\S]*)\)rawliteral";/)[1];
  const staticFiles = new Map([
    ["/", ["text/html", dashboard]],
    ["/control", ["text/html", control]],
    ["/robot", ["text/html", robot]],
    ["/firebase-browser.js", ["text/javascript", firebaseClient]],
    ["/firebase-config.json", ["application/json", JSON.stringify(configuration)]],
  ]);
  const server = createServer((request, response) => {
    const path = new URL(request.url, "http://127.0.0.1").pathname;
    if (path === "/api/sensors") {
      response.setHeader("content-type", "application/json");
      response.end(JSON.stringify(sensorBody));
      return;
    }
    if (!staticFiles.has(path)) {
      response.writeHead(404).end();
      return;
    }
    const [type, contents] = staticFiles.get(path);
    response.writeHead(200, { "content-type": type + "; charset=utf-8" }).end(contents);
  }).listen(0, "127.0.0.1");
  await once(server, "listening");
  return server;
}

async function mockFirebase(context) {
  const now = Math.floor(Date.now() / 1000);
  const replies = {
    "/telemetry/latest/robot_main.json": {
      node_id: "robot_main", ts: now, seq: 14, ultrasonic_cm: 19.5, temp_c: 24, ldr_raw: 2000,
      hw485_d0: 0, robot_source_id: "node_chassis", robot_seq: 118, robot_link_ok: true,
    },
    "/commands/last_ack.json": { action: "capture", status: "rejected", reason: "camera upload not confirmed", ts: now },
  };
  const attempts = { refresh: 0, unauthorized: 0, commands: [] };
  let cameraTimestamp = now;
  await context.route("**/*", async route => {
    const request = route.request();
    const url = new URL(request.url());
    if (url.hostname === "127.0.0.1") return route.continue();
    if (request.method() === "OPTIONS") return route.fulfill({ status: 204, headers });
    if (url.hostname === "identitytoolkit.googleapis.com") {
      return route.fulfill({ headers, json: { idToken: "fixture-expired", refreshToken: "fixture-refresh", expiresIn: "3600" } });
    }
    if (url.hostname === "securetoken.googleapis.com") {
      attempts.refresh++;
      return route.fulfill({ headers, json: { id_token: "fixture-fresh", refresh_token: "fixture-refresh", expires_in: "3600" } });
    }
    if (url.hostname !== "database.example.invalid") return route.abort();
    if (url.searchParams.get("auth") !== "fixture-fresh") {
      attempts.unauthorized++;
      return route.fulfill({ status: 401, headers, json: { error: "expired" } });
    }
    if (request.method() === "POST" && url.pathname === "/commands/pending.json") {
      const command = request.postDataJSON();
      attempts.commands.push(command);
      if (command.action === "capture") cameraTimestamp++;
      return route.fulfill({ headers, json: { name: "fixture-command" } });
    }
    if (url.pathname === "/camera/latest/ts.json") return route.fulfill({ headers, json: cameraTimestamp });
    if (url.pathname === "/camera/latest.json") return route.fulfill({ headers, json: { ts: cameraTimestamp } });
    return route.fulfill({ headers, json: replies[url.pathname] ?? null });
  });
  return attempts;
}

test("dashboard, voice control and robot render their real pages against fixtures", { timeout: 30000 }, async () => {
  const server = await fixtureServer();
  let browserServer;
  try {
    browserServer = await chromium.launchServer({ channel: process.env.BROWSER_CHANNEL || "chrome", host: "127.0.0.1" });
    const browser = await chromium.connect(browserServer.wsEndpoint());
    const context = await browser.newContext();
    context.setDefaultTimeout(5000);
    const attempts = await mockFirebase(context);
    const base = "http://127.0.0.1:" + server.address().port;
    const dashboard = await context.newPage();
    await dashboard.goto(base);
    await dashboard.locator("#email").fill("fixture@example.invalid");
    await dashboard.locator("#pass").fill("fixture-input");
    await dashboard.locator("#loginBtn").click();
    await dashboard.locator("#nodes").getByText("robot_main", { exact: true }).waitFor();
    const telemetry = await dashboard.locator("#nodes").innerText();
    for (const value of ["robot_main", "19.5 cm", "node_chassis", "0", "#14"]) assert(telemetry.includes(value));
    assert(!telemetry.includes("hw485_a0"));
    await dashboard.locator("#ack").getByText("rejected", { exact: true }).waitFor();
    assert((await dashboard.locator("#ack").innerText()).includes("camera upload not confirmed"));
    assert(attempts.unauthorized > 0);
    assert.equal(attempts.refresh, 1);

    const control = await context.newPage();
    await control.addInitScript(() => {
      globalThis.SpeechRecognition = class {
        start() {
          queueMicrotask(() => {
            this.onstart?.();
            const result = [{ transcript: "เดินหน้า ขึ้น" }];
            result.isFinal = true;
            this.onresult?.({ resultIndex: 0, results: [result] });
          });
        }
        stop() { queueMicrotask(() => this.onend?.()); }
        abort() { this.stop(); }
      };
    });
    await control.goto(base + "/control");
    await control.locator("#mic").click();
    await control.getByText(/ส่งสำเร็จ 2 คำสั่ง/).first().waitFor();
    assert.deepEqual(attempts.commands.map(command => command.action), ["forward", "arm_up"]);
    assert(attempts.commands.every(command => command.source === "voice"));

    await dashboard.locator("#autoBtn").click();
    await dashboard.locator("#autoBtn").getByText(/หยุด \(\d+ ภาพ/).waitFor();
    assert(attempts.commands.some(command => command.action === "capture" && command.text === "dashboard_auto"));
    await dashboard.locator("#autoBtn").click();
    assert(await dashboard.locator("#snapBtn").isEnabled());

    const robot = await context.newPage();
    await robot.goto(base + "/robot");
    await robot.locator("#s_ldr").getByText("—", { exact: true }).waitFor();
    for (const id of ["s_dist", "s_temp", "s_ldr", "s_a0", "s_d0"]) {
      assert.equal(await robot.locator("#" + id).innerText(), "—");
    }
    sensorBody.hw.d0 = 0;
    await robot.getByText("LOW", { exact: true }).waitFor();
    assert.equal(await robot.locator("#s_d0").innerText(), "LOW");
    assert.equal(await robot.locator("#s_a0").innerText(), "—");
  } finally {
    try {
      // The fixture pages keep polling. Stop the browser process owned by this test.
      if (browserServer) await browserServer.kill();
    } finally {
      await new Promise((resolve, reject) => {
        server.close(error => error ? reject(error) : resolve());
        server.closeAllConnections();
      });
    }
  }
});
