#!/usr/bin/env node
// Checks tools/frame-viewer/index.html against real captures, without a browser:
//   node tools/frame-viewer/test.js <user>/captures/frame-*/frame.json ...
// Runs the viewer's model script (id "model") on each frame.json and checks the trees, the
// cross references between the PS4 and renderer sides, and the summary's pass arithmetic. The
// UI script is only parsed (it needs a DOM).
"use strict";
const fs = require("fs");
const path = require("path");
const vm = require("vm");

const html = fs.readFileSync(path.join(__dirname, "index.html"), "utf8");
const scripts = [...html.matchAll(/<script([^>]*)>([\s\S]*?)<\/script>/g)];
const modelScript = scripts.find((m) => /id="model"/.test(m[1]));
if (!modelScript) throw new Error("no model script in index.html");
const sandbox = { module: { exports: null }, console };
vm.runInNewContext(modelScript[2], sandbox);
const FrameModel = sandbox.module.exports;
for (const m of scripts) {
  if (m !== modelScript) new vm.Script(m[2]); // syntax only
}

let failures = 0;
function check(ok, what) {
  if (!ok) failures++;
  console.log(`${ok ? "ok  " : "FAIL"} ${what}`);
}

const DRAW_OPS = new Set(["DrawIndex2", "DrawIndexOffset2", "DrawIndexAuto", "DrawIndirect", "DrawIndirectMulti",
  "DrawIndexIndirect", "DrawIndexIndirectMulti", "DrawIndexIndirectCountMulti"]);
const DISPATCH_OPS = new Set(["DispatchDirect", "DispatchIndirect"]);

