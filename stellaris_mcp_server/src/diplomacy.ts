import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { z } from "zod";
import { PipeClient } from "./pipe_client.js";

const ref = z.number().int().min(0).max(0xfffffffe);
const country = ref.describe("Full country_id from stellaris_get_contacts, including its generation.");
const key = z.string().min(1).max(256);
const name = z.string().trim().min(1).max(128);
const preview = z.boolean().default(true).describe(
  "Defaults to true for a dry run. Set false to submit, then check the resulting state. Posted proposals still need a reply.");
const amounts = z.record(key, z.number().int().min(1).max(1000000));
const basket = z.object({
  resources: amounts.optional().describe("One-time amounts by resource key"),
  monthly: amounts.optional().describe("Amounts per month by resource key"),
  sensor_link: z.boolean().optional(),
}).strict();

export function registerDiplomacyTools(server: McpServer, client: Pick<PipeClient, "request">) {
  const tool = (method: string, description: string, shape: z.ZodRawShape,
                validate?: (p: Record<string, any>) => string | undefined) => {
    server.tool("stellaris_" + method, description, shape, async (params: Record<string, any>) => {
      try {
        const error = validate?.(params);
        if (error) throw new Error(error);
        const result = await client.request(method, params);
        return {
          ...(result?.error != null ? { isError: true } : {}),
          content: [{ type: "text" as const, text: JSON.stringify(result) }],
        };
      } catch (e: any) {
        return { isError: true, content: [{ type: "text" as const, text: e.message }] };
      }
    });
  };

  tool("get_diplomatic_inbox",
    "Pending diplomatic offers and ballots for this player. Includes details and response checks. Trade give/receive and peace outcomes are from the sender's perspective.",
    {});
  tool("respond_to_diplomacy",
    "Accept or reject an offer, or vote yes/no. Copy offer_id, kind, sender_id and action from the current inbox. Rechecks the live offer before replying.",
    { offer_id: z.string().regex(/^[1-9][0-9]{0,19}$/), kind: z.enum(["proposal", "vote"]),
      sender_id: ref, action: key, accept: z.boolean(), preview });
  tool("get_wars",
    "Active player wars, both sides' participants, goals and exhaustion. The first country of each side leads it. A null defender_goal means no goal has been set.",
    {});
  tool("get_war_goals",
    "List engine-validated goals. Give country_id for an attack OR war_id to pick the defender's goal. Include unavailable goals for refusal reasons.",
    { country_id: country.optional(), war_id: ref.optional(), include_unavailable: z.boolean().optional() },
    p => (p.war_id == null) === (p.country_id == null) ? "Specify exactly one of country_id and war_id" : undefined);
  tool("declare_war",
    "Declare war with one war_goal from stellaris_get_war_goals. Check stellaris_get_wars after submitting.",
    { country_id: country, war_goal: key, preview });
  tool("set_defender_war_goal", "Choose a defensive goal for a player-led war with no defender goal.",
    { war_id: ref, war_goal: key, preview });
  tool("offer_peace",
    "As war leader, propose status quo, surrender your own side, or demand victory. Surrender can end the war immediately.",
    { war_id: ref, outcome: z.enum(["status_quo", "surrender", "enforce_demands"]), preview });
  tool("get_relationships", "Your federation, members, leader and current subject agreements with their terms.", {});
  tool("get_diplomatic_options",
    "Catalog of script keys for federation types and laws, agreement presets and terms, or tradable resources. Preview a specific choice to check availability.",
    { group: z.enum(["all", "federation", "subject", "trade"]).optional() });
  tool("offer_trade",
    "Propose a trade. Give is what you pay, receive is what the other side pays. Recurring deals and sensor links last 10–30 years (default 10). Omit years for a one-time transfer.",
    { country_id: country, give: basket.optional(), receive: basket.optional(),
      years: z.number().int().min(10).max(30).optional(), preview },
    p => {
      const sides = [p.give, p.receive];
      const recurring = sides.some(s => s?.sensor_link || Object.keys(s?.monthly ?? {}).length);
      if (!recurring && p.years != null) return "Only recurring trades have a duration";
      if (!recurring && !sides.some(s => Object.keys(s?.resources ?? {}).length))
        return "Specify what to give or receive";
    });
  tool("propose_federation",
    "Form a federation with an empire (country_id, federation_type, name), invite a member (country_id), or propose a law (law) or change_type (federation_type, name) in your own federation.",
    { mode: z.enum(["form", "invite", "law", "change_type"]), country_id: country.optional(),
      federation_type: key.optional(), name: name.optional(), law: key.optional(), preview },
    p => {
      const modes: Record<string, string[]> = { form: ["country_id", "federation_type", "name"],
        invite: ["country_id"], law: ["law"], change_type: ["federation_type", "name"] };
      const wanted = modes[p.mode];
      if (["country_id", "federation_type", "name", "law"].some(k => (p[k] != null) !== wanted.includes(k)))
        return p.mode + " requires exactly " + wanted.join(", ");
    });
  tool("propose_subject_agreement",
    "Offer to become an overlord or subject using a preset, or renegotiate your existing agreement. Unspecified terms come from the chosen preset or existing deal. Use get_diplomatic_options for term keys. Positive contributions mean subject taxes, negative mean subsidies.",
    { country_id: country, action: z.enum(["action_demand_subjugation", "action_ask_to_become_subjugated",
        "action_negotiate_existing_agreement"]), preset: key.optional(), terms: z.record(key, key).optional(),
      contributions: z.record(key, z.number().int().min(-75).max(75).multipleOf(15)).optional(), preview },
    p => !p.preset && p.action !== "action_negotiate_existing_agreement" ? "Choose a subject preset" : undefined);
}
