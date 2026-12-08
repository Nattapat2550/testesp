(() => {
  const isDashboard = window.location.pathname.endsWith("/dashboard.html");
  const text = id => document.getElementById(id).textContent;
  const timestamp = Math.floor(Date.now() / 1000);
  const readings = {
    dist: null, temp: null, ldr: { raw: null, pct: null },
    hw: { a0: null, pct: null, d0: null }, mpu: { ok: false },
  };
  const payloads = new Map([
    ["/telemetry/latest/robot_main.json", {
      node_id: "robot_main", ts: timestamp, seq: 14, ultrasonic_cm: 19.5, temp_c: 24, ldr_raw: 2000,
      hw485_d0: 0, robot_source_id: "node_chassis", robot_seq: 118, robot_link_ok: true,
    }],
    ["/commands/last_ack.json", {
      action: "capture", status: "rejected", reason: "camera upload not confirmed", ts: timestamp,
    }],
    ["/status/gateway.json", null],
    ["/camera/latest.json", null],
    ["/vision/result.json", null],
    ["/vision/annotated.json", null],
    ["/telemetry/logs/robot_main.json", {}],
  ]);
  let capture;

  function check(condition, message) {
    if (!condition) throw new Error(message);
  }

  function jsonResponse(payload) {
    return { ok: true, json: async () => payload };
  }

  async function dashboardFetch(address, options) {
    const url = new URL(address);
    if (url.hostname === "identitytoolkit.googleapis.com") {
      return jsonResponse({ idToken: "fixture-token", expiresIn: 3600, refreshToken: "fixture-refresh" });
    }
    const base = "https://fixture.invalid/robot/db";
    check(address.startsWith(base + "/"), "Firebase URL must retain its internal path");
    check(url.searchParams.get("auth") === "fixture-token", "Firebase request needs the session token");
    const endpoint = url.pathname.slice("/robot/db".length);
    if (options?.method === "POST" && endpoint === "/commands/pending.json") {
      capture = JSON.parse(options.body);
      return jsonResponse({ name: "fixture-capture" });
    }
    check(payloads.has(endpoint), "Unexpected Firebase GET " + endpoint);
    return jsonResponse(payloads.get(endpoint));
  }

  async function boardFetch(address) {
    if (address === "/api/sensors") return jsonResponse(readings);
    if (address === "/api/state") return jsonResponse({ servos: [] });
    if (address === "/api/speed") return { text: async () => "180" };
    throw new Error("Unexpected board request " + address);
  }

  async function checkDashboard() {
    await window.signIn("fixture@example.invalid", "");
    await window.tick();
    const telemetry = Array.from(document.querySelectorAll("#nodes span"), node => node.textContent);
    for (const value of ["robot_main", "19.5 cm", "node_chassis", "0", "#14"]) {
      check(telemetry.includes(value), "Dashboard telemetry is missing " + value);
    }
    check(!telemetry.includes("hw485_a0"), "Dashboard added an unexpected raw analog metric");
    check(text("ack").includes("rejected"), "Dashboard is missing the rejection status");
    check(text("ack").includes("camera upload not confirmed"), "Dashboard is missing the rejection reason");
    await window.sendCapture();
    check(capture?.action === "capture", "Dashboard did not send the capture command");
  }

  async function checkBoard() {
    await window.pollS();
    for (const id of ["s_dist", "s_temp", "s_ldr", "s_a0", "s_d0"]) {
      check(text(id) === "—", "Expected an unavailable reading for " + id);
    }
    readings.hw.d0 = 0;
    await window.pollS();
    check(text("s_d0") === "LOW", "Digital zero must display as LOW");
    check(text("s_a0") === "—", "Analog microphone data must remain unavailable");
  }

  window.fetch = isDashboard ? dashboardFetch : boardFetch;
  document.addEventListener("DOMContentLoaded", async () => {
    try {
      await (isDashboard ? checkDashboard() : checkBoard());
      document.body.dataset.consumerTest = "passed";
    } catch (error) {
      console.error(error);
      document.body.dataset.consumerTest = "failed";
    }
  }, { once: true });
})();
