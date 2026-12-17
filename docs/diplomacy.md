# Diplomacy for Stellaris MCP

This fork adds five queries and seven actions for **Stellaris 4.6.2 on Windows x64**, single-player.
The native code checks the executable timestamp `0x6B12A621` and the SDK match before using the version-specific
layouts. Use the DLL and MCP server from the same build. Run on a backed-up campaign.

## Playing a turn

1. Read `stellaris_get_status`. Inspect `pending_diplomacy` and `pending_war_goals` before advancing time.
2. Get full country IDs from `stellaris_get_contacts`. Preserve the entire integer, including its high bits.
   Country, federation, agreement and war ID **0** are valid. Treat `offer_id` as an opaque decimal **string**.
3. Preview the intended action. The seven new actions default to `preview: true`. Check the parties and
   terms, then resend the arguments with `preview: false` only when ready. Older tools such as
   `stellaris_propose_diplomatic_action` submit directly.
4. Check the result. A preview returns `posted: false`. If `valid` is false, read `reason`.
   Invalid input, stale targets and refused submissions return MCP errors. A successful submission returns
   `posted: true`. The other empire may still refuse and federation members may need to vote.
   Refresh the relevant query before deciding what to do next. After a timeout, check state before retrying.
5. Use `stellaris_run_until` to advance. It stops for pending replies, votes and unchosen defensive goals by
   default. `stopped_because` is `pending_diplomacy` if already waiting or `diplomacy` if detected while running.
   Pass `stop_for_diplomacy: false` to defer these decisions for one call. Offers can expire.

## Tool reference

| MCP tool | Input and result |
| --- | --- |
| `stellaris_get_diplomatic_inbox` | Lists pending proposals and votes, the sender, intended recipient, action, known terms and whether each response passes the game check. |
| `stellaris_respond_to_diplomacy` | Copy `offer_id`, `kind`, `sender_id` and `action` from an inbox entry. Set `accept` to true for accept or yes, false for reject or no. The bridge checks the live entry and voter again. |
| `stellaris_get_wars` | Lists player wars, leaders, participants, side, goals and exhaustion as fractions (0.25 means 25%). A side's first participant is its leader. |
| `stellaris_get_war_goals` | Provide exactly one of `country_id` for an attack or `war_id` for a defensive goal. Use `include_unavailable: true` for refusal reasons. |
| `stellaris_declare_war` | Use `country_id` and an available `war_goal`. |
| `stellaris_set_defender_war_goal` | Use `war_id` and `war_goal` when leading a defending side with no goal. |
| `stellaris_offer_peace` | A war leader supplies `war_id` and an `outcome` of `status_quo`, `surrender` or `enforce_demands`. Surrender can end a war immediately. |
| `stellaris_get_relationships` | Reads the player's federation name, type, leader and members, plus active subject agreements, their parties, terms and contributions. |
| `stellaris_get_diplomatic_options` | Choose `group` of `trade`, `federation`, `subject` or `all` (default). Returns script keys. A key's presence alone does not guarantee eligibility. |
| `stellaris_offer_trade` | Provide `country_id` and at least one of `give` and `receive`. Each accepts `resources`, `monthly` and `sensor_link`. |
| `stellaris_propose_federation` | `mode: form` takes `country_id`, `federation_type` and `name`. Use `invite` with `country_id`, `law` with `law`, or `change_type` with `federation_type` and `name`. |
| `stellaris_propose_subject_agreement` | Choose `country_id` and `action`. For a new agreement supply a `preset`. Override `terms` and `contributions` as needed. |

For ordinary bilateral actions such as an embassy, use `stellaris_get_diplomatic_actions` and
`stellaris_propose_diplomatic_action`. Rows with a `tool` field require additional choices. Use that tool
to check the completed proposal.

## Examples

The following are preview arguments. Replace the sample IDs with current ones.

### A trade

Send `stellaris_offer_trade` a one-time payment of 100 energy in exchange for two minerals per month.

```json
{
  "country_id": 16777219,
  "give": { "resources": { "energy": 100 } },
  "receive": { "monthly": { "minerals": 2 } },
  "years": 10
}
```

Resource amounts are positive whole numbers. Recurring payments and sensor links last 10 to 30 years
(default 10). Omit `years` for one-time deals. Incoming deals and peace terms use **the sender's perspective**.
For an incoming trade, `receive` is what the sender wants from you. For incoming `enforce_demands`, the
sender wants its side to win. Review the country IDs before replying.

### A federation vote

Preview a law with `stellaris_propose_federation` and
`{"mode":"law","law":"allow_subjects_to_join_yes"}`. Each eligible member uses the inbox to find its own
vote. An invitation can involve a member ballot followed by a separate offer to the prospective member.
The recipient on a ballot can therefore differ from the voter.

### A subject agreement

Use `action_demand_subjugation` to become the overlord, `action_ask_to_become_subjugated` to become the subject,
or `action_negotiate_existing_agreement` to reopen a deal. Renegotiation starts from the existing terms
unless a new preset is supplied. Check the entire preview when replacing a preset.

```json
{
  "country_id": 16777219,
  "action": "action_demand_subjugation",
  "preset": "preset_vassal",
  "terms": { "subject_diplomacy": "subject_can_do_diplomacy" },
  "contributions": { "resource_subsidies_basic": 15 }
}
```

Contributions are percentages in steps of 15 from −75 to 75. Positive values tax the subject and negative
values subsidize it. The game applies additional limits, influence costs and renegotiation cooldowns.
Use the keys in `term_values.resource_subsidies` for contributions.

## Build and check

From the repository root with Visual Studio 2022 C++ tools, CMake, Python 3.10+ and Node.js 20+ installed,
run the following in PowerShell.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --target stellaris_bridge --parallel
npm ci --prefix stellaris_mcp_server
npm test --prefix stellaris_mcp_server
python scripts/make_plugin.py --zip build/stellaris-mcp-diplomacy.zip
```

Follow the included plugin README to install. The zip uses the same plugin ID as upstream. Install one
copy at a time. The packaging command also writes a SHA-256 file next to the archive.

The automated tests use the real MCP client and server with a simulated game pipe. For a read-only smoke
test, load the built bridge and pause a single-player campaign. Run `python scripts/test_mcp_diplomacy_extended.py`
from the source tree. Add `--country` with a known trading partner's ID to include bilateral previews.

### Live checks and scope

In a disposable 4.6.2 campaign, a tester can switch sides to check each proposal with the receiving empire.
The following flows were exercised through the bridge during development.

- Declare a humiliation war, choose the defender's goal, observe rising exhaustion, and finish separate
  runs with status quo, surrender and enforced demands.
- Accept a resource deal and reject another deal with a sensor link. Reject reused replies, incorrect
  senders, stale country references and non-tradable resources.
- Form a federation, vote for and against a law, change federation type by vote and admit a third member.
- Agree to a vassal contract with a basic resource contribution, observe the cooldown, then renegotiate a term.

Outgoing trade covers resources and sensor links. Transfers of systems, leaders and fleets are outside this
tool. War declarations use the selected goal and target without a custom list of invited attackers.
Federation ballots here concern diplomatic proposals, not Galactic Community resolutions.
Some events or modded offers may only expose their action and participants. Check the game when the
terms are incomplete. Game updates require fresh verification of the native layouts and commands.
