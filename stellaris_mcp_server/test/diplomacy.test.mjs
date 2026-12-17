import assert from "node:assert/strict";
import test from "node:test";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { InMemoryTransport } from "@modelcontextprotocol/sdk/inMemory.js";
import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { registerDiplomacyTools } from "../dist/diplomacy.js";
import { registerAttentionTools, withAttentionNotes } from "../dist/attention.js";

// Exercise the real MCP schema, serialization and handlers. Only the game pipe is simulated.
async function session(t, request, notes = false) {
  const client = new Client({ name: "test", version: "1" });
  const server = new McpServer({ name: "bridge", version: "1" });
  const pipe = { request };
  if (notes) withAttentionNotes(server, pipe);
  registerDiplomacyTools(server, pipe);
  registerAttentionTools(server, pipe);
  const [a, b] = InMemoryTransport.createLinkedPair();
  await server.connect(b);
  await client.connect(a);
  t.after(async () => { await client.close(); await server.close(); });
  return (method, args = {}) => client.callTool({ name: "stellaris_" + method, arguments: args });
}

const reply = { offer_id: "18446744069414584320", sender_id: 0, kind: "vote",
  action: "action_invite_to_federation", accept: false };
const mutations = {
  respond_to_diplomacy: reply,
  declare_war: { country_id: 16777219, war_goal: "wg_humiliation" },
  set_defender_war_goal: { war_id: 0, war_goal: "wg_humiliation" },
  offer_peace: { war_id: 0, outcome: "status_quo" },
  offer_trade: { country_id: 0, receive: { resources: { energy: 10 } }, give: { monthly: { minerals: 2 } } },
  propose_federation: { mode: "form", name: "Union", federation_type: "default_federation", country_id: 0 },
  propose_subject_agreement: { action: "action_negotiate_existing_agreement", country_id: 0,
    terms: { subject_diplomacy: "subject_can_do_diplomacy" }, contributions: { resource_subsidies_basic: -15 } },
};

test("all seven writes preview by default and keep full references and offer IDs", async t => {
  const calls = [];
  const call = await session(t, async (method, args) => {
    calls.push([method, args]);
    return { valid: true, posted: !args.preview };
  });
  for (const [method, args] of Object.entries(mutations)) {
    for (const preview of [true, false]) {
      const r = await call(method, preview ? args : { ...args, preview });
      assert.deepEqual(JSON.parse(r.content[0].text), { valid: true, posted: !preview });
      assert.deepEqual(calls.pop(), [method, { ...args, preview }]);
    }
  }
});

test("all reads, including war zero and filtered options, reach the bridge", async t => {
  const call = await session(t, async (method, args) => ({ method, args }));
  for (const [method, args] of [
    ["get_diplomatic_inbox", {}], ["get_wars", {}], ["get_relationships", {}],
    ["get_diplomatic_options", { group: "subject" }], ["get_war_goals", { war_id: 0 }],
    ["get_war_goals", { country_id: 0, include_unavailable: true }],
  ]) {
    assert.deepEqual(JSON.parse((await call(method, args)).content[0].text), { method, args });
  }
});

test("bad inputs cannot reach the game", async t => {
  let sent = 0;
  const call = await session(t, async () => { sent++; return {}; });
  for (const [method, args] of [
    ["get_war_goals", {}], ["get_war_goals", { country_id: 0, war_id: 0 }],
    ["respond_to_diplomacy", { ...reply, offer_id: Number(reply.offer_id) }],
    ["declare_war", { country_id: 0xffffffff, war_goal: "wg_humiliation" }],
    ["offer_peace", { war_id: 1, outcome: "oops" }],
    ["offer_trade", { country_id: 1, give: { resources: {} } }],
    ["offer_trade", { country_id: 1, give: { resources: { food: -10 } } }],
    ["offer_trade", { country_id: 1, give: { resources: { energy: 5 } }, years: 10 }],
    ["propose_federation", { mode: "form", country_id: 0 }],
    ["propose_federation", { mode: "law", law: "foo", country_id: 0 }],
    ["propose_subject_agreement", { action: "action_demand_subjugation", country_id: 0 }],
    ["propose_subject_agreement", { ...mutations.propose_subject_agreement, contributions: { food: 16 } }],
  ]) {
    const r = await call(method, args);
    assert.equal(r.isError, true, JSON.stringify(args));
  }
  assert.equal(sent, 0);
});

test("the caller can tell an unavailable preview from a failed submission", async t => {
  const call = await session(t, async (_, args) => args.preview
    ? { valid: false, posted: false, reason: "cooldown" }
    : { error: "cooldown", posted: false });
  const args = { mode: "law", law: "allow_subjects_to_join_yes" };
  const preview = await call("propose_federation", args);
  assert.ok(!preview.isError);
  assert.equal(JSON.parse(preview.content[0].text).valid, false);
  assert.equal((await call("propose_federation", { ...args, preview: false })).isError, true);
});

test("attention flags pending decisions without repeating the inbox", async t => {
  const call = await session(t, async method => {
    if (method === "get_screen") return { screen: "in_game" };
    if (method === "get_attention") return { pending_diplomacy: [reply], pending_events: [] };
    return {};
  }, true);
  assert.match((await call("get_wars")).content[1].text, /get_diplomatic_inbox/);
  assert.equal((await call("get_diplomatic_inbox")).content.length, 1);
});

test("an unanswered defensive goal stops time even with an empty inbox", async t => {
  const call = await session(t, async method => method === "get_screen" ? { screen: "in_game" }
    : { paused: true, pending_war_goals: [0], pending_diplomacy: [] });
  const r = JSON.parse((await call("run_until", { days: 1 })).content[0].text);
  assert.equal(r.stopped_because, "pending_diplomacy");
  assert.deepEqual(r.pending_war_goals, [0]);
});

for (const reason of ["pending_diplomacy", "diplomacy", "date"]) {
  test("run_until stops for " + reason, async t => {
    let reads = 0;
    const pauses = [];
    const call = await session(t, async (method, args) => {
      if (method === "get_screen") return { screen: "in_game" };
      if (method === "set_paused") {
        pauses.push(args.paused);
        return { success: true };
      }
      assert.equal(method, "get_attention");
      reads++;
      return { date: reads === 1 ? "2200.01.01" : "2200.01.02", paused: pauses.at(-1) ?? false,
        pending_diplomacy: reason === "diplomacy" && reads === 1 ? [] : [reply] };
    });
    const r = await call("run_until", reason === "date" ? { days: 1, stop_for_diplomacy: false } : { days: 1 });
    const result = JSON.parse(r.content[0].text);
    assert.equal(result.stopped_because, reason);
    assert.equal(result.paused, true);
    assert.deepEqual(result.pending_diplomacy, [reply]);
    assert.deepEqual(pauses, reason === "pending_diplomacy" ? [true] : [false, true]);
  });
}