for (const file of process.argv.slice(2)) {
  console.log(`\n${file}`);
  const t0 = Date.now();
  const json = JSON.parse(fs.readFileSync(file, "utf8"));
  const t1 = Date.now();
  const model = FrameModel.build(json);
  const t2 = Date.now();
  const s = json.summary;
  console.log(`  ${json.events.length} events, parse ${t1 - t0} ms, model ${t2 - t1} ms`);

  // Ids: unique and in order.
  let ordered = true;
  for (let i = 1; i < json.events.length; i++) ordered = ordered && json.events[i].id > json.events[i - 1].id;
  check(ordered && model.byId.size === json.events.length, "ids unique and increasing");

  // Trees: fully expanded, every event exactly once, in its grouping.
  const all = (g) => {
    const t = g === "ps4" ? model.ps4 : model.rend;
    return FrameModel.flatten(model, g, new Set(t.children.keys()), null);
  };
  const ps4Rows = all("ps4"), rRows = all("renderer");
  const seen = new Map();
  for (const r of ps4Rows.concat(rRows)) seen.set(r.id, (seen.get(r.id) || 0) + 1);
  check([...seen.values()].every((n) => n === 1) && seen.size === json.events.length,
    `every event in exactly one tree (${ps4Rows.length} PS4 rows + ${rRows.length} renderer rows)`);
  check(ps4Rows.every((r) => FrameModel.isPs4(model.byId.get(r.id))), "PS4 tree holds only submissions, buffers and packets");
  // Execution order inside each tree: a node's descendants follow it.
  let treeOrder = true;
  for (const rows of [ps4Rows, rRows]) {
    const stack = [];
    for (const r of rows) {
      stack.length = r.depth;
      if (stack.length && model.byId.get(r.id).id < stack[stack.length - 1]) treeOrder = false;
      stack.push(r.id);
    }
  }
  check(treeOrder, "children come after their parent (execution order)");
  // Collapsed: only roots.
  const collapsed = FrameModel.flatten(model, "ps4", new Set(), null);
  check(collapsed.length === model.ps4.roots.length, `collapsed PS4 tree shows the ${model.ps4.roots.length} roots`);

  // Packets and summary.
  const packets = json.events.filter((e) => e.kind === "packet");
  check(packets.length === s.packets, `packets: ${packets.length} = summary ${s.packets}`);
  const byOp = {};
  for (const p of packets) byOp[p.op] = (byOp[p.op] || 0) + 1;
  check(Object.entries(s.packets_by_opcode).every(([k, v]) => byOp[k] === v), "packets by opcode match the summary");

  // Cross references both ways.
  let causesOk = true, producedOk = true, nCaused = 0;
  for (const e of json.events) {
    if (e.cause != null) {
      nCaused++;
      const c = model.byId.get(e.cause);
      if (!c || (c.kind !== "packet" && c.kind !== "command") || !(c.produced || []).includes(e.id)) causesOk = false;
    }
    if (e.produced) for (const id of e.produced) if (model.byId.get(id).cause !== e.id) producedOk = false;
  }
  check(causesOk, `every cause (${nCaused}) is a packet or command listing the event among those it produced`);
  check(producedOk, "every produced event names its packet as cause");

  // Draws and dispatches per packet type, both sides, through the cause links.
  const renderer = {};
  for (const e of json.events) {
    if (e.kind !== "draw" && e.kind !== "draw_dropped" && e.kind !== "dispatch") continue;
    const c = model.byId.get(e.cause);
    const op = c && c.kind === "packet" ? c.op : "(none)";
    renderer[op] = (renderer[op] || 0) + 1;
  }
  for (const op of [...DRAW_OPS, ...DISPATCH_OPS]) {
    const nPackets = byOp[op] || 0, nEvents = renderer[op] || 0;
    if (nPackets || nEvents) check(nPackets === nEvents, `${op}: ${nPackets} packets, ${nEvents} draw/dispatch/dropped events`);
  }
  check(!renderer["(none)"], "every draw, dispatch and dropped draw has a packet as cause");
  const perPacket = packets.filter((p) => DRAW_OPS.has(p.op)).every((p) =>
    (p.produced || []).filter((id) => ["draw", "draw_dropped"].includes(model.byId.get(id).kind)).length === 1);
  check(perPacket, "each draw packet produced exactly one draw (or a dropped-draw record)");
  const draws = json.events.filter((e) => e.kind === "draw");
  check(draws.length === s.draws, `draws: ${draws.length} = summary ${s.draws}`);

  // Passes: count, draws inside, traffic arithmetic against the C++ summary.
  check(model.passes.length === s.render_passes, `render passes: ${model.passes.length} = summary ${s.render_passes}`);
  const drawsInPasses = model.passes.reduce((n, p) => n + p.draws, 0);
  const drawsWithPass = draws.filter((d) => d.pass != null).length;
  check(drawsInPasses === drawsWithPass, `draws counted in passes ${drawsInPasses} = draws with a pass ${drawsWithPass}`);
  let mpL = 0, mpS = 0, bL = 0, bS = 0;
  for (const p of model.passes) {
    const t = model.passInfo.get(p.id).traffic;
    mpL += t.mpLoaded; mpS += t.mpStored; bL += t.bytesLoaded; bS += t.bytesStored;
  }
  check(Math.abs(mpL - s.attachment_megapixels_loaded) < 0.01 && Math.abs(mpS - s.attachment_megapixels_stored) < 0.01,
    `megapixels loaded/stored ${mpL.toFixed(3)}/${mpS.toFixed(3)} = summary ${s.attachment_megapixels_loaded}/${s.attachment_megapixels_stored}`);
  const rel = (a, b) => Math.abs(a - b) / Math.max(1, b);
  check(rel(bL, s.attachment_bytes_loaded_estimate) < 0.02 && rel(bS, s.attachment_bytes_stored_estimate) < 0.02,
    `bytes loaded/stored ${(bL / 1e9).toFixed(3)}/${(bS / 1e9).toFixed(3)} GB vs summary ${(s.attachment_bytes_loaded_estimate / 1e9).toFixed(3)}/${(s.attachment_bytes_stored_estimate / 1e9).toFixed(3)} GB (viewer parses formats itself)`);
  const ends = model.passes.filter((p) => p.pass_end != null).length;
  const endsTotal = Object.values(s.pass_ends_by_reason).reduce((a, b) => a + b, 0);
  check(ends <= endsTotal, `passes with an end ${ends} (pass ends in summary ${endsTotal}, incl. passes begun before the capture)`);

  // Labels and search on everything.
  let labelsOk = true;
  for (const e of json.events) {
    const l = FrameModel.label(model, e);
    if (typeof l.text !== "string" || !Array.isArray(l.badges)) labelsOk = false;
  }
  check(labelsOk, "every event has a label");
  const t3 = Date.now();
  const hits = FrameModel.search(model, "DrawIndex2");
  const t4 = Date.now();
  check(hits && hits.size >= (byOp.DrawIndex2 || 0), `search "DrawIndex2": ${hits ? hits.size : 0} hits in ${t4 - t3} ms (first search builds the text cache)`);
  const p0 = model.passes[0];
  if (p0) {
    const addr = (p0.attachments.find((a) => a.addr) || {}).addr;
    if (addr) {
      const h = FrameModel.search(model, addr);
      check(h.size > 0 && h.has(p0.id), `search by the first pass's attachment address ${addr}: ${h.size} hits`);
      const rows = FrameModel.flatten(model, "renderer", new Set(), new Set([...h].filter((id) => !FrameModel.isPs4(model.byId.get(id)))));
      check(rows.length > 0 && rows.every((r) => r.open), `filtered renderer tree: ${rows.length} rows, expanded`);
    }
  }
  check(FrameModel.search(model, "id:1").size === 1, "search id:1");
  console.log(`  passes ${model.passes.length}, ${mpL.toFixed(1)} MP loaded, ${mpS.toFixed(1)} MP stored`);
}
console.log(failures ? `\n${failures} check(s) failed` : "\nall checks passed");
process.exit(failures ? 1 : 0);
