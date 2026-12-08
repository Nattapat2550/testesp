const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");

function fragment(source, start, end) {
  const first = source.indexOf(start);
  const last = source.indexOf(end, first);
  assert(first >= 0 && last > first);
  return source.slice(first, last);
}

function element(tag, className = "", textContent = "") {
  return {
    tag, className, textContent, children: [], style: {},
    appendChild(child) { this.children.push(child); },
  };
}

function contents(node) {
  return [node.textContent, ...node.children.flatMap(contents)];
}

async function main() {
  const dashboard = fs.readFileSync("docs/dashboard.html", "utf8");
  const boardPage = fs.readFileSync("arduino/sensor_node/control_page.h", "utf8");
  const registry = {};
  const lookup = id => registry[id] ??= element("div");
  const cloud = vm.createContext({ $: lookup, el: element });
  vm.runInContext(fragment(dashboard, "const FIXED_METRICS", "function syncSelectors"), cloud);
  const now = Math.floor(Date.now() / 1000);
  cloud.renderNodes({
    robot_main: { node_id: "robot_main", ts: now, seq: 14, ultrasonic_cm: 19.5, temp_c: 24, ldr_raw: 2000,
                  hw485_d0: 0, robot_source_id: "node_chassis", robot_seq: 118, robot_link_ok: true },
  });
  const telemetry = contents(registry.nodes);
  for (const value of ["robot_main", "19.5 cm", "node_chassis", "0", "#14"]) assert(telemetry.includes(value));
  assert(!telemetry.includes("hw485_a0"));
  cloud.renderAck({ action: "capture", status: "rejected", reason: "camera upload not confirmed", ts: now });
  assert(contents(registry.ack).includes("rejected"));
  assert(contents(registry.ack).includes("camera upload not confirmed"));

  const body = { dist: null, temp: null, ldr: { raw: null, pct: null },
                 hw: { a0: null, pct: null, d0: null }, mpu: { ok: false } };
  const local = vm.createContext({
    document: { getElementById: lookup },
    fetch: async () => ({ json: async () => body }),
  });
  vm.runInContext(fragment(boardPage, "const $=id", "setInterval(pollS"), local);
  await local.pollS();
  for (const id of ["s_dist", "s_temp", "s_ldr", "s_a0", "s_d0"]) assert.equal(registry[id].textContent, "—");
  body.hw.d0 = 0;
  await local.pollS();
  assert.equal(registry.s_d0.textContent, "LOW");
  assert.equal(registry.s_a0.textContent, "—");
  console.log("Passed cloud dashboard and robot local web compatibility tests.");
}

main().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
