"""Read-only test of the diplomacy bridge in a paused single-player campaign.

Run after building both halves and loading the matching DLL. Optionally supply the
full ID of a known, peaceful trading partner with --country. No saves are loaded,
no time passes, and no commands are submitted.
"""
import argparse

from test_mcp_session_end_to_end import Mcp


def run(client, country):
    def call(method, **args):
        ok, result = client.tool("stellaris_" + method, args)
        if not ok:
            raise RuntimeError(f"{method} failed: {result}")
        return result

    def preview(method, **args):
        result = call(method, **args)
        assert result["posted"] is False and isinstance(result["valid"], bool), result
        print(f"Preview {method} valid={result['valid']}")

    status = call("get_status")
    if not status.get("is_paused"):
        raise RuntimeError("Open a single-player campaign and pause before running the test")
    options = call("get_diplomatic_options")
    assert set(options) == {"federation_types", "federation_laws", "subject_presets", "term_values", "resources"}
    assert "energy" in options["resources"] and "unity" not in options["resources"]
    assert "default_federation" in options["federation_types"]
    assert "preset_vassal" in options["subject_presets"] and "preset_release_sector" not in options["subject_presets"]
    assert call("get_diplomatic_options", group="trade") == {"resources": options["resources"]}

    inbox = call("get_diplomatic_inbox")
    wars = call("get_wars")
    relationships = call("get_relationships")
    assert inbox["player_id"] == wars["player_id"] == relationships["player_id"]
    assert {o["offer_id"] for o in status["pending_diplomacy"]} == {o["offer_id"] for o in inbox["offers"]}
    for offer in inbox["offers"]:
        assert offer["offer_id"].isdecimal() and offer["kind"] in ("proposal", "vote")
        fields = {k: offer[k] for k in ("kind", "offer_id", "action", "sender_id")}
        preview("respond_to_diplomacy", **fields, accept=False)

    pending = []
    for war in wars["wars"]:
        assert wars["player_id"] in war["attackers"] + war["defenders"]
        if not war["war_leader"]:
            continue
        if war["side"] == "defender" and war["defender_goal"] is None:
            pending.append(war["war_id"])
            goals = call("get_war_goals", war_id=war["war_id"])["goals"]
            if goals:
                preview("set_defender_war_goal", war_id=war["war_id"], war_goal=goals[0])
        preview("offer_peace", war_id=war["war_id"], outcome="status_quo")
    assert sorted(status["pending_war_goals"]) == sorted(pending)

    if country is not None:
        actions = call("get_diplomatic_actions", country_id=country)["actions"]
        assert any(a.get("tool") == "stellaris_offer_trade" for a in actions), "Choose a trading partner"
        preview("offer_trade", country_id=country, give={"resources": {"energy": 1}})
        ok, error = client.tool("stellaris_offer_trade", {"country_id": country, "give": {"resources": {"unity": 1}}})
        assert not ok and "unity" in str(error), error
        if any(a.get("tool") == "stellaris_declare_war" for a in actions):
            goals = call("get_war_goals", country_id=country)["goals"]
            if goals:
                preview("declare_war", country_id=country, war_goal=goals[0])

    assert call("get_wars") == wars
    assert call("get_diplomatic_inbox") == inbox
    assert call("get_relationships") == relationships
    end = call("get_status")
    assert end["is_paused"] and end["date"] == status["date"]
    print(f"PASS at {end['date']['formatted']} with {len(wars['wars'])} wars and {len(inbox['offers'])} pending decisions")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--country", type=int)
    args = parser.parse_args()
    client = Mcp()
    try:
        run(client, args.country)
    finally:
        client.close()
